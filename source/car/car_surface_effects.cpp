/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "car_physics.h"
#include "car_surface_effects.h"
#include "car_replay_effects.h"
#include "car_weather.h"
#include "car.h"
#include "car_simulation.h"
#include "car_dirt.h"
#include "car_rain.h"
#include "../world/world.h"
#include "../world/environment/weather.h"
#include "../world/entity.h"
#include "../world/components/physics.h"
#include "../world/components/render.h"
#include "../world/components/terrain.h"
#include "../world/components/particle_system.h"
#include "../world/components/skid_marks.h"
#include "../world/components/camera.h"
#include "../rhi/vertex.h"
#include "../profiling/profiler.h"
#include "../core/thread_pool.h"
#include "../geometry/mesh.h"
#include "../math/ray.h"
#include "../physics/physics_world.h"
#include <atomic>
#include <bit>
#include <map>
#include <array>
#include <span>

namespace spartan
{
    using namespace math;
    namespace
    {
        struct Surface
        {
            Color color;
            Vector3 dirt, dust;
            float grass = 0.0f;
            float wet = 0.0f;
            float loose = 0.0f;
            float size = 0.0f;
            float coarse = 0.0f;
        };

        // Loose material at the contact. The simulation identifies the collider,
        // the terrain resolves procedural and painted layers inside that collider.
        Surface surface_layer(std::string name, car::surface_type type, const TerrainLayerRule* rule = nullptr)
        {
            Surface s;
            std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            auto named = [&name](const char* word) { return name.find(word) != std::string::npos; };
            if (named("asphalt") || named("concrete"))
                return s;
            const bool grass = type == car::surface_grass || named("grass") || named("meadow") || named("turf") || named("lawn");
            s.loose = 1.0f;
            if (grass || named("moss"))
            {
                s.grass = grass ? 1.0f : 0.15f;
                s.dirt = Vector3(0.18f, 0.16f, 0.06f);
                s.size = 0.034f;
                s.coarse = 0.8f;
            }
            else if ((rule && rule->sand) || named("sand"))
            {
                s.dirt = Vector3(0.52f, 0.42f, 0.28f);
                s.size = 0.022f;
                s.coarse = 0.25f;
            }
            else if ((rule && (rule->flags & TerrainLayerFlags_Snow)) || named("snow"))
            {
                s.dirt = Vector3(0.75f, 0.80f, 0.86f);
                s.size = 0.04f;
                s.coarse = 0.5f;
            }
            else if (type == car::surface_gravel || named("rock") || named("gravel"))
            {
                s.dirt = Vector3(0.30f, 0.27f, 0.23f);
                s.loose = named("rock") ? 0.16f : 0.55f;
                s.size = 0.032f;
                s.coarse = 0.45f;
            }
            else if (named("forest") || (rule && (rule->flags & TerrainLayerFlags_Woodland)))
            {
                s.dirt = Vector3(0.16f, 0.11f, 0.06f);
                s.size = 0.042f;
                s.coarse = 0.7f;
            }
            else if (rule || type == car::surface_dirt || named("dirt") || named("soil") || named("mud"))
            {
                s.dirt = Vector3(0.24f, 0.17f, 0.10f);
                s.wet = named("mud") ? 0.85f : 0.0f;
                s.size = 0.040f;
                s.coarse = 0.65f;
            }
            else
            {
                return Surface{};
            }

            if (rule)
            {
                const auto& tint = rule->particle_tint;
                if (tint[0] >= 0.0f && tint[1] >= 0.0f && tint[2] >= 0.0f)
                    s.dirt = Vector3(tint[0], tint[1], tint[2]);
            }
            return s;
        }

        Surface sample_surface(const car::wheel& wheel, const Vector3& point)
        {
            Surface s;
            if (!wheel.contact_actor || !wheel.contact_actor->userData) return s;
            Entity* ground = static_cast<Entity*>(wheel.contact_actor->userData);
            // A road above terrain must never borrow the biome underneath it.
            Terrain* terrain = Terrain::FromCollider(ground);
            std::array<float, terrain_layer_max> weights{};
            TerrainSurfaceSample sample;
            if (terrain && terrain->SampleLayerWeights(point.x, point.z, weights, &sample))
            {
                const auto& rules = terrain->GetLayerRules();
                for (uint32_t i = 0; i < weights.size(); ++i)
                {
                    if (weights[i] <= 0.0f) continue;
                    const auto& rule = rules[i];
                    const Surface layer = surface_layer(rule.name, car::surface_dirt, &rule);
                    const float weight = weights[i] * layer.loose;
                    s.loose += weight;
                    s.grass += weight * layer.grass;
                    s.wet += weight * layer.wet;
                    s.coarse += weight * layer.coarse;
                    s.size += weight * layer.size;
                    s.dirt += layer.dirt * weight;
                }
                if (s.loose <= 1e-5f) return Surface{};
                const float inv = 1.0f / s.loose;
                s.dirt *= inv;
                s.grass *= inv;
                s.size *= inv;
                s.coarse *= inv;
                s.wet = std::max(s.wet * inv, terrain->GetWetness() + sample.flow * sample.deposition * 0.6f);
            }
            else
            {
                Render* render = ground->GetComponent<Render>();
                Material* material = render ? render->GetMaterial() : nullptr;
                if (material && material->GetProperty(MaterialProperty::IsRoadSurface) > 0.0f)
                    return s;
                std::string layer = ground->GetObjectName();
                if (material)
                {
                    layer += " ";
                    layer += material->GetObjectName();
                }
                s = surface_layer(std::move(layer), wheel.contact_surface);
            }
            if (s.loose <= 0.0f)
                return s;

            // Loose fines scatter more light than the compact ground. Moisture
            // darkens ejected clods and suppresses the airborne fraction.
            const float soaked = Weather::GetWetness() * Weather::GetExposure(point);
            s.wet = std::clamp(s.wet + soaked * 0.65f + wheel.water_depth / 0.0008f, 0.0f, 1.0f);
            const Vector3 color = s.dirt * (0.92f - s.wet * 0.50f);
            s.color = Color(color.x, color.y, color.z, 0.84f);
            // A suspended grain is lit from every side and scatters nearly all of it, so a
            // sunlit plume is far paler than the ground it came from and keeps only its hue.
            s.dust = s.dirt.Lerp(Vector3(1.0f, 0.82f, 0.57f), 0.66f) * (1.0f - s.wet * 0.35f);
            return s;
        }

        struct Triangle { Vector3 a, b, c; };
        struct Node { BoundingBox box; uint32_t first = 0, count = 0, left = 0, right = 0; };

        // Spray traces many short segments against the same car pose. Test four
        // boxes at once and visit the surviving parts in their original order.
        struct alignas(16) BoxPacket
        {
            float min_x[4], min_y[4], min_z[4], max_x[4], max_y[4], max_z[4];

            void Set(size_t lane, const BoundingBox& box)
            {
                const auto& lo = box.GetMin();
                const auto& hi = box.GetMax();
                min_x[lane] = lo.x; min_y[lane] = lo.y; min_z[lane] = lo.z;
                max_x[lane] = hi.x; max_y[lane] = hi.y; max_z[lane] = hi.z;
            }

            void SetTriangles(const RHI_Vertex_PosTexNorTan* vertices, const uint32_t* indices, uint32_t remaining)
            {
                // Pack four live triangle bounds at once. As in BoundingBox, the fourth
                // component of a position load stays inside the vertex and is discarded.
                static_assert(offsetof(RHI_Vertex_PosTexNorTan, pos) + 4 * sizeof(float) <= sizeof(RHI_Vertex_PosTexNorTan));
                __m128 lo[4], hi[4];
                for (uint32_t lane = 0; lane < 4; ++lane)
                {
                    // Repeat the last triangle in unused lanes, which the trace skips.
                    const uint32_t* tri = indices + 3 * std::min(lane, remaining - 1);
                    const __m128 a = _mm_loadu_ps(vertices[tri[0]].pos);
                    const __m128 b = _mm_loadu_ps(vertices[tri[1]].pos);
                    const __m128 c = _mm_loadu_ps(vertices[tri[2]].pos);
                    lo[lane] = _mm_min_ps(a, _mm_min_ps(b, c));
                    hi[lane] = _mm_max_ps(a, _mm_max_ps(b, c));
                }
                _MM_TRANSPOSE4_PS(lo[0], lo[1], lo[2], lo[3]);
                _MM_TRANSPOSE4_PS(hi[0], hi[1], hi[2], hi[3]);
                _mm_store_ps(min_x, lo[0]); _mm_store_ps(min_y, lo[1]); _mm_store_ps(min_z, lo[2]);
                _mm_store_ps(max_x, hi[0]); _mm_store_ps(max_y, hi[1]); _mm_store_ps(max_z, hi[2]);
            }

            uint32_t Overlap(const Vector3& lo, const Vector3& hi) const
            {
                const auto outside = [](const float* lower, const float* upper, float a, float b)
                {
                    return _mm_or_ps(_mm_cmpgt_ps(_mm_load_ps(lower), _mm_set1_ps(b)),
                                     _mm_cmplt_ps(_mm_load_ps(upper), _mm_set1_ps(a)));
                };
                const __m128 x = outside(min_x, max_x, lo.x, hi.x);
                const __m128 y = outside(min_y, max_y, lo.y, hi.y);
                const __m128 z = outside(min_z, max_z, lo.z, hi.z);
                return 15u ^ _mm_movemask_ps(_mm_or_ps(_mm_or_ps(x, y), z));
            }
        };

