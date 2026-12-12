/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "CarPhysics.h"
#include "CarSurfaceEffects.h"
#include "CarSimulation.h"
#include "CarDirt.h"
#include "CarRain.h"
#include "../world/World.h"
#include "../world/Entity.h"
#include "../world/components/Physics.h"
#include "../world/components/Render.h"
#include "../world/components/Terrain.h"
#include "../world/components/ParticleSystem.h"
#include "../world/components/Camera.h"
#include "../rhi/RHI_Vertex.h"
#include "../profiling/Profiler.h"
#include "../core/ThreadPool.h"
#include "../geometry/Mesh.h"
#include "../physics/PhysicsWorld.h"
#include <atomic>
#include <map>
#include "../math/Ray.h"
#include <array>
#include <numeric>

namespace spartan
{
    using namespace math;
    namespace
    {
        struct Surface
        {
            Material* material = nullptr;
            Color color = Color(0.15f, 0.085f, 0.035f, 0.75f);
            float roughness = 0.88f;
            float grass = 0.0f;
            float wet = 0.0f;
            float loose = 1.0f;
            float size = 0.025f;
            // what sticks to the car once dry: the spray's material, the powder the tires raise and how coarse the spray is
            Vector3 dirt = Vector3(0.19f, 0.13f, 0.08f);
            Vector3 dust = Vector3(0.38f, 0.31f, 0.22f);
            float coarse = 0.6f;
        };