        // A segment in the receiver's mesh space. Both sides of a thin panel
        // stop spray. Ray::HitDistance culls the back face of each winding.
        struct Segment
        {
            Ray ray;
            float distance;
            Vector3 normal;
            const RHI_Vertex_PosTexNorTan* rest = nullptr;
            Vector3 rest_position;

            void Test(const Vector3& a, const Vector3& b, const Vector3& c, const uint32_t* indices = nullptr)
            {
                Vector3 n, weights;
                float d = ray.HitDistance(a, b, c, &n, rest ? &weights : nullptr);
                const bool reverse = !std::isfinite(d);
                if (reverse)
                    d = ray.HitDistance(a, c, b, &n, rest ? &weights : nullptr);
                if (d >= distance) return;
                distance = d;
                normal = n;
                if (rest && indices)
                {
                    // The compressed tread can move 5 cm away from its contact
                    // patch as it rotates. Carry the same material point onto
                    // the relaxed triangle, keeping winding and weights paired.
                    const Vector3 ra = rest[indices[0]].get_position();
                    const Vector3 rb = rest[indices[reverse ? 2 : 1]].get_position();
                    const Vector3 rc = rest[indices[reverse ? 1 : 2]].get_position();
                    rest_position = ra * weights.x + rb * weights.y + rc * weights.z;
                    normal = (rb - ra).Cross(rc - ra);
                }
            }
        };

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

            void Trace(uint32_t index, Segment& segment) const
            {
                const auto& node = nodes[index];
                if (segment.ray.HitDistance(node.box) >= segment.distance) return;
                if (!node.count)
                {
                    Trace(node.left, segment);
                    Trace(node.right, segment);
                    return;
                }
                for (uint32_t i = node.first; i < node.first + node.count; ++i)
                {
                    const auto& t = triangles[i];
                    segment.Test(t.a, t.b, t.c);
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
        // The 6 cm cage envelope admits many near misses. Fit a tight box to the
        // unique live vertices before unpacking every triangle in the meshlet.
        struct TireMeshlet
        {
            BoundingBox box;
            uint32_t first, count, first_vertex, vertex_count;
            uint64_t tick = 0;
            size_t packet_offset = SIZE_MAX;
            BoundingBox live;

            void Refit(const RHI_Vertex_PosTexNorTan* vertices, const uint32_t* remap)
            {
                static_assert(offsetof(RHI_Vertex_PosTexNorTan, pos) + 4 * sizeof(float) <= sizeof(RHI_Vertex_PosTexNorTan));
                __m128 lo0 = Vector3::Infinity.Simd(), hi0 = Vector3::InfinityNeg.Simd();
                __m128 lo1 = lo0, hi1 = hi0;
                uint32_t i = 0;
                for (; i + 1 < vertex_count; i += 2)
                {
                    const __m128 a = _mm_loadu_ps(vertices[remap[i]].pos);
                    const __m128 b = _mm_loadu_ps(vertices[remap[i + 1]].pos);
                    lo0 = _mm_min_ps(a, lo0); hi0 = _mm_max_ps(a, hi0);
                    lo1 = _mm_min_ps(b, lo1); hi1 = _mm_max_ps(b, hi1);
                }
                if (i < vertex_count)
                {
                    const __m128 p = _mm_loadu_ps(vertices[remap[i]].pos);
                    lo0 = _mm_min_ps(p, lo0); hi0 = _mm_max_ps(p, hi0);
                }
                live = BoundingBox(Vector3(_mm_min_ps(lo0, lo1)), Vector3(_mm_max_ps(hi0, hi1)));
            }
        };

        struct Receiver
        {
            uint64_t entity_id = 0, mesh_id = 0;
            uint32_t sub_mesh = 0;
            int wheel = -1;
            std::shared_ptr<CollisionMesh> collision;
            std::vector<TireMeshlet> tire_meshlets;
            std::vector<BoxPacket> tire_bounds;

            // The cage writes live vertices every physics step. Keep only
            // conservative meshlet bounds and index ranges for these surfaces,
            // never a worker-thread copy of a rolling tyre's contact patch.
            void BindTire(Mesh& mesh, const Matrix& transform)
            {
                const auto& range = mesh.GetSubMesh(sub_mesh).root;
                const auto& meshlets = mesh.GetMeshlets();
                const Vector3 extent = range.aabb.GetSize() / 65535.0f;
                // Same 6 cm world-space envelope as CarPhysics::update_tire_bounds.
                const Vector3 margin = transform.Inverted().Transposed().GetScale().Abs() * 0.06f;
                tire_meshlets.reserve(range.meshlet_count);
                tire_bounds.resize((range.meshlet_count + 3) / 4);
                for (uint32_t i = 0; i < range.meshlet_count; ++i)
                {
                    const auto& m = meshlets[range.meshlet_offset + i];
                    const Vector3 center = range.aabb.GetMin() + extent * Vector3(
                        float(m.center_xy & 65535u), float(m.center_xy >> 16), float(m.center_z_radius & 65535u));
                    const Vector3 radius = margin + extent.Length() * float(m.center_z_radius >> 16);
                    tire_meshlets.push_back({ BoundingBox(center - radius, center + radius),
                        m.first_index_tri_count & MESHLET_FIRST_INDEX_MASK, 3u * (m.first_index_tri_count >> MESHLET_TRI_COUNT_SHIFT),
                        m.first_vertex_vert_count & MESHLET_FIRST_VERTEX_MASK, m.first_vertex_vert_count >> MESHLET_VERT_COUNT_SHIFT });
                    tire_bounds[i / 4].Set(i % 4, tire_meshlets.back().box);
                }
            }
        };

        // The tyre cage is stable only for the duration of this surface tick.
        // Reuse storage, but rebuild bounds on the first ray to visit each meshlet.
        struct TireTraceCache
        {
            uint64_t tick = 0;
            std::vector<BoxPacket> packets;
            size_t used = 0;
        };

        struct Pose
        {
            Receiver* receiver;
            BoundingBox bounds;
            Matrix inverse;
            const Matrix* world = nullptr;
            const RHI_Vertex_PosTexNorTan* vertices = nullptr;
            const RHI_Vertex_PosTexNorTan* rest = nullptr;
            const uint32_t* indices = nullptr;
            std::span<const uint32_t> remap;

            void Trace(Segment& segment, TireTraceCache& cache) const
            {
                if (receiver->collision)
                {
                    receiver->collision->Trace(0, segment);
                    return;
                }
                // The deformed tread is live. Cull its conservative meshlets,
                // then test the actual vertices, including the original winding.
                const Vector3& start = segment.ray.GetStart();
                const Vector3 end = start + segment.ray.GetDirection() * segment.distance;
                const Vector3 pad = (Vector3::Max(start.Abs(), end.Abs()) + Vector3(1.0f)) * 1e-5f;
                const Vector3 lo = Vector3::Min(start, end) - pad;
                const Vector3 hi = Vector3::Max(start, end) + pad;
                const BoundingBox query(lo, hi);
                for (size_t p = 0; p < receiver->tire_bounds.size(); ++p)
                {
                    for (uint32_t mask = receiver->tire_bounds[p].Overlap(lo, hi); mask; mask &= mask - 1)
                    {
                        const size_t index = p * 4 + std::countr_zero(mask);
                        if (index >= receiver->tire_meshlets.size()) break;
                        TireMeshlet& batch = receiver->tire_meshlets[index];
                        if (segment.ray.HitDistance(batch.box) >= segment.distance) continue;
                        if (batch.tick != cache.tick)
                        {
                            batch.tick = cache.tick;
                            batch.packet_offset = SIZE_MAX;
                            if (batch.vertex_count && batch.first_vertex + batch.vertex_count <= remap.size())
                                batch.Refit(vertices, remap.data() + batch.first_vertex);
                            else
                                batch.live = BoundingBox::Infinite;
                        }
                        // Use exactly the padded query passed to the triangle packets.
                        if (batch.live.Intersects(query) == Intersection::Outside) continue;
                        const uint32_t triangles = batch.count / 3;
                        const uint32_t packet_count = (triangles + 3) / 4;
                        size_t& offset = batch.packet_offset;
                        if (offset == SIZE_MAX)
                        {
                            offset = cache.used;
                            cache.used += packet_count;
                            if (cache.packets.size() < cache.used)
                                cache.packets.resize(cache.used);
                            for (uint32_t t = 0; t < triangles; t += 4)
                                cache.packets[offset + t / 4].SetTriangles(vertices, indices + batch.first + t * 3, triangles - t);
                        }
                        for (uint32_t k = 0; k < packet_count; ++k)
                        {
                            for (uint32_t hits = cache.packets[offset + k].Overlap(lo, hi); hits; hits &= hits - 1)
                            {
                                const uint32_t t = k * 4 + std::countr_zero(hits);
                                if (t >= triangles) break;
                                const uint32_t* tri = indices + batch.first + t * 3;
                                segment.Test(vertices[tri[0]].get_position(), vertices[tri[1]].get_position(),
                                             vertices[tri[2]].get_position(), tri);
                            }
                        }
                    }
                }
            }
        };

        struct Hit
        {
            uint64_t id = 0;
            Vector3 position, normal;
        };
        // Accessed only from the world thread; expired entries do not retain world assets.
        static std::map<std::pair<uint64_t, uint32_t>, std::weak_ptr<CollisionMesh>> collision_cache;
    }

    float CarSurfaceEffects::SprayDepth(const car::wheel& wheel)
    {
        if (!wheel.grounded || wheel.tire_load < 50.0f)
            return 0.0f;
        // An explicitly wet surface already has reduced grip, so its solver depth
        // is zero. Only the visual spray needs a film in that case.
        if (wheel.contact_surface == car::surface_wet_asphalt && wheel.water_depth == 0.0f)
            return water_drops::road_film_depth;
        return wheel.water_depth;
    }

    // Shared with replay, where the recorded car has a pose but no live wheel contacts.
    ParticleSystem* CarSurfaceEffects::CreateMist(Entity* root, uint64_t& id)
    {
        Entity* source = World::CreateTransientEmitter(root, "tyre_mist");
        id = source->GetObjectId();
        auto* p = source->GetComponent<ParticleSystem>();
        p->ApplyPreset(ParticlePreset::Steam);
        // Atomised water is a cloud. Marched as a volume it stays white, glows
        // against the sun, shades itself and hangs over the road behind the car.
        p->SetRenderMode(ParticleRenderMode::Volumetric);
        p->SetLightingMode(ParticleLightingMode::Lit);
        p->SetBlendMode(ParticleBlendMode::Alpha);
        p->SetMaxParticles(720);
        p->SetLifetime(1.45f);
        p->SetEmissionRadius(0.13f);
        p->SetStartSize(0.34f);
        p->SetStartColor(Color(0.94f, 0.96f, 0.98f, 0.55f));
        p->SetEndColor(Color(0.94f, 0.96f, 0.98f, 0.0f));
        p->SetDirectionalBlend(1.0f);
        p->SetEmissionConeAngle(0.38f);
        // Air entrained behind the tyre initially carries the droplets with
        // the car. Drag peels the plume away before it reaches the chase lens.
        p->SetVelocityInheritance(0.34f);
        p->SetGravityModifier(-0.16f);
        p->SetDrag(2.6f);
        p->SetWindInfluence(0.70f);
        p->SetTurbulenceStrength(1.1f);
        p->SetChurnStrength(0.04f);
        p->SetThermalStrength(0.0f);
        p->SetVolumeDensity(2.1f);
        p->SetVolumeAnisotropy(0.65f);
        p->SetSoftDepthScale(5.0f);
        p->SetTexture("surfaces/smoke/tire_smoke.png");
        return p;
    }

    struct CarSurfaceEffects::State
    {
        // 0..3: tire_debris, 4..7: tire_dust, 8..11: brake_sparks, 12..15: brake_dust
        // 16..19: ballistic water droplets, 20..23: atomised mist
        // 24..27: torn grass, separate from the soil thrown with it
        // 28..31: sheets of water, 32..35: sheets of soil
        std::array<uint64_t, 36> emitters = {};
        std::array<Plume, 4> plumes{};
        std::vector<Receiver> receivers;
        // IDs persist with the collision meshes. Refresh the borrowed entities before
        // each tick's validation, then share that snapshot with scratches and spray.
        std::vector<uint64_t> receiver_ids;
        std::vector<Entity*> receiver_entities;
        std::array<uint64_t, 5> root_ids = {};
        std::vector<Pose> poses;
        std::vector<BoxPacket> pose_bounds;
        TireTraceCache tire_cache;
        bool prepared = false;
        Vector3 previous_position, air, specific;
        bool active = false;
        float scratch_cooldown = 0.0f;
        uint32_t random = 0x351a73u;
        float Random() { random ^= random << 13; random ^= random >> 17; random ^= random << 5; return (random & 0xffffff) / 16777216.0f; }

        void CacheReceivers(const std::array<Entity*, 5>& roots)
        {
            SP_PROFILE_CPU();
            // Keep the old weak-cache entries alive through tyre cage rebinding.
            std::vector<Receiver> previous;
            previous.swap(receivers);
            receivers.reserve(previous.size());
            std::erase_if(collision_cache, [](const auto& item) { return item.second.expired(); });
            struct BuildRequest { std::shared_ptr<Mesh> mesh; uint32_t sub_mesh; std::shared_ptr<CollisionMesh> collision; };
            std::vector<BuildRequest> builds;
            std::vector<Entity*> entities;
            std::array<size_t, 5> ends{};
            for (size_t i = 0; i < roots.size(); ++i)
            {
                Entity* root = roots[i];
                root_ids[i] = root ? root->GetObjectId() : 0;
                if (root)
                {
                    entities.push_back(root);
                    root->GetDescendants(&entities);
                }
                ends[i] = entities.size();
            }
            for (size_t i = 0; i < entities.size(); ++i)
            {
                Entity* entity = entities[i];
                Render* render = entity->GetComponent<Render>();
                if (!render || !render->GetMesh() || render->HasInstancing()) continue;
                Receiver receiver;
                receiver.wheel = static_cast<int>(std::upper_bound(ends.begin(), ends.end(), i) - ends.begin()) - 1;
                receiver.entity_id = entity->GetObjectId();
                receiver.mesh_id = render->GetMesh()->GetObjectId();
                receiver.sub_mesh = render->GetSubMeshIndex();
                if (receiver.wheel >= 0 && render->GetAllowBlasUpdate())
                {
                    receiver.BindTire(*render->GetMesh(), entity->GetMatrix());
                    receivers.push_back(std::move(receiver));
                    continue;
                }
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
            receiver_ids.resize(receivers.size());
            for (size_t i = 0; i < receivers.size(); ++i)
                receiver_ids[i] = receivers[i].entity_id;
            World::GetEntitiesById(receiver_ids, receiver_entities);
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

        bool ReceiverMeshesChanged()
        {
            World::GetEntitiesById(receiver_ids, receiver_entities);
            for (size_t i = 0; i < receivers.size(); ++i)
            {
                const Receiver& receiver = receivers[i];
                Entity* entity = receiver_entities[i];
                Render* render = entity ? entity->GetComponent<Render>() : nullptr;
                if (!render || !render->GetMesh() || render->GetMesh()->GetObjectId() != receiver.mesh_id ||
                    render->GetSubMeshIndex() != receiver.sub_mesh ||
                    (receiver.wheel >= 0 && render->GetAllowBlasUpdate() != !receiver.collision))
                    return true;
            }
            return false;
        }

        // Snapshot active render poses only when a spray or rain ray actually
        // needs them. Rebase at the vehicle before inversion for small parts
        // far from the world origin. Do not shoot through an unfinished BVH.
        bool Prepare(const CarPhysics& physics)
        {
            if (prepared) return !poses.empty();
            prepared = true;
            poses.clear();
            poses.reserve(receivers.size());
            ++tire_cache.tick;
            tire_cache.used = 0;
            for (size_t i = 0; i < receivers.size(); ++i)
            {
                Receiver& receiver = receivers[i];
                Entity* entity = receiver_entities[i];
                if (!entity || !entity->GetActive()) continue;
                if (receiver.collision)
                {
                    if (!receiver.collision->ready.load(std::memory_order_acquire))
                    {
                        poses.clear();
                        return false;
                    }
                    if (receiver.collision->nodes.empty()) continue;
                }
                Matrix transform = entity->GetMatrix();
                transform.m30 -= previous_position.x;
                transform.m31 -= previous_position.y;
                transform.m32 -= previous_position.z;
                const Vector3 scale = transform.GetScale().Abs();
                if (std::min({scale.x, scale.y, scale.z}) < 1e-6f) continue;
                Pose& pose = poses.emplace_back();
                pose.receiver = &receiver;
                pose.inverse = transform.Inverted();
                if (receiver.collision)
                {
                    pose.bounds = receiver.collision->nodes.front().box * transform;
                }
                else
                {
                    Mesh* mesh = entity->GetComponent<Render>()->GetMesh();
                    const auto& range = mesh->GetSubMesh(receiver.sub_mesh).root;
                    pose.world = &entity->GetMatrix();
                    pose.rest = physics.GetTireRestVertices(static_cast<WheelIndex>(receiver.wheel), receiver.entity_id);
                    pose.vertices = mesh->GetVertices().data() + range.vertex_offset;
                    pose.indices = mesh->GetIndices().data() + range.index_offset;
                    pose.remap = mesh->GetMeshletVertices();
                    const BoundingBox bounds = range.aabb * transform;
                    pose.bounds = BoundingBox(bounds.GetMin() - Vector3(0.06f), bounds.GetMax() + Vector3(0.06f));
                }
            }
            pose_bounds.resize((poses.size() + 3) / 4);
            for (size_t i = 0; i < poses.size(); ++i)
                pose_bounds[i / 4].Set(i % 4, poses[i].bounds);
            // Use the same relative wind and gravity minus acceleration as
            // the droplets on the glass, in the rendered car's orientation.
            SurfaceWater water;
            CarRain::FillSurfaceWater(water);
            const Quaternion rotation = CarRain::GetBakedRoot()->GetRotation();
            air = rotation * water.air;
            specific = rotation * water.specific;
            return !poses.empty();
        }

        // Start is relative to the vehicle origin, axes remain world aligned.
        // Segment fractions compare exactly across differently scaled meshes.
        bool Trace(const Vector3& start, const Vector3& step, Hit* hit, int ignore_wheel = -1, int only_wheel = -1)
        {
            const Vector3 end = start + step;
            const Vector3 lo = Vector3::Min(start, end);
            const Vector3 hi = Vector3::Max(start, end);
            float fraction = 1.0f;
            for (size_t p = 0; p < pose_bounds.size(); ++p)
            for (uint32_t mask = pose_bounds[p].Overlap(lo, hi); mask; mask &= mask - 1)
            {
                const size_t index = p * 4 + std::countr_zero(mask);
                if (index >= poses.size()) break;
                const Pose& pose = poses[index];
                const int wheel = pose.receiver->wheel;
                if ((ignore_wheel >= 0 && wheel == ignore_wheel) || (only_wheel >= 0 && wheel != only_wheel)) continue;
                const Vector3 delta = pose.inverse * Vector4(step, 0.0f);
                const float length = delta.Length();
                if (length <= 1e-8f) continue;
                Segment segment{ Ray(pose.inverse * start, delta), fraction * length, Vector3::Zero, hit ? pose.rest : nullptr, Vector3::Zero };
                pose.Trace(segment, tire_cache);
                if (segment.distance >= fraction * length) continue;
                if (!hit) return true; // rain only asks whether the segment is blocked
                fraction = segment.distance / length;
                hit->id = pose.receiver->entity_id;
                hit->position = pose.rest ? *pose.world * segment.rest_position : previous_position + (start + step * fraction);
                hit->normal = Vector3(pose.inverse.Transposed() * Vector4(segment.normal, 0.0f)).Normalized();
            }
            return fraction < 1.0f;
        }

        void Spray(int wheel, const Vector3& patch, const Vector3& release, const Vector3& up, const Vector3& outboard,
            const Vector3& launch, const Vector3& rolling, float radius, float width, float count, const CarDirt::Deposit& deposit)
        {
            const int samples = static_cast<int>(count + Random());
            if (!samples || radius <= 0.0f || width <= 0.0f) return;
            const float speed = launch.Length();
            const Vector3 contact = patch - previous_position;
            const Vector3 hub = contact + up * radius;
            const float wet = deposit.moisture;
            const float spin = rolling.Length();
            const float carried = (0.08f + 0.10f * wet) * std::clamp((spin - 1.0f) / 5.0f, 0.0f, 1.0f);
            for (int i = 0; i < samples; ++i)
            {
                // Ground transfer goes through the tread actually touching the
                // road this step, including a locked wheel and individual lugs.
                Hit hit;
                const Vector3 tread = contact + outboard * ((Random() - 0.5f) * width * 0.94f);
                if (Trace(tread - up * 0.12f, up * (0.12f + radius * 0.36f), &hit, -1, wheel))
                {
                    const float size = std::clamp(width * (0.12f + 0.1f * Random()), 0.018f, 0.060f);
                    CarDirt::Impact(hit.id, hit.position, hit.normal, size, 0.4f + 0.45f * wet, deposit);
                }
                if (speed < 0.1f) continue;

                const float fan = Random();
                const bool inward = fan < 0.30f;
                const bool return_jet = fan >= 0.30f && fan < 0.46f;
                const bool shoulder = fan >= 0.65f;
                Vector3 p = release - previous_position;
                Vector3 v = launch;
                if (inward)
                {
                    // Displaced material squirts from the inside shoulder under
                    // the upright. The lateral slip of the contact patch can
                    // bend this sheet away from the suspension on a slide.
                    p = contact - outboard * (width * 0.49f) + up * 0.02f;
                    v = launch * (0.06f + 0.28f * Random()) + outboard * (0.65f * launch.Dot(outboard));
                    v += (up * (0.24f + 0.6f * Random()) - outboard * (0.32f + 0.48f * Random())) * speed;
                }
                else if (return_jet)
                {
                    // A shoulder splash rises clear of the tyre and folds back
                    // onto the sidewall, spokes or brakes. Test the source wheel
                    // here too, since this ray starts outside its sidewall.
                    const Vector3 side = Random() < 0.7f ? outboard : -outboard;
                    p = contact + side * (0.5f * width + radius * (0.15f + 0.25f * Random())) + up * 0.02f;
                    v = launch * (0.28f * Random()) + (up * (0.5f + 0.5f * Random()) - side * (0.13f + 0.32f * Random())) * speed;
                }
                else if (fan < 0.46f + carried)
                {
                    // Slurry trapped between lugs releases farther around the
                    // trailing arc. Its tangent can strike the inside of an
                    // arch even when the low plume flies past the whole car.
                    const float angle = 1.3f + 1.95f * Random();
                    const Vector3 radial = -up * cosf(angle) - rolling * (sinf(angle) / spin);
                    p = hub + radial * (radius + 0.008f) + outboard * ((Random() - 0.5f) * width);
                    v = up * (spin * sinf(angle)) - rolling * cosf(angle);
                    v += outboard * (launch.Dot(outboard) + (Random() - 0.5f) * spin * 0.34f);
                }
                else
                {
                    const float lane = shoulder ? 0.35f + 0.15f * Random() : Random() - 0.5f;
                    p += outboard * (width * lane);
                    v += outboard * (speed * (shoulder ? 0.12f + 0.26f * Random() : (Random() - 0.5f) * 0.48f));
                    v += up * (speed * (Random() - 0.5f) * 0.64f);
                }
                const float drag = shoulder ? 2.1f + 3.5f * Random() : 0.8f;
                const float turn = 0.65f + 1.25f * Random();
                bool clear = return_jet;
                float path = 0.0f;
                for (int j = 0; j < 24 && path < 2.4f; ++j)
                {
                    // Integrate shorter chords near the tyre where the flow
                    // bends rapidly. Each chord is swept, even over thin rods.
                    Vector3 force = specific + (air - v) * drag;
                    if (shoulder)
                    {
                        const float wake = std::clamp((path / width - 0.14f) / 0.58f, 0.0f, 1.0f);
                        force -= outboard * (turn * wake * speed / width * std::max(0.0f, v.Dot(outboard) + 0.24f * speed));
                    }
                    const float h = std::min(0.02f, (path < 0.35f ? 0.055f : 0.14f) / std::max(v.Length(), 0.1f));
                    const Vector3 step = (v + force * (0.5f * h)) * h;
                    v += force * h;
                    if (Trace(p, step, &hit, clear ? -1 : wheel))
                    {
                        const float incidence = std::max(0.0f, -v.Dot(hit.normal));
                        const float energy = std::clamp((incidence + 0.45f * v.Length()) / 10.0f, 0.25f, 1.0f);
                        const float size = (deposit.rinse ? 0.05f : 0.021f + 0.015f * wet) * (0.55f + 0.85f * Random());
                        CarDirt::Impact(hit.id, hit.position, hit.normal, std::clamp(size, 0.012f, 0.060f), 0.35f + 0.65f * energy, deposit, v);
                        break;
                    }
                    p += step;
                    path += step.Length();
                    if ((p - contact).Dot(up) < 0.0f) break;
                    const Vector3 from_hub = p - hub;
                    const float lateral = from_hub.Dot(outboard);
                    const float clearance = radius + 0.04f;
                    clear |= fabsf(lateral) > width * 0.5f + 0.03f || from_hub.LengthSquared() - lateral * lateral > clearance * clearance;
                }
            }
        }

        ParticleSystem* Emitter(Entity* vehicle, int index, bool dust)
        {
            Entity* e = World::GetEntityById(emitters[index]);
            if (!e)
            {
                e = World::CreateTransientEmitter(vehicle, dust ? "tire_dust" : "tire_debris");
                emitters[index] = e->GetObjectId();
                auto* p = e->GetComponent<ParticleSystem>();
                p->ApplyPreset(ParticlePreset::Dust);
                p->SetRenderMode(dust ? ParticleRenderMode::Volumetric : ParticleRenderMode::Clod);
                p->SetLightingMode(ParticleLightingMode::Lit);
                p->SetBlendMode(ParticleBlendMode::Alpha);
                p->SetMaxParticles(dust ? 1300 : 640);
                p->SetEmissionRate(0.0f);
                p->SetLifetime(dust ? 4.2f : 1.15f);
                p->SetEmissionRadius(dust ? 0.20f : 0.12f);
                p->SetDirectionalBlend(1.0f);
                p->SetEmissionConeAngle(dust ? 0.42f : 0.26f);
                // Ballistic particles receive the measured world velocity at release.
                p->SetVelocityInheritance(dust ? 0.20f : 0.0f);
                p->SetGravityModifier(dust ? -0.015f : -1.0f);
                p->SetDrag(dust ? 1.65f : 0.45f);
                p->SetTurbulenceStrength(dust ? 1.15f : 0.18f);
                p->SetWindInfluence(dust ? 0.75f : 0.22f);
                p->SetEmissiveStrength(0.0f);
                if (dust)
                {
                    p->SetVolumeDensity(2.3f);
                    p->SetVolumeAnisotropy(0.45f);
                    p->SetRollupStrength(2.2f);
                    p->SetThermalStrength(0.55f);
                    p->SetChurnStrength(0.045f);
                    p->SetSoftDepthScale(3.5f);
                    p->SetTexture("surfaces/smoke/tire_smoke.png");
                }
            }
            return e->GetComponent<ParticleSystem>();
        }

        ParticleSystem* GrassEmitter(Entity* vehicle, int wheel)
        {
            uint64_t& id = emitters[wheel + 24];
            if (Entity* e = World::GetEntityById(id))
                return e->GetComponent<ParticleSystem>();
            Entity* e = World::CreateTransientEmitter(vehicle, "tire_grass");
            id = e->GetObjectId();
            auto* p = e->GetComponent<ParticleSystem>();
            p->ApplyPreset(ParticlePreset::Dust);
            p->SetRenderMode(ParticleRenderMode::GrassClipping);
            p->SetLightingMode(ParticleLightingMode::Lit);
            p->SetBlendMode(ParticleBlendMode::Alpha);
            p->SetMaxParticles(1800);
            p->SetLifetime(1.45f);
            p->SetStartSize(0.072f);
            p->SetEndSize(0.064f);
            p->SetVelocityInheritance(0.0f);
            p->SetVelocityStretch(0.0f);
            p->SetDirectionalBlend(0.94f);
            p->SetEmissionConeAngle(0.46f);
            p->SetGravityModifier(-1.0f);
            p->SetDrag(1.35f);
            p->SetTurbulenceStrength(0.40f);
            p->SetWindInfluence(0.80f);
            p->SetSoftDepthScale(100.0f);
            p->SetEmissiveStrength(0.0f);
            return p;
        }

        // The body of the splash. Each sprite is a torn sheet, so a few dozen of
        // them carry the threads and drops of tens of thousands of particles.
        ParticleSystem* SheetEmitter(Entity* vehicle, int index, bool liquid)
        {
            if (Entity* e = World::GetEntityById(emitters[index]))
                return e->GetComponent<ParticleSystem>();
            Entity* e = World::CreateTransientEmitter(vehicle, liquid ? "tyre_sheet" : "tire_roost");
            emitters[index] = e->GetObjectId();
            auto* p = e->GetComponent<ParticleSystem>();
            p->ApplyPreset(ParticlePreset::Dust);
            p->SetRenderMode(liquid ? ParticleRenderMode::WaterSpray : ParticleRenderMode::DirtSpray);
            p->SetLightingMode(ParticleLightingMode::Lit);
            p->SetBlendMode(ParticleBlendMode::Alpha);
            p->SetMaxParticles(560);
            p->SetEmissionRate(0.0f);
            p->SetLifetime(liquid ? 0.70f : 0.62f);
            p->SetVelocityInheritance(0.0f);
            p->SetVelocityStretch(liquid ? 1.0f : 0.8f);
            p->SetDirectionalBlend(1.0f);
            p->SetEmissionConeAngle(liquid ? 0.30f : 0.26f);
            p->SetGravityModifier(-1.0f);
            p->SetDrag(liquid ? 1.7f : 1.3f);
            p->SetTurbulenceStrength(0.35f);
            p->SetWindInfluence(0.35f);
            p->SetSoftDepthScale(7.0f);
            p->SetEmissiveStrength(0.0f);
            return p;
        }

        ParticleSystem* WaterEmitter(Entity* vehicle, int index, bool mist)
        {
            if (Entity* e = World::GetEntityById(emitters[index]))
                return e->GetComponent<ParticleSystem>();
            if (mist)
                return CreateMist(vehicle, emitters[index]);

            Entity* e = World::CreateTransientEmitter(vehicle, "tyre_splash");
            emitters[index] = e->GetObjectId();
            auto* p = e->GetComponent<ParticleSystem>();
            p->ApplyPreset(ParticlePreset::Rain);
            p->SetLightingMode(ParticleLightingMode::Lit);
            p->SetMaxParticles(3400);
            p->SetLifetime(0.72f);
            p->SetEndSize(0.003f);
            p->SetEndColor(Color(0.86f, 0.90f, 0.93f, 0.0f));
            p->SetVelocityStretch(1.20f);
            p->SetGravityModifier(-1.0f);
            p->SetDrag(1.9f);
            p->SetTurbulenceStrength(0.30f);
            p->SetWindInfluence(0.40f);
            p->SetSoftDepthScale(34.0f);
            return p;
        }

        ParticleSystem* BrakeEmitter(Entity* vehicle, int index, bool sparks)
        {
            Entity* e = World::GetEntityById(emitters[index]);
            if (!e)
            {
                e = World::CreateTransientEmitter(vehicle, sparks ? "brake_sparks" : "brake_dust");
                emitters[index] = e->GetObjectId();
                auto* p = e->GetComponent<ParticleSystem>();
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
                    p->SetStartSize(0.012f);
                    p->SetEndSize(0.002f);
                    p->SetStartColor(Color(1.0f, 0.88f, 0.58f, 1.0f));
                    p->SetEndColor(Color(1.0f, 0.22f, 0.02f, 0.0f));
                    p->SetEmissiveStrength(9.0f);
                    p->SetVelocityStretch(0.6f);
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
                    p->SetTexture("surfaces/smoke/tire_smoke.png");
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
                // A physics contact still needs the nearest mesh to distinguish
                // painted panels from glass and trim. Wheels do not take scratches.
                for (size_t i = 0; i < receivers.size(); ++i)
                {
                    const Receiver& receiver = receivers[i];
                    if (receiver.wheel >= 0) continue;
                    if (!receiver.collision->ready.load(std::memory_order_acquire) || receiver.collision->nodes.empty()) continue;
                    Entity* entity = receiver_entities[i];
                    Render* render = entity ? entity->GetComponent<Render>() : nullptr;
                    if (!render) continue;
                    const math::BoundingBox& box = render->GetBoundingBox();
                    const Vector3 clamped(
                        std::clamp(contact_position.x, box.GetMin().x, box.GetMax().x),
                        std::clamp(contact_position.y, box.GetMin().y, box.GetMax().y),
                        std::clamp(contact_position.z, box.GetMin().z, box.GetMax().z)
                    );
                    if ((contact_position - clamped).LengthSquared() >= closest) continue;
                    float distance = closest;
                    Vector3 p, n;
                    receiver.collision->Nearest(0, contact_position, entity->GetMatrix(), distance, p, n);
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
    };

    CarSurfaceEffects::CarSurfaceEffects() : m_state(std::make_unique<State>()) {}
    CarSurfaceEffects::~CarSurfaceEffects() = default;

    // Keep playback sources separate so that a rewind can discard the previous
    // plume without editing the live emitters or advancing the physics scene.
    struct CarReplayState
    {
        CarSurfaceEffects::State particles;
        std::array<uint64_t, 4> smoke = {};
        std::vector<uint64_t> hidden;
        bool first_frame = true;

        template<typename Visit>
        static void LiveSources(Car* car, Visit visit)
        {
            if (auto* effects = car->GetSurfaceEffects())
            {
                const auto& ids = effects->m_state->emitters;
                for (uint32_t i = 0; i < ids.size(); ++i)
                    if (Entity* e = ids[i] ? World::GetEntityById(ids[i]) : nullptr)
                        if (auto* p = e->GetComponent<ParticleSystem>()) visit(i, p);
            }
            if (auto* physics = car->GetRootEntity()->GetComponent<Physics>())
            {
                for (uint32_t i = 0; i < 4; ++i)
                {
                    Entity* wheel = CarPhysics::Get(*physics).GetWheelEntity(static_cast<WheelIndex>(i));
                    if (Entity* e = wheel ? wheel->GetChildByName("tire_smoke") : nullptr)
                        if (auto* p = e->GetComponent<ParticleSystem>()) visit(CarReplayEffects::smoke_start + i, p);
                }
            }
        }

        // Preserve channel numbers in takes across builds with different
        // surface presets. A missing preset should only skip that emitter.
        template<typename Surface>
        static ParticleSystem* SurfaceSource(Surface& surface, Entity* root, uint32_t i)
        {
            if (i < 8)  return surface.Emitter(root, i, i >= 4);
            if (i < 16) return surface.BrakeEmitter(root, i, i < 12);
            if (i < 24) return surface.WaterEmitter(root, i, i >= 20);
            if (i < 28) return surface.GrassEmitter(root, i - 24);
            if constexpr (requires { surface.SheetEmitter(root, i, true); })
                return surface.SheetEmitter(root, i, i < 32);
            return nullptr;
        }

        ParticleSystem* Source(Entity* root, uint32_t i)
        {
            if (i < CarReplayEffects::smoke_start) return SurfaceSource(particles, root, i);
            uint64_t& id = smoke[i - CarReplayEffects::smoke_start];
            if (Entity* e = id ? World::GetEntityById(id) : nullptr)
                return e->GetComponent<ParticleSystem>();
            Entity* e = World::CreateTransientEmitter(root, "replay_tire_smoke");
            id = e->GetObjectId();
            auto* p = e->GetComponent<ParticleSystem>();
            Entity* wheel = nullptr;
            if (auto* physics = root->GetComponent<Physics>())
                wheel = CarPhysics::Get(*physics).GetWheelEntity(static_cast<WheelIndex>(i - CarReplayEffects::smoke_start));
            Entity* original = wheel ? wheel->GetChildByName("tire_smoke") : nullptr;
            if (auto* live = original ? original->GetComponent<ParticleSystem>() : nullptr)
                p->CopyFrom(*live);
            else
                p->ApplyPreset(ParticlePreset::TireSmoke);
            return p;
        }

        void Tick(Entity* root, const CarReplayEffects& effects, const Vector3& velocity, float step)
        {
            auto stop = [&](uint64_t id)
            {
                if (Entity* e = id ? World::GetEntityById(id) : nullptr)
                {
                    auto* p = e->GetComponent<ParticleSystem>();
                    p->SetPlaybackMotion(step, velocity);
                    p->SetEmissionRate(0);
                    p->SetVortexStrength(0);
                    p->SetWakeStrength(0);
                }
            };
            for (auto id : particles.emitters) stop(id);
            for (auto id : smoke) stop(id);

            const Vector3 position = root->GetPosition();
            for (const auto& s : effects.sources)
            {
                auto* p = Source(root, s.index);
                if (!p) continue;
                p->SetPlaybackMotion(step, velocity);
                if (first_frame) p->SeedPlayback();
                p->GetEntity()->SetPosition(position + s.offset);
                p->SetEmissionRate(s.rate);
                p->SetEmissionDirection(s.launch);
                p->SetStartSpeed(s.launch.Length());
                p->SetEmissionRadius(s.radius);
                p->SetEmissionConeAngle(s.cone);
                p->SetStartSize(s.start_size);
                p->SetEndSize(s.end_size);
                p->SetStartColor(Color(s.color.x, s.color.y, s.color.z, s.opacity));
                p->SetEndColor(Color(s.end_color.x, s.end_color.y, s.end_color.z, 0));
                p->SetGroundPlane(Vector4(s.normal.x, s.normal.y, s.normal.z, s.plane));
                if (s.HasGlow()) p->SetEmissiveStrength(s.glow);
                if (s.HasHeat()) p->SetThermalStrength(s.heat);
                if (s.HasVortex())
                {
                    p->SetVortexCenter(position + s.center);
                    p->SetVortexAxis(s.axis);
                    p->SetVortexStrength(s.vortex);
                    p->SetVortexRadius(s.vortex_radius);
                    p->SetWakeStrength(s.wake);
                    p->SetRollupStrength(s.rollup);
                }
                if (s.index >= CarReplayEffects::smoke_start)
                {
                    p->SetLifetime(s.lifetime);
                    p->SetVelocityInheritance(s.inheritance);
                    p->SetDirectionalBlend(s.blend);
                    p->SetThermalDecay(s.decay);
                    p->SetTurbulenceStrength(s.turbulence);
                    p->SetChurnStrength(s.churn);
                }
            }
            first_frame = false;
        }
    };

    static std::map<uint64_t, CarReplayState> replay_effects;

    void CaptureCarReplayEffects(Car* car, CarReplayEffects& effects)
    {
        effects = {};
        Entity* root = car ? car->GetRootEntity() : nullptr;
        if (!root) return;
        if (auto* marks = root->GetComponent<SkidMarks>()) marks->CaptureReplay(effects);
        if (auto* physics = root->GetComponent<Physics>())
        {
            auto& body = CarPhysics::Get(*physics);
            if (auto* sim = body.GetVehicleSimulation(); sim && body.IsVehicleSimulationActive())
                for (int i = 0; i < 4; ++i)
                    effects.film += 0.25f * std::clamp(CarSurfaceEffects::SprayDepth(sim->get_wheel_state(i)) /
                        water_drops::road_film_depth, 0.f, 2.f);
        }
        const Vector3 position = root->GetPosition();
        CarReplayState::LiveSources(car, [&](uint32_t index, ParticleSystem* p)
        {
            if (p->GetEmissionRate() <= 0 || !p->GetEntity()->GetActive()) return;
            auto& s = effects.sources.emplace_back();
            s.index = index;
            s.offset = p->GetEntity()->GetPosition() - position;
            s.launch = p->GetEmissionDirection() * p->GetStartSpeed();
            s.rate = p->GetEmissionRate();
            s.radius = p->GetEmissionRadius();
            s.cone = p->GetEmissionConeAngle();
            s.start_size = p->GetStartSize();
            s.end_size = p->GetEndSize();
            const auto& start = p->GetStartColor();
            const auto& end = p->GetEndColor();
            s.color = Vector3(start.r, start.g, start.b);
            s.opacity = start.a;
            s.end_color = Vector3(end.r, end.g, end.b);
            const auto& plane = p->GetGroundPlane();
            s.normal = Vector3(plane.x, plane.y, plane.z);
            s.plane = plane.w;
            s.glow = p->GetEmissiveStrength();
            s.heat = p->GetThermalStrength();
            if (s.HasVortex())
            {
                s.center = p->GetVortexCenter() - position;
                s.axis = p->GetVortexAxis();
                s.vortex = p->GetVortexStrength();
                s.vortex_radius = p->GetVortexRadius();
                s.wake = p->GetWakeStrength();
                s.rollup = p->GetRollupStrength();
            }
            if (index >= CarReplayEffects::smoke_start)
            {
                s.lifetime = p->GetLifetime();
                s.inheritance = p->GetVelocityInheritance();
                s.blend = p->GetDirectionalBlend();
                s.decay = p->GetThermalDecay();
                s.turbulence = p->GetTurbulenceStrength();
                s.churn = p->GetChurnStrength();
            }
        });
    }

    static CarReplayState& ReplayStateFor(Car* car)
    {
        auto [it, added] = replay_effects.try_emplace(car->GetRootEntity()->GetObjectId());
        if (added)
            CarReplayState::LiveSources(car, [&](uint32_t, ParticleSystem* p)
            {
                p->SetReplayHidden(true);
                it->second.hidden.push_back(p->GetEntity()->GetObjectId());
            });
        return it->second;
    }

    void ReplayCarSkidMarks(Car* car, const CarReplayEffects& effects, float source_time)
    {
        if (Entity* root = car ? car->GetRootEntity() : nullptr)
            if (auto* marks = root->GetComponent<SkidMarks>())
            {
                ReplayStateFor(car);
                marks->ApplyReplay(effects, source_time, false);
            }
    }

    void SubmitCarReplayEffects(Car* car, const CarReplayEffects& effects, const Vector3& velocity, float source_time, float source_step)
    {
        if (Entity* root = car ? car->GetRootEntity() : nullptr)
        {
            const float step = std::clamp(source_step, 0.f, 0.1f);
            ReplayStateFor(car).Tick(root, effects, velocity, step);
            if (auto* marks = root->GetComponent<SkidMarks>()) marks->ApplyReplay(effects, source_time, true);
            SubmitReplayCarWeather(car, velocity, step, effects.film);
        }
    }

    void ResetCarReplayEffects()
    {
        for (const auto& [id, state] : replay_effects)
        {
            if (Entity* root = World::GetEntityById(id))
                if (auto* marks = root->GetComponent<SkidMarks>()) marks->EndReplay();
            for (auto hidden : state.hidden)
                if (Entity* e = World::GetEntityById(hidden))
                    if (auto* p = e->GetComponent<ParticleSystem>()) p->SetReplayHidden(false);
            auto retire = [](uint64_t source)
            {
                if (Entity* e = source ? World::GetEntityById(source) : nullptr)
                {
                    e->SetActive(false);
                    World::RemoveEntity(e);
                }
            };
            for (auto source : state.particles.emitters) retire(source);
            for (auto source : state.smoke) retire(source);
        }
        replay_effects.clear();
    }

    CarSurfaceEffects::Plume CarSurfaceEffects::GetWheelPlume(uint32_t index) const
    {
        return index < m_state->plumes.size() ? m_state->plumes[index] : Plume{};
    }

    void CarSurfaceEffects::Tick(Entity* vehicle, float delta_time, bool playing)
    {
        SP_PROFILE_CPU();
        // Smoke and spray read the roof grid, so exhaust in a garage is not lit by open sky.
        if (playing)
        {
            Weather::RequestShelter();
        }
        auto& s = *m_state;
        s.plumes = {};
        auto* physics = vehicle->GetComponent<Physics>();
        auto* sim = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
        if (!sim) return;
        for (uint64_t id : s.emitters)
        {
            if (!id) continue;
            if (Entity* e = World::GetEntityById(id))
                if (auto* p = e->GetComponent<ParticleSystem>()) p->SetEmissionRate(0.0f);
        }
        if (!playing || !sim->get_body() || !CarPhysics::Get(*physics).IsVehicleSimulationActive())
        {
            if (!playing)
            {
                World::GetEntitiesById(s.receiver_ids, s.receiver_entities);
                for (Entity* e : s.receiver_entities)
                    if (e)
                        if (auto* r = e->GetComponent<Render>()) r->ClearDecals();
                if (vehicle == CarRain::GetBakedRoot()) CarDirt::Clear();
            }
            s.active = false;
            s.scratch_cooldown = 0.0f;
            return;
        }
        const bool collects_dirt = vehicle == CarRain::GetBakedRoot() && CarDirt::IsActive();
        // Traffic vehicles across the island only need detailed effects near the camera.
        if (auto* camera = World::GetCamera(); camera && !collects_dirt)
        {
            if ((camera->GetEntity()->GetPosition() - vehicle->GetPosition()).LengthSquared() > 60.0f * 60.0f)
            {
                s.previous_position = vehicle->GetPosition();
                return;
            }
        }
        if (!std::isfinite(delta_time) || delta_time <= 0.0f) return;
        const float dt = std::min(delta_time, 0.1f);
        const bool teleport = !s.active || (vehicle->GetPosition() - s.previous_position).LengthSquared() > 100.0f;
        auto& car_physics = CarPhysics::Get(*physics);
        std::array<Entity*, 5> roots{car_physics.GetChassisEntity()};
        if (collects_dirt)
            for (int i = 0; i < 4; ++i)
                roots[i + 1] = car_physics.GetWheelEntity(static_cast<WheelIndex>(i));
        bool roots_changed = false;
        for (size_t i = 0; i < roots.size(); ++i)
            roots_changed |= s.root_ids[i] != (roots[i] ? roots[i]->GetObjectId() : 0);
        const bool mesh_changed = roots_changed || s.ReceiverMeshesChanged();
        // Waking physics or teleporting changes transforms, not mesh topology.
        // Keep the trees instead of rebuilding them on every traffic activation.
        if (s.receivers.empty() || mesh_changed)
            s.CacheReceivers(roots);
        if (teleport || mesh_changed)
            s.scratch_cooldown = 0.0f;
        else
            s.Scratch(vehicle, dt);
        s.active = true;
        s.previous_position = vehicle->GetPosition();
        s.prepared = false;
        if (collects_dirt)
            CarDirt::Rain(dt, [&](const Vector3& start, const Vector3& end)
            {
                return !s.Prepare(car_physics) || s.Trace(start - s.previous_position, end - start, nullptr);
            });
        for (int i = 0; i < 4; ++i)
        {
            const auto& wheel = sim->get_wheel_state(i);
            if (!wheel.grounded || wheel.tire_load < 50.0f) continue;
            const auto wi = static_cast<WheelIndex>(i);
            const Vector3 point = car_physics.GetWheelContactPoint(wi);
            const Vector3 normal = car_physics.GetWheelContactNormal(wi).Normalized();
            const auto* body = sim->get_multibody_state().corners[i].wheel_body;
            Vector3 axle;
            if (body)
            {
                const auto axis = body->getGlobalPose().q.rotate(physx::PxVec3(1, 0, 0));
                axle = Vector3(axis.x, axis.y, axis.z);
            }
            else
                axle = vehicle->GetRight();
            const Vector3 tangent = axle.Cross(normal);
            if (tangent.LengthSquared() < 0.0001f) continue;
            const Vector3 forward = tangent.Normalized();
            const Vector3 across = normal.Cross(forward);
            const Vector3 outboard = (point - vehicle->GetPosition()).Dot(across) >= 0.0f ? across : -across;
            const float radius = wheel.effective_radius > 0.0f ? wheel.effective_radius : sim->get_config().wheel_radius_for(i);
            const float width = car_physics.GetWheelWidth(wi);
            const float tread = wheel.angular_velocity * radius;
            // Match the tyre solver's steered, cambered contact frame. This removes
            // suspension travel and accounts for moving ground and steering rates.
            const auto velocity = sim->tire_road_velocity(i);
            const Vector3 carrier(velocity.x, velocity.y, velocity.z);
            const float longitudinal = carrier.Dot(forward);
            const float lateral = carrier.Dot(across);
            const float sign = fabsf(tread) > 0.5f ? (tread > 0 ? 1.0f : -1.0f) : (longitudinal >= 0 ? 1.0f : -1.0f);

            // Per-wheel GPU brake particles: incandescent bouncing rotor sparks + dark charcoal volumetric brake dust/pad smoke
            {
                const float wheel_speed = fabsf(tread);
                const float brake_temp  = sim->get_wheel_brake_temp(i);
                const Vector3 wheel_hub = point + normal * radius;
                const Vector3 caliper   = wheel_hub - forward * sign * (radius * 0.42f) - normal * (radius * 0.35f) + outboard * (width * 0.24f);

                // Pad dust follows actual friction work, so regenerative braking
                // and a stationary locked rotor cannot manufacture a dark plume.
                const float brake_power = fabsf(wheel.force_debug.brake_torque * wheel.angular_velocity);
                const float dust = std::clamp((brake_power - 30000.0f) / 100000.0f, 0.0f, 1.0f);

                // A fading hot disc continues to smoke after the pedal is released.
                const auto& spec = sim->get_spec();
                const float onset = std::max(340.0f, spec.brake_optimal_temp);
                const float heat = std::clamp((brake_temp - onset) / std::max(spec.brake_fade_temp - onset, 1.0f), 0.0f, 1.0f);
                const float fade = std::clamp((0.90f - wheel.brake_efficiency) / 0.30f, 0.0f, 1.0f);
                const float haze = heat * fade;
                const float dry = 1.0f - std::clamp(wheel.water_depth / 0.01f, 0.0f, 1.0f);

                // Line lock can hold one axle while the other spins freely.
                const float glow = std::clamp((brake_temp - std::max(480.0f, onset)) / 200.0f, 0.0f, 1.0f);
                const float spark_rate = 65.0f * glow * dust * dry;
                if (spark_rate > 1.0f && wheel_speed > 5.0f)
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

                const float pad_rate = (dust * 8.0f + haze * 58.0f) * dry;
                if (pad_rate > 1.0f)
                {
                    auto* pad = s.BrakeEmitter(vehicle, 12 + i, false);
                    const float throw_speed = std::min(wheel_speed * 0.14f, 4.5f);
                    const Vector3 launch = -forward * sign * throw_speed + normal * (0.25f + haze * 0.65f) + outboard * (0.22f + throw_speed * 0.35f);
                    const float shade = 0.20f + 0.30f * haze;
                    pad->GetEntity()->SetPosition(caliper + outboard * 0.08f);
                    pad->SetEmissionDirection(launch.Normalized());
                    pad->SetStartSpeed(launch.Length());
                    pad->SetStartColor(Color(shade, shade, shade + 0.02f, 0.14f + 0.27f * haze));
                    pad->SetThermalStrength(0.25f + haze * 1.65f);
                    pad->SetEmissionRate(pad_rate);
                    pad->SetGroundPlane(Vector4::Zero);
                }
            }

            const float spin = fabsf(tread);
            const float travel = sqrtf(longitudinal * longitudinal + lateral * lateral);
            const float motion = std::max(spin, travel);
            if (motion <= 0.8f) continue;

            const Surface surface = sample_surface(wheel, point);
            s.plumes[i] = {surface.dust, surface.loose, surface.wet};
            const float depth = SprayDepth(wheel);
            if (surface.loose <= 0.0f && depth <= 0.0f) continue;

            // Area swept per second, with additional material dug out by sliding.
            // Both wheels of a locked axle can plough water even without rolling.
            const float slip = sqrtf((tread - longitudinal) * (tread - longitudinal) + lateral * lateral);
            const float scrub = std::clamp(slip / 18.0f + wheel.slip_power / 75000.0f, 0.0f, 1.0f);
            const float load = sqrtf(std::clamp((wheel.tire_load - 50.0f) / 3450.0f, 0.0f, 1.8f));
            const float area = width * (motion - 0.8f) * load * (1.0f + 1.4f * scrub);
            const float film = std::min(depth / water_drops::road_film_depth, 1.0f);
            const float pool = std::clamp((depth - 0.001f) / 0.006f, 0.0f, 1.0f);

            // A rotating tread carries material up its trailing arc before shedding
            // it tangentially. A locked tyre pushes a lower sheet from the patch.
            const float pickup = spin / (spin + 0.25f * travel + 0.65f);
            const float arc = pickup * (0.94f + 0.24f * surface.wet + 0.12f * film);
            const float wear = wheel.wear_at(wheel.tread_phase - sign * arc);
            const float arc_cos = cosf(arc), arc_sin = sinf(arc);
            const float height = radius * (1.0f - arc_cos) + 0.018f;
            const Vector3 origin = point + normal * height - forward * (sign * radius * arc_sin);
            const float trail = std::lerp(longitudinal * 0.82f, tread * arc_cos, pickup);
            const float lift = std::min(7.5f, 0.65f * spin * arc_sin + 0.20f * slip + 0.5f * pool);
            const Vector3 launch = -forward * trail - across * (0.84f * lateral) + normal * lift;
            // With a simulated wheel, only dirt transfer needs the chassis velocity.
            const auto chassis = (!body || collects_dirt)
                ? sim->actor_point_velocity(sim->get_body(), body ? wheel.hub_position : wheel.contact_point)
                : physx::PxVec3(0.0f);
            const auto hub = body ? wheel.hub_linear_velocity : chassis;
            const Vector3 world_velocity = launch + Vector3(hub.x, hub.y, hub.z);
            const Vector4 ground(normal.x, normal.y, normal.z, -normal.Dot(point));
            const float spray_radius = std::min(width * 0.44f, height * 0.9f);
            const float solids = area * surface.loose * (1.0f - 0.35f * wear);
            const float water = area * (film + 2.0f * pool);

            if (solids > 0.0f)
            {
                auto* debris = s.Emitter(vehicle, i, false);
                debris->GetEntity()->SetPosition(origin);
                debris->SetEmissionDirection(world_velocity);
                debris->SetStartSpeed(world_velocity.Length());
                debris->SetGroundPlane(ground);
                debris->SetEmissionRadius(spray_radius);
                debris->SetEmissionRate(std::min(480.0f, solids * (26.0f + 34.0f * scrub + 60.0f * surface.wet)));
                debris->SetStartColor(Color(surface.color.r, surface.color.g, surface.color.b, 1.0f));
                debris->SetEndColor(Color(surface.color.r, surface.color.g, surface.color.b, 0.0f));
                debris->SetStartSize(surface.size * (0.62f + surface.wet * 0.38f));
                debris->SetEndSize(surface.size * 0.52f);
                debris->SetVelocityStretch(0.0f);

                // Between the clods and the airborne fines a tyre throws a fan of
                // crumbs. Slurry leaves as heavy, opaque sheets of the same shape.
                {
                    auto* roost = s.SheetEmitter(vehicle, i + 32, false);
                    const Vector3 thrown = world_velocity - normal * (0.45f * lift) + normal * (0.3f + 0.9f * scrub + 0.9f * surface.wet) + outboard * (0.35f + 0.9f * scrub + 2.2f * surface.wet * std::min(1.0f, motion / 18.0f));
                    const float body = (0.42f + 0.24f * scrub + 0.55f * surface.wet) * (1.0f - 0.55f * surface.grass);
                    roost->GetEntity()->SetPosition(origin);
                    roost->SetEmissionRadius(spray_radius);
                    roost->SetEmissionDirection(thrown.Normalized());
                    roost->SetStartSpeed(thrown.Length());
                    roost->SetGroundPlane(ground);
                    roost->SetStartSize(0.13f + 0.05f * surface.wet);
                    roost->SetEndSize(0.46f + 0.30f * scrub + 0.42f * surface.wet);
                    roost->SetStartColor(Color(surface.color.r, surface.color.g, surface.color.b, std::min(1.0f, body)));
                    roost->SetEndColor(Color(surface.color.r, surface.color.g, surface.color.b, 0.0f));
                    roost->SetEmissionRate(std::min(640.0f, solids * (30.0f + 44.0f * scrub + 95.0f * surface.wet)));
                }

                // Vegetation is torn out under shear, with some pickup just
                // from rolling. Wet grass still throws cuttings after the dust
                // has settled. Each wheel follows its own blended ground cover.
                const float clippings = solids * surface.grass * (420.0f + 620.0f * scrub);
                if (clippings > 0.3f)
                {
                    auto* bits = s.GrassEmitter(vehicle, i);
                    const Vector3 kick = world_velocity + normal * (0.65f + 1.8f * scrub) + outboard * (0.55f + 1.2f * scrub);
                    const Vector3 leaf = Vector3(0.17f, 0.33f, 0.05f).Lerp(surface.dirt, 0.22f) * (1.0f - surface.wet * 0.32f);
                    bits->GetEntity()->SetPosition(origin);
                    bits->SetEmissionRadius(spray_radius);
                    bits->SetEmissionDirection(kick.Normalized());
                    bits->SetStartSpeed(kick.Length());
                    bits->SetGroundPlane(ground);
                    bits->SetStartColor(Color(leaf.x, leaf.y, leaf.z, 1.0f));
                    bits->SetEndColor(Color(leaf.x, leaf.y, leaf.z, 0.0f));
                    bits->SetEmissionRate(std::min(1200.0f, clippings));
                }

                // Fine airborne dust stays in the wake. Only traced impacts adhere.
                const float dust_rate = solids * (1.0f - surface.wet) * (1.0f - surface.grass * 0.86f) * (64.0f + 44.0f * scrub);
                if (dust_rate > 0.0f)
                {
                    auto* dust = s.Emitter(vehicle, i + 4, true);
                    dust->GetEntity()->SetPosition(origin);
                    dust->SetEmissionDirection(launch * 0.65f + normal * 0.70f);
                    dust->SetStartSpeed(std::clamp(launch.Length() * 0.42f, 1.4f, 6.0f));
                    dust->SetEmissionRate(std::min(310.0f, dust_rate));
                    dust->SetStartSize(0.34f);
                    dust->SetEndSize(2.7f + 1.5f * std::min(1.0f, motion / 26.0f));
                    dust->SetVortexCenter(point + normal * radius);
                    dust->SetVortexAxis(axle);
                    dust->SetVortexRadius(radius);
                    dust->SetVortexStrength(std::clamp(tread * 0.31f, -12.0f, 12.0f));
                    dust->SetWakeStrength(std::min(4.0f, travel * 0.18f));
                    dust->SetRollupStrength(0.65f + 1.1f * scrub);
                    dust->SetGroundPlane(ground);
                    dust->SetStartColor(Color(surface.dust.x, surface.dust.y, surface.dust.z, 0.60f - 0.16f * scrub));
                    dust->SetEndColor(Color(surface.dust.x * 1.05f, surface.dust.y * 1.05f, surface.dust.z * 1.05f, 0.0f));
                }
            }

            if (water > 0.0f)
            {
                // The shoulder displaces a lateral fan of large drops. Only the
                // finest fraction hangs in the wake, especially on a thin film.
                const float jet = std::min(7.5f, motion * (0.14f + 0.20f * pool));
                // Lateral displacement at the shoulder sends water clear of
                // the arch. The airborne sheet loses forward speed in the air.
                const Vector3 splash = world_velocity + outboard * jet - forward * (0.12f * longitudinal);
                auto* drops = s.WaterEmitter(vehicle, i + 16, false);
                drops->GetEntity()->SetPosition(origin + outboard * (width * 0.32f));
                // Beads break off the sheet, so they fly with it and not above it.
                const Vector3 bead = splash - normal * (0.45f * lift) + normal * (0.3f + 0.9f * pool);
                drops->SetEmissionDirection(bead);
                drops->SetStartSpeed(bead.Length());
                drops->SetEmissionConeAngle(0.44f + 0.18f * pool);
                drops->SetGroundPlane(ground);
                drops->SetEmissionRadius(spray_radius);
                drops->SetEmissionRate(std::min(4400.0f, water * 420.0f));
                drops->SetStartSize(0.006f + 0.004f * pool);
                drops->SetStartColor(solids > 0.0f ? surface.color : Color(0.86f, 0.90f, 0.93f, 0.85f));

                // The displaced water itself. It leaves the shoulder whole and
                // tears apart in flight. Muddy water keeps the colour of the soil.
                const float sheet_rate = water * (18.0f + 16.0f * pool) * std::clamp((motion - 1.5f) / 5.0f, 0.0f, 1.0f);
                if (sheet_rate > 0.5f)
                {
                    auto* sheet = s.SheetEmitter(vehicle, i + 28, true);
                    const Vector3 thrown = splash - normal * (0.60f * lift) + normal * (0.3f + 1.3f * pool);
                    const Vector3 clear(0.93f, 0.96f, 0.98f);
                    const Vector3 tint = solids > 0.0f ? clear.Lerp(surface.dirt, 0.86f) : clear;
                    sheet->GetEntity()->SetPosition(origin + outboard * (width * 0.30f));
                    sheet->SetEmissionRadius(spray_radius);
                    sheet->SetEmissionDirection(thrown.Normalized());
                    sheet->SetStartSpeed(thrown.Length());
                    sheet->SetGroundPlane(ground);
                    sheet->SetStartSize(0.12f + 0.05f * pool);
                    sheet->SetEndSize(0.46f + 0.44f * pool);
                    sheet->SetStartColor(Color(tint.x, tint.y, tint.z, 0.46f + 0.26f * pool));
                    sheet->SetEndColor(Color(tint.x, tint.y, tint.z, 0.0f));
                    sheet->SetEmissionRate(std::min(620.0f, sheet_rate * 1.4f));
                }

                const float atomised = std::clamp((motion - 2.0f) / water_drops::spray_speed_full, 0.0f, 1.0f);
                if (atomised > 0.0f)
                {
                    auto* mist = s.WaterEmitter(vehicle, i + 20, true);
                    const Vector3 wake = launch * 0.25f + normal * (0.95f + atomised) + outboard * (0.75f + 0.65f * jet);
                    mist->GetEntity()->SetPosition(origin + outboard * (width * 0.4f));
                    mist->SetEmissionDirection(wake);
                    mist->SetStartSpeed(std::min(9.0f, wake.Length()));
                    mist->SetEndSize(1.05f + atomised * (0.85f + 0.50f * pool));
                    if (solids > 0.0f)
                    {
                        const Vector3 muddy = Vector3(0.94f, 0.96f, 0.98f).Lerp(surface.dirt, 0.90f);
                        mist->SetStartColor(Color(muddy.x, muddy.y, muddy.z, 0.24f));
                        mist->SetEndColor(Color(muddy.x, muddy.y, muddy.z, 0.0f));
                    }
                    else
                    {
                        mist->SetStartColor(Color(0.94f, 0.96f, 0.98f, 0.20f - 0.07f * pool));
                        mist->SetEndColor(Color(0.94f, 0.96f, 0.98f, 0.0f));
                    }
                    mist->SetGroundPlane(Vector4::Zero);
                    mist->SetEmissionRate(std::min(400.0f, water * 44.0f * atomised));
                }
            }

            if (!collects_dirt || !s.Prepare(car_physics)) continue;
            // Water over loose ground carries sediment. Only clear water scours
            // a surface. Remove the chassis velocity at this wheel, including yaw.
            CarDirt::Deposit deposit;
            deposit.rinse = surface.loose <= 0.0f;
            deposit.grass = surface.grass > 0.5f;
            deposit.color = surface.dirt;
            deposit.moisture = deposit.rinse ? 1.0f : surface.wet;
            deposit.coarseness = surface.coarse;
            const float tracers = deposit.rinse ? water * 14.0f : solids * (20.0f + 11.0f * surface.wet);
            const Vector3 relative_velocity = world_velocity - Vector3(chassis.x, chassis.y, chassis.z);
            // Match the interpolation used by the suspension visuals and tyre cage.
            // The ground sample above stays at the actual solver contact.
            const Quaternion rotation = car_physics.TransformVehicleRotationToRender(Quaternion::Identity);
            s.Spray(i, car_physics.TransformVehiclePointToRender(point), car_physics.TransformVehiclePointToRender(origin),
                rotation * normal, rotation * outboard, rotation * relative_velocity, rotation * (forward * tread),
                radius, width, std::min(tracers, 240.0f) * dt, deposit);
        }
    }
}