        Surface sample_surface(const car::wheel& wheel, const Vector3& point)
        {
            Surface s;
            s.loose = 0.0f;
            if (!wheel.contact_actor || !wheel.contact_actor->userData) return s;
            Entity* ground = static_cast<Entity*>(wheel.contact_actor->userData);
            Terrain* terrain = nullptr;
            for (Entity* e = ground; e; e = e->GetParent())
                if ((terrain = e->GetComponent<Terrain>())) break;
            // A road above terrain must never borrow the biome underneath it.
            auto* ground_physics = ground->GetComponent<Physics>();
            if (!terrain && ground_physics && ground_physics->GetBodyType() == BodyType::Heightfield)
            {
                for (Entity* e : World::GetTerrainCandidates())
                {
                    auto* candidate = e->GetComponent<Terrain>();
                    float height = 0.0f;
                    if (candidate && candidate->SampleHeight(point.x, point.z, height) && fabsf(height - point.y) < 0.4f)
                    { terrain = candidate; break; }
                }
            }
            std::string layer;
            TerrainSurfaceSample sample;
            if (terrain && terrain->SampleSurface(point.x, point.z, sample))
            {
                layer = terrain->GetLayerRules()[std::min(sample.dominant_layer, terrain_layer_max - 1)].name;
                s.material = terrain->GetLayerMaterial(std::min(sample.dominant_layer, terrain_layer_max - 1));
                s.loose = 1.0f;
                // Flow/deposition describes damp hollows; standing water adds actual saturation.
                s.wet = std::clamp(terrain->GetWetness() + sample.flow * sample.deposition * 0.6f + wheel.water_depth * 80.0f, 0.0f, 1.0f);
            }
            else if (wheel.contact_surface == car::surface_grass) { layer = "grass"; s.loose = 1.0f; }
            else if (wheel.contact_surface == car::surface_dirt) { layer = "dirt"; s.loose = 1.0f; }
            else if (wheel.contact_surface == car::surface_gravel) { layer = "gravel"; s.loose = 0.5f; }
            if (s.loose <= 0.0f)
            {
                std::string hint = ground->GetObjectName();
                if (Render* r = ground->GetComponent<Render>())
                {
                    if (Material* mat = r->GetMaterial())
                    {
                        hint += " ";
                        hint += mat->GetObjectName();
                    }
                }
                std::transform(hint.begin(), hint.end(), hint.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (hint.find("meadow") != std::string::npos || hint.find("grass") != std::string::npos || hint.find("turf") != std::string::npos)
                {
                    layer = "grass";
                    s.loose = 1.0f;
                }
                else if (hint.find("dirt") != std::string::npos || hint.find("soil") != std::string::npos || hint.find("mud") != std::string::npos)
                {
                    layer = "dirt";
                    s.loose = 1.0f;
                }
                else if (hint.find("sand") != std::string::npos)
                {
                    layer = "sand";
                    s.loose = 1.0f;
                }
                else if (hint.find("gravel") != std::string::npos)
                {
                    layer = "gravel";
                    s.loose = 0.7f;
                }
            }
            std::transform(layer.begin(), layer.end(), layer.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (layer.find("grass") != std::string::npos || layer.find("moss") != std::string::npos || layer.find("meadow") != std::string::npos)
            {
                s.color = Color(0.11f, 0.13f, 0.045f, 0.85f); s.grass = 1.0f; s.size = 0.045f;
                s.dirt = Vector3(0.14f, 0.12f, 0.055f); s.dust = Vector3(0.46f, 0.39f, 0.27f); s.coarse = 0.8f;
            }
            else if (layer.find("sand") != std::string::npos)
            {
                s.color = Color(0.56f, 0.44f, 0.26f, 0.75f); s.size = 0.022f;
                s.dirt = Vector3(0.52f, 0.42f, 0.28f); s.dust = Vector3(0.64f, 0.54f, 0.38f); s.coarse = 0.25f;
            }
            else if (layer.find("snow") != std::string::npos || layer.find("ice") != std::string::npos)
            {
                s.color = Color(0.78f, 0.84f, 0.90f, 0.8f); s.size = 0.04f;
                s.dirt = Vector3(0.75f, 0.80f, 0.86f); s.dust = s.dirt; s.coarse = 0.5f;
            }
            else if (layer.find("rock") != std::string::npos || layer.find("gravel") != std::string::npos)
            {
                s.color = Color(0.28f, 0.25f, 0.21f, 0.7f); s.loose = std::max(s.loose, 0.55f); s.size = 0.032f;
                s.dirt = Vector3(0.30f, 0.27f, 0.23f); s.dust = Vector3(0.48f, 0.44f, 0.38f); s.coarse = 0.45f;
            }
            else if (layer.find("forest") != std::string::npos)
            {
                s.color = Color(0.14f, 0.095f, 0.045f, 0.85f); s.grass = 0.25f; s.size = 0.042f;
                s.dirt = Vector3(0.16f, 0.11f, 0.06f); s.dust = Vector3(0.40f, 0.32f, 0.22f); s.coarse = 0.7f;
            }
            else if (s.loose > 0.0f)
            {
                s.color = Color(0.22f, 0.15f, 0.085f, 0.85f); s.size = 0.04f;
                s.dirt = Vector3(0.24f, 0.17f, 0.10f); s.dust = Vector3(0.48f, 0.38f, 0.26f); s.coarse = 0.65f;
            }
            s.color.r *= 1.0f - s.wet * 0.55f;
            s.color.g *= 1.0f - s.wet * 0.55f;
            s.color.b *= 1.0f - s.wet * 0.55f;
            s.roughness -= s.wet * 0.55f;
            return s;
        }

        struct Triangle { Vector3 a, b, c; };
        struct Node { BoundingBox box; uint32_t first = 0, count = 0, left = 0, right = 0; };
        // Immutable after publication. Receivers of the same mesh share the expensive tree.
        struct CollisionMesh
        {
            std::atomic<bool> ready = false;
            std::vector<Triangle> triangles;
            std::vector<Node> nodes;
            uint32_t Build(uint32_t first, uint32_t count)
            {
                const uint32_t index = static_cast<uint32_t>(nodes.size());
                nodes.emplace_back();
                BoundingBox bounds;
                for (uint32_t i = first; i < first + count; ++i)
                {
                    Vector3 v[] = { triangles[i].a, triangles[i].b, triangles[i].c };
                    bounds.Merge(BoundingBox(v, 3));
                }
                nodes[index].box = bounds;
                if (count <= 8) { nodes[index].first = first; nodes[index].count = count; return index; }
                const Vector3 extent = bounds.GetExtents();
                const int axis = extent.x > extent.y && extent.x > extent.z ? 0 : (extent.y > extent.z ? 1 : 2);
                auto key = [axis](const Triangle& t) { auto p = t.a + t.b + t.c; return axis == 0 ? p.x : axis == 1 ? p.y : p.z; };
                const uint32_t half = count / 2;
                std::nth_element(triangles.begin() + first, triangles.begin() + first + half, triangles.begin() + first + count,
                    [&](const Triangle& a, const Triangle& b) { return key(a) < key(b); });
                const uint32_t left = Build(first, half);
                const uint32_t right = Build(first + half, count - half);
                nodes[index].left = left; nodes[index].right = right;
                return index;
            }
            void Trace(uint32_t index, const Ray& ray, float& distance, Vector3& normal) const
            {
                const auto& node = nodes[index];
                if (ray.HitDistance(node.box) > distance) return;
                if (!node.count) { Trace(node.left, ray, distance, normal); Trace(node.right, ray, distance, normal); return; }
                for (uint32_t i = node.first; i < node.first + node.count; ++i)
                {
                    const auto& t = triangles[i];
                    Vector3 n;
                    float hit = ray.HitDistance(t.a, t.b, t.c, &n);
                    // Imported body panels can have mirrored winding. The first physical surface still blocks spray.
                    if (!std::isfinite(hit)) hit = ray.HitDistance(t.c, t.b, t.a, &n);
                    if (hit < distance) { distance = hit; normal = n.Normalized(); }
                }
            }

            void Nearest(uint32_t index, const Vector3& query, const Matrix& world,
                float& distance_squared, Vector3& point, Vector3& normal) const
            {
                const auto& node = nodes[index];
                // World-space distances keep the search radius correct for scaled imported panels.
                if (((node.box * world).GetClosestPoint(query) - query).LengthSquared() >= distance_squared) return;
                if (!node.count)
                {
                    Nearest(node.left, query, world, distance_squared, point, normal);
                    Nearest(node.right, query, world, distance_squared, point, normal);
                    return;
                }
                for (uint32_t i = node.first; i < node.first + node.count; ++i)
                {
                    const auto& t = triangles[i];
                    const Vector3 a = world * t.a, b = world * t.b, c = world * t.c;
                    const Vector3 ab = b - a, bc = c - b, ca = a - c;
                    const Vector3 n = ab.Cross(c - a);
                    const float area_squared = n.LengthSquared();
                    if (area_squared < 1e-16f) continue;
                    Vector3 candidate = query - n * ((query - a).Dot(n) / area_squared);
                    if (ab.Cross(candidate - a).Dot(n) < 0.0f || bc.Cross(candidate - b).Dot(n) < 0.0f || ca.Cross(candidate - c).Dot(n) < 0.0f)
                    {
                        const Vector3 on_ab = a + ab * std::clamp((query - a).Dot(ab) / ab.LengthSquared(), 0.0f, 1.0f);
                        const Vector3 on_bc = b + bc * std::clamp((query - b).Dot(bc) / bc.LengthSquared(), 0.0f, 1.0f);
                        const Vector3 on_ca = c + ca * std::clamp((query - c).Dot(ca) / ca.LengthSquared(), 0.0f, 1.0f);
                        candidate = (on_ab - query).LengthSquared() < (on_bc - query).LengthSquared() ? on_ab : on_bc;
                        if ((on_ca - query).LengthSquared() < (candidate - query).LengthSquared()) candidate = on_ca;
                    }
                    const float distance = (candidate - query).LengthSquared();
                    if (distance < distance_squared)
                    {
                        distance_squared = distance;
                        point = candidate;
                        normal = n.Normalized();
                    }
                }
            }
        };
        struct Receiver
        {
            uint64_t entity_id = 0, mesh_id = 0;
            uint32_t sub_mesh = 0;
            std::shared_ptr<CollisionMesh> collision;
            Matrix previous, world, inverse, old_inverse;
            Render* frame_render = nullptr;
        };
        // Accessed only from the world thread; expired entries do not retain world assets.
        static std::map<std::pair<uint64_t, uint32_t>, std::weak_ptr<CollisionMesh>> collision_cache;

        struct Drop
        {
            Vector3 position, velocity;
            Surface surface;
            float age = 0.0f, seed = 0.0f;
            Vector3 ground_point = Vector3::Zero, ground_normal = Vector3::Up;
        };
    }

    struct CarSurfaceEffects::State
    {
        // 0..3: tire_debris, 4..7: tire_dust, 8..11: brake_sparks, 12..15: brake_dust
        std::array<uint64_t, 16> emitters = {};
        std::array<float, 4> remainder = {};
        std::vector<Receiver> receivers;
        std::vector<Drop> drops;
        Vector3 previous_position;
        bool active = false;
        float scratch_cooldown = 0.0f;
        uint32_t random = 0x351a73u;
        float Random() { random ^= random << 13; random ^= random >> 17; random ^= random << 5; return (random & 0xffffff) / 16777216.0f; }

        void CacheReceivers(Entity* vehicle, Physics* physics)
        {
            SP_PROFILE_CPU();
            receivers.clear();
            std::erase_if(collision_cache, [](const auto& item) { return item.second.expired(); });
            struct BuildRequest { std::shared_ptr<Mesh> mesh; uint32_t sub_mesh; std::shared_ptr<CollisionMesh> collision; };
            std::vector<BuildRequest> builds;
            std::vector<Entity*> entities;
            vehicle->GetDescendants(&entities);
            entities.push_back(vehicle);
            for (Entity* entity : entities)
            {
                Render* render = entity->GetComponent<Render>();
                if (!render || !render->GetMesh()) continue;
                bool wheel_mesh = false;
                for (Entity* e = entity; e && e != vehicle; e = e->GetParent())
                    for (int i = 0; i < 4; ++i)
                        wheel_mesh |= e == CarPhysics::Get(*physics).GetWheelEntity(static_cast<WheelIndex>(i));
                if (wheel_mesh) continue;
                Receiver receiver;
                receiver.entity_id = entity->GetObjectId();
                receiver.mesh_id = render->GetMesh()->GetObjectId();
                receiver.sub_mesh = render->GetSubMeshIndex();
                receiver.previous = entity->GetMatrix();
                auto& cached = collision_cache[{receiver.mesh_id, receiver.sub_mesh}];
                receiver.collision = cached.lock();
                if (!receiver.collision)
                {
                    // Pin only the asset, never an Entity/Render or this State, across the worker job.
                    auto mesh = std::static_pointer_cast<Mesh>(render->GetMesh()->weak_from_this().lock());
                    if (!mesh) continue;
                    receiver.collision = std::make_shared<CollisionMesh>();
                    cached = receiver.collision;
                    builds.push_back({std::move(mesh), receiver.sub_mesh, receiver.collision});
                }
                receivers.push_back(std::move(receiver));
            }
            if (!builds.empty())
            {
                // One job per car, not one job per panel: leave workers available for frame work.
                ThreadPool::AddTask([builds = std::move(builds)]()
                {
                    for (const auto& request : builds)
                    {
                        auto& collision = *request.collision;
                        std::vector<uint32_t> indices;
                        std::vector<RHI_Vertex_PosTexNorTan> vertices;
                        request.mesh->GetGeometry(request.sub_mesh, &indices, &vertices);
                        collision.triangles.reserve(indices.size() / 3);
                        for (size_t i = 0; i + 2 < indices.size(); i += 3)
                            if (indices[i] < vertices.size() && indices[i+1] < vertices.size() && indices[i+2] < vertices.size())
                                collision.triangles.push_back({vertices[indices[i]].get_position(), vertices[indices[i+1]].get_position(), vertices[indices[i+2]].get_position()});
                        if (!collision.triangles.empty())
                            collision.Build(0, static_cast<uint32_t>(collision.triangles.size()));
                        collision.ready.store(true, std::memory_order_release);
                    }
                });
            }
        }

        ParticleSystem* Emitter(Entity* vehicle, int index, bool dust)
        {
            Entity* e = World::GetEntityById(emitters[index]);
            if (!e)
            {
                e = World::CreateEntity();
                e->SetObjectName(dust ? "tire_dust" : "tire_debris");
                e->SetParent(vehicle);
                e->SetTransient(true);
                emitters[index] = e->GetObjectId();
                auto* p = e->AddComponent<ParticleSystem>();
                p->ApplyPreset(ParticlePreset::Dust);
                p->SetRenderMode(dust ? ParticleRenderMode::Volumetric : ParticleRenderMode::Billboard);
                p->SetLightingMode(ParticleLightingMode::Lit);
                p->SetBlendMode(ParticleBlendMode::Alpha);
                p->SetMaxParticles(dust ? 384 : 320);
                p->SetEmissionRate(0.0f);
                p->SetLifetime(dust ? 2.6f : 0.95f);
                p->SetEmissionRadius(dust ? 0.20f : 0.12f);
                p->SetDirectionalBlend(1.0f);
                p->SetEmissionConeAngle(dust ? 0.42f : 0.26f);
                p->SetVelocityInheritance(dust ? 0.20f : 0.38f);
                p->SetGravityModifier(dust ? -0.06f : -1.15f);
                p->SetDrag(dust ? 1.65f : 0.45f);
                p->SetTurbulenceStrength(dust ? 0.85f : 0.18f);
                p->SetWindInfluence(dust ? 0.75f : 0.22f);
                p->SetEmissiveStrength(0.0f);
                if (dust)
                {
                    p->SetVolumeDensity(1.65f);
                    p->SetVolumeAnisotropy(0.45f);
                    p->SetRollupStrength(2.2f);
                    p->SetThermalStrength(0.35f);
                    p->SetChurnStrength(0.045f);
                    p->SetSoftDepthScale(3.5f);
                    p->SetTexture("project/materials/smoke/tire_smoke.png");
                }
            }
            return e->GetComponent<ParticleSystem>();
        }

        ParticleSystem* BrakeEmitter(Entity* vehicle, int index, bool sparks)
        {
            Entity* e = World::GetEntityById(emitters[index]);
            if (!e)
            {
                e = World::CreateEntity();
                e->SetObjectName(sparks ? "brake_sparks" : "brake_dust");
                e->SetParent(vehicle);
                e->SetTransient(true);
                emitters[index] = e->GetObjectId();
                auto* p = e->AddComponent<ParticleSystem>();
                p->ApplyPreset(sparks ? ParticlePreset::Sparks : ParticlePreset::Smoke);
                p->SetEmissionRate(0.0f);
                p->SetDirectionalBlend(1.0f);
                if (sparks)
                {
                    p->SetRenderMode(ParticleRenderMode::Billboard);
                    p->SetLightingMode(ParticleLightingMode::Emissive);
                    p->SetBlendMode(ParticleBlendMode::Additive);
                    p->SetMaxParticles(280);
                    p->SetLifetime(0.48f);
                    p->SetEmissionRadius(0.07f);
                    p->SetEmissionConeAngle(0.40f);
                    p->SetStartSize(0.026f);
                    p->SetEndSize(0.002f);
                    p->SetStartColor(Color(1.0f, 0.88f, 0.58f, 1.0f));
                    p->SetEndColor(Color(1.0f, 0.22f, 0.02f, 0.0f));
                    p->SetEmissiveStrength(9.0f);
                    p->SetVelocityStretch(1.85f);
                    p->SetVelocityInheritance(0.35f);
                    p->SetGravityModifier(-1.15f);
                    p->SetDrag(0.70f);
                    p->SetTurbulenceStrength(1.5f);
                    p->SetWindInfluence(0.30f);
                    p->SetSoftDepthScale(20.0f);
                }
                else
                {
                    p->SetRenderMode(ParticleRenderMode::Volumetric);
                    p->SetLightingMode(ParticleLightingMode::Lit);
                    p->SetBlendMode(ParticleBlendMode::Alpha);
                    p->SetMaxParticles(220);
                    p->SetLifetime(1.8f);
                    p->SetEmissionRadius(0.14f);
                    p->SetEmissionConeAngle(0.55f);
                    p->SetStartSize(0.18f);
                    p->SetEndSize(1.35f);
                    p->SetStartColor(Color(0.20f, 0.19f, 0.21f, 0.52f));
                    p->SetEndColor(Color(0.30f, 0.29f, 0.31f, 0.0f));
                    p->SetEmissiveStrength(0.0f);
                    p->SetVolumeDensity(1.35f);
                    p->SetVolumeAnisotropy(0.35f);
                    p->SetVelocityInheritance(0.22f);
                    p->SetGravityModifier(0.05f);
                    p->SetThermalStrength(0.95f);
                    p->SetDrag(1.85f);
                    p->SetTurbulenceStrength(0.75f);
                    p->SetWindInfluence(0.70f);
                    p->SetChurnStrength(0.04f);
                    p->SetSoftDepthScale(4.0f);
                    p->SetTexture("project/materials/smoke/tire_smoke.png");
                }
            }
            return e->GetComponent<ParticleSystem>();
        }

        void Scratch(Entity* vehicle, float dt)
        {
            scratch_cooldown = std::max(0.0f, scratch_cooldown - dt);
            if (scratch_cooldown > 0.0f) return;
            for (const auto& contact : PhysicsWorld::GetFrameContacts())
            {
                const bool is_a = contact.entity_a == vehicle && (contact.tracked_actor_mask & 1u);
                const bool is_b = contact.entity_b == vehicle && (contact.tracked_actor_mask & 2u);
                if (!is_a && !is_b) continue;
                const Vector3 outward = is_a ? -contact.normal : contact.normal;
                const Vector3 velocity = is_a ? contact.relative_velocity : -contact.relative_velocity;
                const float impact = std::max(0.0f, velocity.Dot(outward));
                const Vector3 slide = velocity - outward * velocity.Dot(outward);
                const float speed = slide.Length();
                // Resting support, wheel contacts and very gentle nudges do not damage paint.
                // CCD's first touch can have no reported impulse. Closing speed still identifies a hit.
                if (impact < 1.2f && (speed < 1.5f || contact.impulse.LengthSquared() < 4.0f)) continue;
                const Vector3 contact_position = vehicle->GetMatrix() * contact.actor_local_position[is_a ? 0 : 1];
                Render* target = nullptr;
                Vector3 point, normal;
                float closest = 0.45f * 0.45f;
                for (const auto& receiver : receivers)
                {
                    Render* render = receiver.frame_render;
                    if (!render || !receiver.collision->ready.load(std::memory_order_acquire) || receiver.collision->nodes.empty()) continue;
                    const math::BoundingBox& box = render->GetBoundingBox();
                    const Vector3 clamped(
                        std::clamp(contact_position.x, box.GetMin().x, box.GetMax().x),
                        std::clamp(contact_position.y, box.GetMin().y, box.GetMax().y),
                        std::clamp(contact_position.z, box.GetMin().z, box.GetMax().z)
                    );
                    if ((contact_position - clamped).LengthSquared() >= closest) continue;
                    float distance = closest;
                    Vector3 p, n;
                    receiver.collision->Nearest(0, contact_position, receiver.world, distance, p, n);
                    if (distance >= closest) continue;
                    closest = distance;
                    target = render;
                    point = p;
                    normal = n.Dot(outward) < 0.0f ? -n : n;
                }
                // Include glass/trim in the proximity query so a hit on them cannot jump to paint behind them.
                Material* material = target ? target->GetMaterial() : nullptr;
                if (!material || material->IsTransparent() || material->GetProperty(MaterialProperty::PaintPreset) <= 0.0f) continue;
                Vector3 tangent = slide - normal * slide.Dot(normal);
                if (tangent.LengthSquared() < 0.0001f) tangent = normal.Cross(fabsf(normal.y) < 0.9f ? Vector3::Up : Vector3::Right);
                tangent.Normalize();
                const float severity = std::clamp(std::max(impact, speed * 0.35f) / 12.0f, 0.0f, 1.0f);
                // the car that carries the surface atlas gets the scrape carved into its paint, joined up with the last one
                if (vehicle == CarRain::GetBakedRoot() && CarDirt::IsActive())
                {
                    CarDirt::Scrape(vehicle, point, normal, tangent, severity, std::clamp(speed * 0.06f + impact * 0.01f, 0.02f, 0.5f));
                    scratch_cooldown = 0.06f;
                    break;
                }
                const Vector3 u = normal.Cross(tangent).Normalized() * (0.025f + severity * 0.085f);
                const Vector3 v = tangent * std::clamp(0.06f + impact * 0.008f + speed * 0.018f, 0.06f, 0.45f);
                const Vector3 w = normal * 0.045f;
                Matrix projector(u.x,u.y,u.z,0, v.x,v.y,v.z,0, w.x,w.y,w.z,0, point.x,point.y,point.z,1);
                DecalParameters decal;
                decal.world_to_decal = projector.Inverted();
                decal.kind = 1;
                decal.color = Vector4(0.24f, 0.25f, 0.27f, 0.65f + severity * 0.35f);
                decal.surface = Vector4(0.62f, -0.0003f, Random() * 100.0f, 0.0f);
                target->AddDecal(decal);
                scratch_cooldown = 0.06f;
                break;
            }
        }

        bool Deposit(Entity* vehicle, const Drop& drop, const Vector3& next, float fraction_start, float fraction_end, float step)
        {
            float closest = 1.0f;
            Render* target = nullptr;
            Vector3 point, normal, impact_velocity;
            const Vector3 seg_min(std::min(drop.position.x, next.x) - 0.15f, std::min(drop.position.y, next.y) - 0.15f, std::min(drop.position.z, next.z) - 0.15f);
            const Vector3 seg_max(std::max(drop.position.x, next.x) + 0.15f, std::max(drop.position.y, next.y) + 0.15f, std::max(drop.position.z, next.z) + 0.15f);
            for (auto& receiver : receivers)
            {
                Render* render = receiver.frame_render;
                if (!render || !receiver.collision->ready.load(std::memory_order_acquire) || receiver.collision->nodes.empty()) continue;
                const math::BoundingBox& box = render->GetBoundingBox();
                if (seg_max.x < box.GetMin().x || seg_min.x > box.GetMax().x ||
                    seg_max.y < box.GetMin().y || seg_min.y > box.GetMax().y ||
                    seg_max.z < box.GetMin().z || seg_min.z > box.GetMax().z)
                {
                    continue;
                }
                // Relative segment includes body translation/rotation, so sideways/yaw motion can catch spray.
                const Matrix& inverse = receiver.inverse;
                const Matrix& old_inverse = receiver.old_inverse;
                const Vector3 a_old = old_inverse * drop.position;
                const Vector3 b_old = old_inverse * next;
                const Vector3 a = a_old + (inverse * drop.position - a_old) * fraction_start;
                const Vector3 b = b_old + (inverse * next - b_old) * fraction_end;
                const float length = (b-a).Length();
                if (length < 0.000001f) continue;
                Ray ray(a, b-a);
                float distance = length * closest;
                Vector3 n;
                receiver.collision->Trace(0, ray, distance, n);
                if (distance >= length * closest) continue;
                closest = distance / length;
                target = render;
                impact_velocity = (receiver.world * b - receiver.world * a) / step;
                point = receiver.world * (a + ray.GetDirection() * distance);
                if (n.Dot(ray.GetDirection()) > 0.0f) n = -n;
                const Matrix normal_matrix = inverse.Transposed();
                normal = (normal_matrix * n - normal_matrix * Vector3::Zero).Normalized();

            }
            if (!target) return false;
            // the clump bursts into specks on the paint; thrown soil is damp even off a dry track
            CarDirt::Deposit deposit;
            deposit.color      = drop.surface.dirt;
            deposit.moisture   = std::clamp(0.3f + 0.7f * drop.surface.wet, 0.0f, 1.0f);
            deposit.coarseness = drop.surface.coarse;
            CarDirt::Splat(vehicle, point, normal, impact_velocity, deposit, 0.5f + drop.seed / 100.0f);
            return true;
        }
    };

    CarSurfaceEffects::CarSurfaceEffects() : m_state(std::make_unique<State>()) {}
    CarSurfaceEffects::~CarSurfaceEffects() = default;

    void CarSurfaceEffects::Tick(Entity* vehicle, float delta_time, bool playing)
    {
        SP_PROFILE_CPU();
        auto& s = *m_state;
        auto* physics = vehicle->GetComponent<Physics>();
        auto* sim = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
        if (!sim) return;
        for (uint64_t id : s.emitters)
            if (Entity* e = World::GetEntityById(id))
                if (auto* p = e->GetComponent<ParticleSystem>()) p->SetEmissionRate(0.0f);
        if (!playing || !CarPhysics::Get(*physics).IsVehicleSimulationActive())
        {
            if (!playing)
            {
                for (const auto& receiver : s.receivers)
                    if (Entity* e = World::GetEntityById(receiver.entity_id))
                        if (auto* r = e->GetComponent<Render>()) r->ClearDecals();
                if (vehicle == CarRain::GetBakedRoot()) CarDirt::Clear();
            }
            s.active = false; s.scratch_cooldown = 0.0f; s.drops.clear(); s.remainder.fill(0.0f); return;
        }
        // Traffic vehicles can be simulated across the island. Build mesh BVHs and
        // trace deposits only near the camera; preserve existing dirt when out of range.
        if (auto* camera = World::GetCamera())
        {
            if ((camera->GetEntity()->GetPosition() - vehicle->GetPosition()).LengthSquared() > 60.0f * 60.0f)
            {
                s.drops.clear(); s.remainder.fill(0.0f);
                s.previous_position = vehicle->GetPosition();
                for (auto& receiver : s.receivers)
                    if (Entity* e = World::GetEntityById(receiver.entity_id)) receiver.previous = e->GetMatrix();
                return;
            }
        }
        if (!std::isfinite(delta_time) || delta_time <= 0.0f) return;
        const float dt = std::min(delta_time, 0.1f);
        const bool teleport = !s.active || (vehicle->GetPosition() - s.previous_position).LengthSquared() > 100.0f;
        const bool mesh_changed = std::any_of(s.receivers.begin(), s.receivers.end(), [](const Receiver& receiver)
        {
            Entity* e = World::GetEntityById(receiver.entity_id);
            Render* r = e ? e->GetComponent<Render>() : nullptr;
            return !r || !r->GetMesh() || r->GetMesh()->GetObjectId() != receiver.mesh_id || r->GetSubMeshIndex() != receiver.sub_mesh;
        });
        // Waking physics or teleporting changes transforms, not mesh topology.
        // Keep the trees instead of rebuilding them on every traffic activation.
        if (s.receivers.empty() || mesh_changed)
            s.CacheReceivers(vehicle, physics);
        if (teleport || mesh_changed)
        {
            s.scratch_cooldown = 0.0f;
            s.drops.clear(); s.remainder.fill(0.0f);
            for (auto& receiver : s.receivers)
                if (Entity* e = World::GetEntityById(receiver.entity_id)) receiver.previous = e->GetMatrix();
        }
        s.active = true; s.previous_position = vehicle->GetPosition();
        const bool need_scratch = !teleport && !mesh_changed && s.scratch_cooldown <= dt && !PhysicsWorld::GetFrameContacts().empty();
        const bool need_drops   = !s.drops.empty();
        if (need_scratch || need_drops)
        {
            for (auto& receiver : s.receivers)
                if (Entity* e = World::GetEntityById(receiver.entity_id))
                {
                    receiver.frame_render = e->GetComponent<Render>();
                    receiver.world = e->GetMatrix();
                    if (need_drops)
                    {
                        receiver.inverse = receiver.world.Inverted();
                        receiver.old_inverse = receiver.previous.Inverted();
                    }
                }
        }
        if (!teleport && !mesh_changed) s.Scratch(vehicle, dt);
        // Existing droplets land before this frame's newly launched particles; no instant appearance.
        if (need_drops)
        {
            const int steps = std::clamp(static_cast<int>(ceilf(dt * 45.0f)), 1, 2);
            const float step = dt / steps;
            for (int k = 0; k < steps; ++k)
            {
                for (size_t j = 0; j < s.drops.size();)
                {
                    auto& drop = s.drops[j];
                    drop.velocity.y -= 9.81f * step;
                    drop.velocity *= expf(-0.8f * step);
                    Vector3 next = drop.position + drop.velocity * step;
                    const float ground_distance = (next - drop.ground_point).Dot(drop.ground_normal);
                    const bool landed = ground_distance < 0.0f;
                    if (landed)
                    {
                        const float previous_distance = std::max(0.0f, (drop.position - drop.ground_point).Dot(drop.ground_normal));
                        next = drop.position + (next - drop.position) * (previous_distance / std::max(previous_distance - ground_distance, 0.00001f));
                    }
                    const bool hit = s.Deposit(vehicle, drop, next, static_cast<float>(k) / steps, static_cast<float>(k+1) / steps, step);
                    drop.position = next; drop.age += step;
                    if (hit || landed || drop.age > 0.55f) { s.drops[j] = s.drops.back(); s.drops.pop_back(); }
                    else ++j;
                }
            }
        }
        for (auto& receiver : s.receivers)
            if (Entity* e = World::GetEntityById(receiver.entity_id)) receiver.previous = e->GetMatrix();
        // only the car that carries a dirt atlas needs tracers, the rest keep the gpu plume
        const bool collects_dirt = vehicle == CarRain::GetBakedRoot();
        Vector3 dust_contacts[4];
        uint32_t dust_wheel_count = 0;
        float dust_grains_total   = 0.0f;
        Vector3 dust_color_sum    = Vector3::Zero;
        Vector3 dust_vel_sum      = Vector3::Zero;
        const float brake_pedal = sim->get_brake();
        const float handbrake   = sim->get_handbrake();
        for (int i = 0; i < 4; ++i)
        {
            const auto& wheel = sim->get_wheel_state(i);
            if (!wheel.grounded || wheel.tire_load < 50.0f) { s.remainder[i] = 0; continue; }
            const auto wi = static_cast<WheelIndex>(i);
            const Vector3 point = CarPhysics::Get(*physics).GetWheelContactPoint(wi);
            const Vector3 normal = CarPhysics::Get(*physics).GetWheelContactNormal(wi).Normalized();
            Vector3 axle = vehicle->GetRight();
            if (auto* body = sim->get_multibody_state().corners[i].wheel_body)
            { const auto axis = body->getGlobalPose().q.rotate(physx::PxVec3(1,0,0)); axle = Vector3(axis.x,axis.y,axis.z); }
            const Vector3 forward = axle.Cross(normal).Normalized();
            const Vector3 hub_velocity(wheel.hub_linear_velocity.x, wheel.hub_linear_velocity.y, wheel.hub_linear_velocity.z);
            const float radius = std::max(wheel.effective_radius, CarPhysics::Get(*physics).GetWheelRadius());
            const float width = CarPhysics::Get(*physics).GetWheelWidth(wi);
            const float tread = wheel.angular_velocity * radius;
            const float longitudinal = hub_velocity.Dot(forward);
            const float lateral = hub_velocity.Dot(axle);
            const float slip_speed = fabsf(tread - longitudinal) + fabsf(lateral);
            const float motion = std::max(fabsf(tread), hub_velocity.Length());
            const float sign = fabsf(tread) > 0.5f ? (tread > 0 ? 1.0f : -1.0f) : (longitudinal >= 0 ? 1.0f : -1.0f);

            // Per-wheel GPU brake particles: incandescent bouncing rotor sparks + dark charcoal volumetric brake dust/pad smoke
            {
                const float wheel_brake = (i >= 2) ? std::max(brake_pedal, handbrake) : brake_pedal;
                const float wheel_speed = fabsf(tread);
                const float brake_temp  = sim->get_wheel_brake_temp(i);
                const float front_bias  = (i < 2) ? 1.0f : 0.65f;
                const Vector3 wheel_hub = point + normal * radius;
                const Vector3 outboard  = (wheel_hub - vehicle->GetPosition()).Dot(axle) >= 0.0f ? axle : -axle;
                const Vector3 caliper   = wheel_hub - forward * sign * (radius * 0.42f) - normal * (radius * 0.35f) + outboard * (width * 0.24f);

                if (wheel_brake > 0.35f && wheel_speed > 5.0f)
                {
                    const float brake_energy = std::clamp((wheel_brake - 0.32f) / 0.68f, 0.0f, 1.0f) * std::clamp((wheel_speed - 4.5f) / 26.0f, 0.0f, 1.0f);
                    const float heat_boost   = 0.55f + 1.45f * std::clamp((brake_temp - 120.0f) / 480.0f, 0.0f, 1.0f);
                    const float spark_rate   = brake_energy * heat_boost * front_bias * 220.0f;
                    if (spark_rate > 1.0f)
                    {
                        auto* sparks = s.BrakeEmitter(vehicle, 8 + i, true);
                        const Vector3 dir = (-forward * sign * (0.85f + wheel_speed * 0.015f) - normal * 0.24f + outboard * 0.30f).Normalized();
                        sparks->GetEntity()->SetPosition(caliper);
                        sparks->SetEmissionDirection(dir);
                        sparks->SetStartSpeed(std::clamp(6.5f + wheel_speed * 0.42f, 6.5f, 24.0f));
                        sparks->SetEmissionRate(spark_rate);
                        sparks->SetGroundPlane(Vector4(normal.x, normal.y, normal.z, -normal.Dot(point)));
                        const float hot_t = std::clamp((brake_temp - 180.0f) / 520.0f, 0.0f, 1.0f);
                        sparks->SetStartColor(Color(1.0f, 0.86f + 0.12f * hot_t, 0.52f + 0.35f * hot_t, 1.0f));
                        sparks->SetEmissiveStrength(8.0f + 5.0f * hot_t);
                    }
                }

                const float active_dust   = (wheel_brake > 0.30f && wheel_speed > 3.5f)
                    ? std::clamp((wheel_brake - 0.25f) / 0.75f, 0.0f, 1.0f) * std::clamp((wheel_speed - 3.0f) / 22.0f, 0.0f, 1.0f) * 58.0f : 0.0f;
                const float hot_pad_smoke = (brake_temp > 260.0f)
                    ? std::clamp((brake_temp - 260.0f) / 450.0f, 0.0f, 1.0f) * 28.0f : 0.0f;
                const float pad_rate      = (active_dust + hot_pad_smoke) * front_bias;
                if (pad_rate > 1.0f)
                {
                    auto* pad = s.BrakeEmitter(vehicle, 12 + i, false);
                    const Vector3 pad_dir = (-forward * sign * 0.65f + normal * 0.35f + outboard * 0.45f).Normalized();
                    pad->GetEntity()->SetPosition(caliper + outboard * 0.08f);
                    pad->SetEmissionDirection(pad_dir);
                    pad->SetStartSpeed(std::clamp(1.6f + wheel_speed * 0.14f, 1.6f, 6.5f));
                    pad->SetEmissionRate(pad_rate);
                    pad->SetGroundPlane(Vector4::Zero);
                }
            }

            Surface surface = sample_surface(wheel, point);
            if (surface.loose <= 0.0f) { s.remainder[i] = 0; continue; }
            const float load = std::clamp(wheel.tire_load / 3500.0f, 0.0f, 1.5f);
            const float rate = std::clamp((motion - 0.8f) * 1.5f + slip_speed * 3.8f, 0.0f, 95.0f) * surface.loose * load;
            if (rate <= 0.0f) continue;
            // Tread ejects backward and upward; lateral slip throws across the car during a slide.
            Vector3 launch = -forward * sign * std::min(7.5f, motion * 0.20f + slip_speed * 0.14f)
                           - axle * std::clamp(lateral * 0.22f, -2.5f, 2.5f)
                           + normal * std::min(2.8f, 0.9f + motion * 0.045f + slip_speed * 0.055f);
            // Dirt stays on the tread into its trailing arc before centrifugal release.
            // Across-width release lets shoulder spray reach exterior sills instead of only wheel wells.
            const Vector3 origin = point + normal * (radius * 0.42f) - forward * sign * (radius * 0.82f);
            auto* debris = s.Emitter(vehicle, i, false);
            auto* dust = s.Emitter(vehicle, i + 4, true);
            debris->GetEntity()->SetPosition(origin);
            debris->SetEmissionDirection(launch.Normalized());
            debris->SetStartSpeed(launch.Length());
            debris->SetGroundPlane(Vector4(normal.x, normal.y, normal.z, -normal.Dot(point)));
            debris->SetEmissionRadius(width * 0.5f);
            debris->SetEmissionRate(rate * 1.35f);
            debris->SetStartColor(surface.color);
            debris->SetEndColor(Color(surface.color.r, surface.color.g, surface.color.b, 0.0f));
            debris->SetStartSize(surface.size * 1.15f * (1.0f + surface.wet * 0.5f));
            debris->SetEndSize(surface.size * 0.85f);
            debris->SetVelocityStretch(surface.grass > 0.5f ? 0.35f : 0.15f);

            // Rich RGB volumetric roostertail dust: stays behind the car, curls in the wake, and shadows the ground
            const float dust_factor = (1.0f - surface.wet * 0.85f) * (1.0f - surface.grass * 0.38f);
            const float vol_dust_rate = rate * dust_factor * 1.15f;
            dust->GetEntity()->SetPosition(point + normal * (radius * 0.30f) - forward * sign * (radius * 0.72f));
            dust->SetEmissionDirection((launch * 0.65f + normal * 0.45f).Normalized());
            dust->SetStartSpeed(std::clamp(launch.Length() * 0.42f, 1.4f, 6.0f));
            dust->SetGroundPlane(Vector4::Zero);
            dust->SetEmissionRate(vol_dust_rate);
            dust->SetStartSize(0.24f);
            dust->SetEndSize(2.35f);
            dust->SetStartColor(Color(surface.dust.x, surface.dust.y, surface.dust.z, 0.62f));
            dust->SetEndColor(Color(surface.dust.x * 1.05f, surface.dust.y * 1.05f, surface.dust.z * 1.05f, 0.0f));
            if (!collects_dirt) { s.remainder[i] = 0; continue; }
            // The dust the tire raises settles on the body grain by grain, the drier and the less grassy the more of it.
            const float dust_rate = rate * (1.0f - surface.wet) * (1.0f - surface.grass * 0.8f) * 0.6f;
            if (dust_rate > 0.0f)
            {
                const float grains = dust_rate * 60000.0f * dt;
                dust_contacts[dust_wheel_count++] = point;
                dust_grains_total                += grains;
                dust_color_sum                   += surface.dust * grains;
                dust_vel_sum                     += hub_velocity * grains;
            }
            // A representative subset of the spray is traced against a cached triangle BVH.
            // The GPU keeps the full plume; deposition cost stays bounded even in a four-wheel burnout.
            s.remainder[i] += std::min(rate * 0.4f, 24.0f) * dt;
            while (s.remainder[i] >= 1.0f && s.drops.size() < 48)
            {
                s.remainder[i] -= 1.0f;
                const Vector3 jitter = axle * ((s.Random()-0.5f) * 0.36f) + normal * ((s.Random()-0.5f) * 0.16f);
                const Vector3 velocity = (launch.Normalized() + jitter).Normalized() * launch.Length() * (0.7f + s.Random()*0.5f) + hub_velocity;
                s.drops.push_back({origin + axle * ((s.Random()-0.5f) * width),velocity,surface,0.0f,s.Random()*100.0f,point,normal});
            }
            s.remainder[i] = std::min(s.remainder[i], 1.0f);
        }
        if (dust_wheel_count > 0 && dust_grains_total > 0.0f)
        {
            CarDirt::Deposit powder;
            powder.color      = dust_color_sum / dust_grains_total;
            powder.moisture   = 0.0f;
            powder.coarseness = 0.0f;
            CarDirt::Dust(vehicle, dust_contacts, dust_wheel_count, dust_vel_sum / dust_grains_total, powder, dust_grains_total);
        }
    }
}
