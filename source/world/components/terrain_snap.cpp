/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================================
#include "pch.h"
#include <filesystem>
#include <cctype>
#include "../../profiling/profiler.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <functional>
#include <unordered_set>
#include "terrain.h"
#include "terrain_common.h"
#include "../../rhi/buffer.h"
#include "../../rhi/command_list.h"
#include "../terrain/terrain_habitat.h"
#include "render.h"
#include "physics.h"
#include "water.h"
#include "spline.h"
#include "../../geometry/generated_cache.h"
#include "light.h"
#include "camera.h"
#include "../entity.h"
#include "../world.h"
#include "../terrain/terrain_system.h"
#include "../terrain/terrain_placement.h"
#include "../../rhi/texture.h"
#include "../../resource/resource_cache.h"
#include "../../geometry/mesh.h"
#include "../../rendering/materials/material.h"
#include "../../rendering/materials/color.h"
#include "../../rendering/renderer.h"
#include "../../geometry/geometry_processing.h"
#include "../../core/thread_pool.h"
#include "../../core/progress_tracker.h"
#include "../../core/engine.h"
#include "../../core/timer.h"
#include "../../file_system/file_system.h"
#include "../../physics/physics_world.h"
#include "../../math/ray.h"
#include "../../math/bounding_box.h"
#include "../world_helpers.h"
SP_WARNINGS_OFF
#include "../../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace { vector<uint64_t> edit_targets; }
    void Terrain::SetEditTargets(const vector<uint64_t>& entities) { edit_targets = entities; }
    bool Terrain::IsEditTarget(uint64_t entity) { return find(edit_targets.begin(), edit_targets.end(), entity) != edit_targets.end(); }

    namespace
    {
        struct ConformRequest
        {
            uint64_t entity_id = 0;
            double deadline_ms = 0.0;
        };
        mutex conform_requests_mutex;
        vector<ConformRequest> conform_requests;

        // a freshly created mesh can take a few frames to report bounds, so a request is retried this long
        constexpr double conform_retry_ms = 2000.0;
    }

    void Terrain::RequestConform(const vector<uint64_t>& entities)
    {
        lock_guard<mutex> lock(conform_requests_mutex);
        const double deadline = Timer::GetTimeMs() + conform_retry_ms;
        for (uint64_t id : entities)
        {
            auto existing = find_if(conform_requests.begin(), conform_requests.end(), [id](const ConformRequest& request) { return request.entity_id == id; });
            if (existing != conform_requests.end())
            {
                existing->deadline_ms = deadline;
            }
            else
            {
                conform_requests.push_back({ id, deadline });
            }
        }
    }

    using namespace terrain_common;

    namespace
    {
        bool is_entity_or_descendant(Entity* candidate, Entity* root)
        {
            if (!candidate || !root)
            {
                return false;
            }

            return candidate == root || candidate->IsDescendantOf(root);
        }

        bool is_terrain_tile_or_water(Entity* entity)
        {
            if (!entity)
            {
                return false;
            }

            if (entity->GetComponent<Water>())
            {
                return true;
            }

            for (Entity* current = entity; current; current = current->GetParent())
            {
                if (current->GetComponent<Terrain>())
                {
                    return true;
                }
            }

            return false;
        }

        // control points and spawned props are created and placed by the spline itself, moving
        // them from the outside would only be undone on the next regeneration
        bool is_spline_owned(Entity* entity)
        {
            const string& name = entity->GetObjectName();
            return name.find("spline_point_") == 0 || name.find("spline_instance_") == 0;
        }

        bool has_spline_component(Entity* entity)
        {
            return entity && entity->GetComponent<Spline>();
        }

        bool has_spline_ancestor(Entity* entity)
        {
            for (Entity* current = entity; current; current = current->GetParent())
            {
                if (has_spline_component(current))
                {
                    return true;
                }
            }

            return false;
        }

        bool entity_has_spline(Entity* entity)
        {
            if (!entity)
            {
                return false;
            }

            if (has_spline_component(entity))
            {
                return true;
            }

            vector<Entity*> descendants;
            entity->GetDescendants(&descendants);
            for (Entity* descendant : descendants)
            {
                if (has_spline_component(descendant))
                {
                    return true;
                }
            }

            return false;
        }

        bool selection_has_spline(const vector<Entity*>& entities)
        {
            for (Entity* entity : entities)
            {
                if (entity_has_spline(entity))
                {
                    return true;
                }
            }

            return false;
        }

        bool entity_has_snappable_mesh(Entity* entity)
        {
            if (!entity)
            {
                return false;
            }

            if (entity->GetComponent<Terrain>() || entity->GetComponent<Water>())
            {
                return false;
            }

            // roads and other splines snap via control points, not as a rigid mesh, and whatever
            // the spline spawned is placed by the spline itself, but a hand placed wall parented
            // to a road is ordinary geometry and has to land like everything else
            if (has_spline_component(entity))
            {
                return false;
            }

            for (Entity* current = entity; current; current = current->GetParent())
            {
                if (is_spline_owned(current))
                {
                    return false;
                }
            }

            Render* render = entity->GetComponent<Render>();
            return render && render->GetMesh();
        }

        void collect_spline_entities(Entity* root, vector<Entity*>& out)
        {
            if (!root)
            {
                return;
            }

            if (root->GetComponent<Spline>())
            {
                out.push_back(root);
            }

            vector<Entity*> descendants;
            root->GetDescendants(&descendants);
            for (Entity* descendant : descendants)
            {
                if (descendant && descendant->GetComponent<Spline>())
                {
                    out.push_back(descendant);
                }
            }
        }

        void collect_snappable_entities(Entity* root, vector<Entity*>& out)
        {
            if (!root)
            {
                return;
            }

            if (entity_has_snappable_mesh(root))
            {
                out.push_back(root);
            }

            vector<Entity*> descendants;
            root->GetDescendants(&descendants);
            for (Entity* descendant : descendants)
            {
                if (entity_has_snappable_mesh(descendant))
                {
                    out.push_back(descendant);
                }
            }
        }

        // topmost entities whose whole subtree missed the snap, moving one of these cannot
        // disturb anything that has already been placed
        void collect_unsnapped_roots(
            Entity* root,
            const unordered_set<Entity*>& snapped,
            const unordered_set<Entity*>& has_snapped_below,
            vector<Entity*>& out
        )
        {
            if (!root || is_terrain_tile_or_water(root))
            {
                return;
            }

            // a spline rides its own path, but a camera or marker parented to it is just cargo
            // and still has to come down with everything else
            if (root->GetComponent<Spline>())
            {
                const uint32_t spline_child_count = root->GetChildrenCount();
                for (uint32_t i = 0; i < spline_child_count; i++)
                {
                    Entity* child = root->GetChildByIndex(i);
                    if (!child || is_spline_owned(child))
                    {
                        continue;
                    }

                    collect_unsnapped_roots(child, snapped, has_snapped_below, out);
                }

                return;
            }

            // everything under something that snapped already came along for the ride
            if (snapped.count(root) > 0)
            {
                return;
            }

            if (has_snapped_below.count(root) == 0)
            {
                out.push_back(root);
                return;
            }

            const uint32_t child_count = root->GetChildrenCount();
            for (uint32_t i = 0; i < child_count; i++)
            {
                collect_unsnapped_roots(root->GetChildByIndex(i), snapped, has_snapped_below, out);
            }
        }

        void apply_surface_alignment(Entity* entity, const Vector3& normal)
        {
            Vector3 forward = entity->GetForward();
            forward.y = 0.0f;
            if (forward.LengthSquared() < epsilon)
            {
                forward = Vector3::Forward;
            }
            else
            {
                forward.Normalize();
            }

            const Quaternion yaw = Quaternion::FromLookRotation(forward, Vector3::Up);
            const Quaternion align = Quaternion::FromRotation(Vector3::Up, normal.Normalized());
            entity->SetRotation(align * yaw);
        }

        // world aabb recomputed here, the cached one lags a tick behind transform changes
        bool get_world_aabb(Entity* entity, BoundingBox& aabb_out)
        {
            Render* render = entity ? entity->GetComponent<Render>() : nullptr;
            if (!render || !render->GetMesh())
            {
                return false;
            }

            aabb_out = render->HasInstancing()
                ? render->GetBoundingBox()
                : render->GetBoundingBoxMesh() * entity->GetMatrix();

            return true;
        }

        // a probe grid coarser than the heightfield steps straight over ridges, and the mesh that
        // lands between two probes ends up under the ground, so follow the grid rather than a
        // fixed spacing, the cap only bites on the kilometre wide ground slabs
        uint32_t footprint_samples(float span, float grid_step)
        {
            const float step     = max(grid_step, 0.5f);
            const uint32_t count = static_cast<uint32_t>(max(span, 0.0f) / step) + 2;
            return min(count, 128u);
        }

        // lowest point of the entity in world space, its origin when it carries no mesh
        float entity_bottom(Entity* entity)
        {
            BoundingBox aabb;
            if (entity && get_world_aabb(entity, aabb))
            {
                return aabb.GetMin().y;
            }

            return entity ? entity->GetPosition().y : 0.0f;
        }

        struct MeshFootprint
        {
            Entity* entity    = nullptr;
            BoundingBox aabb;
            float area        = 0.0f;
            float span        = 0.0f;
            float height      = 0.0f;
            float bottom      = 0.0f;
        };

        struct SnapPlatformDesc
        {
            uint64_t entity_id  = 0;
            float min_x         = 0.0f;
            float min_z         = 0.0f;
            float max_x         = 0.0f;
            float max_z         = 0.0f;
            float center_x      = 0.0f;
            float center_z      = 0.0f;
            float half_x        = 0.0f;
            float half_z        = 0.0f;
            float yaw           = 0.0f;
            float height        = 0.0f;
            float thickness     = 0.0f;
            float margin        = 0.0f;
            uint32_t mesh_count = 0;
            vector<Entity*> floors;
        };

        bool pads_match(const TerrainPlatform& a, const TerrainPlatform& b)
        {
            const float pos_eps = 0.05f;
            const float ang_eps = 0.01f;
            return a.entity_id == b.entity_id &&
                fabsf(a.center_x - b.center_x) < pos_eps &&
                fabsf(a.center_z - b.center_z) < pos_eps &&
                fabsf(a.half_x - b.half_x) < pos_eps &&
                fabsf(a.half_z - b.half_z) < pos_eps &&
                fabsf(a.height - b.height) < pos_eps &&
                fabsf(a.yaw - b.yaw) < ang_eps;
        }

        bool pads_same_place(const TerrainPlatform& a, const TerrainPlatform& b)
        {
            const float pos_eps = 0.5f;
            const float ang_eps = 0.05f;
            return a.entity_id != 0 &&
                a.entity_id == b.entity_id &&
                fabsf(a.center_x - b.center_x) < pos_eps &&
                fabsf(a.center_z - b.center_z) < pos_eps &&
                fabsf(a.half_x - b.half_x) < pos_eps &&
                fabsf(a.half_z - b.half_z) < pos_eps &&
                fabsf(a.yaw - b.yaw) < ang_eps;
        }

        string pad_refine_name(uint64_t entity_id)
        {
            return "terrain_refine_" + to_string(entity_id);
        }

        bool is_pad_refine_name(const string& name)
        {
            return name.rfind("terrain_refine", 0) == 0 || name.rfind("terrain_detail", 0) == 0;
        }

        // entity delete is deferred, drop the raw mesh pointer before the shared mesh is freed
        void detach_render_mesh(Entity* entity)
        {
            if (!entity)
            {
                return;
            }

            if (Render* render = entity->GetComponent<Render>())
            {
                render->ClearMesh();
            }
        }

        bool fit_floor_obb(const vector<MeshFootprint*>& used, SnapPlatformDesc& out)
        {
            if (used.empty() || !used[0] || !used[0]->entity)
            {
                return false;
            }

            Entity* seed = used[0]->entity;
            Vector3 axis_x = seed->GetRight();
            axis_x.y = 0.0f;
            if (axis_x.LengthSquared() < 1e-8f)
            {
                axis_x = Vector3::Right;
            }
            axis_x.Normalize();
            const float yaw = atan2f(axis_x.z, axis_x.x);
            axis_x = Vector3(cosf(yaw), 0.0f, sinf(yaw));
            const Vector3 axis_z(-sinf(yaw), 0.0f, cosf(yaw));

            float min_u = numeric_limits<float>::max();
            float max_u = -numeric_limits<float>::max();
            float min_v = numeric_limits<float>::max();
            float max_v = -numeric_limits<float>::max();
            uint32_t corner_count = 0;

            for (MeshFootprint* mesh : used)
            {
                if (!mesh || !mesh->entity)
                {
                    continue;
                }

                Render* render = mesh->entity->GetComponent<Render>();
                if (!render || !render->GetMesh())
                {
                    continue;
                }

                array<Vector3, 8> local_corners;
                render->GetBoundingBoxMesh().GetCorners(&local_corners);
                const Matrix world = mesh->entity->GetMatrix();
                for (const Vector3& local : local_corners)
                {
                    const Vector3 world_p = world * local;
                    const float u = world_p.x * axis_x.x + world_p.z * axis_x.z;
                    const float v = world_p.x * axis_z.x + world_p.z * axis_z.z;
                    min_u = min(min_u, u);
                    max_u = max(max_u, u);
                    min_v = min(min_v, v);
                    max_v = max(max_v, v);
                    corner_count++;
                }
            }

            if (corner_count == 0 || max_u <= min_u || max_v <= min_v)
            {
                return false;
            }

            const float span = max(max_u - min_u, max_v - min_v);
            const float overhang = min(max(span * 0.02f, 1.0f), 4.0f);
            min_u -= overhang;
            max_u += overhang;
            min_v -= overhang;
            max_v += overhang;

            const float mid_u = (min_u + max_u) * 0.5f;
            const float mid_v = (min_v + max_v) * 0.5f;
            out.yaw      = yaw;
            out.half_x   = (max_u - min_u) * 0.5f;
            out.half_z   = (max_v - min_v) * 0.5f;
            out.center_x = axis_x.x * mid_u + axis_z.x * mid_v;
            out.center_z = axis_x.z * mid_u + axis_z.z * mid_v;
            out.margin   = min(max(span * 0.06f, 2.0f), 6.0f);
            obb_write_aabb(
                out.center_x,
                out.center_z,
                out.half_x,
                out.half_z,
                out.yaw,
                out.min_x,
                out.min_z,
                out.max_x,
                out.max_z
            );

            return out.half_x > 0.05f && out.half_z > 0.05f;
        }

        bool name_looks_like_floor(const string& name)
        {
            string lower;
            lower.reserve(name.size());
            for (char c : name)
            {
                lower.push_back(static_cast<char>(tolower(static_cast<unsigned char>(c))));
            }

            static const char* keys[] =
            {
                "floor", "apron", "tarmac", "pad", "slab", "asphalt",
                "plaza", "foundation", "courtyard"
            };

            for (const char* key : keys)
            {
                if (lower.find(key) != string::npos)
                {
                    return true;
                }
            }

            return false;
        }

        bool name_looks_like_prop(const string& name)
        {
            string lower;
            lower.reserve(name.size());
            for (char c : name)
            {
                lower.push_back(static_cast<char>(tolower(static_cast<unsigned char>(c))));
            }

            static const char* keys[] =
            {
                "barrier", "fence", "wall", "pillar", "pole", "curb", "lamp"
            };

            for (const char* key : keys)
            {
                if (lower.find(key) != string::npos)
                {
                    return true;
                }
            }

            return false;
        }

        bool is_floor_like(const MeshFootprint& mesh)
        {
            if (has_spline_ancestor(mesh.entity))
            {
                return false;
            }

            if (mesh.entity && name_looks_like_prop(mesh.entity->GetObjectName()))
            {
                return false;
            }

            const bool named     = mesh.entity && name_looks_like_floor(mesh.entity->GetObjectName());
            const float min_span = named ? 8.0f : 20.0f;
            if (mesh.span < min_span)
            {
                return false;
            }

            // km-scale ground planes and roads are not a pad under a building
            if (mesh.span > 1200.0f || (mesh.height < 1.25f && mesh.span > 250.0f))
            {
                return false;
            }

            const float extent_x   = mesh.aabb.GetMax().x - mesh.aabb.GetMin().x;
            const float extent_z   = mesh.aabb.GetMax().z - mesh.aabb.GetMin().z;
            const float short_side = min(extent_x, extent_z);
            const float long_side  = max(extent_x, extent_z);
            const bool compact     = short_side > 0.1f && (long_side / short_side) <= 4.0f;

            // a winding road aabb is a long strip, flattening it plazas the hillside
            if (!named && !compact)
            {
                return false;
            }

            // hangars and houses are thick, aprons and roads are thin slabs
            // a compact city or station can be tall, the pad is still the aabb bottom
            if (!compact && mesh.height > 8.0f && mesh.height > mesh.span * 0.2f)
            {
                return false;
            }

            return true;
        }

        float live_pad_span_cap(float half_x, float half_z)
        {
            const float span       = max(half_x, half_z) * 2.0f;
            const float short_side = min(half_x, half_z) * 2.0f;
            if (short_side < 0.1f)
            {
                return 400.0f;
            }

            const float aspect = span / short_side;
            return aspect <= 3.0f ? 1200.0f : 400.0f;
        }

        bool occupant_skippable(Entity* entity)
        {
            if (!entity || !entity->GetActive())
            {
                return true;
            }

            if (entity->HasTag("terrain_prop") ||
                entity->GetObjectName() == "live_pad" ||
                entity->GetObjectName() == "pad_overlay" ||
                is_pad_refine_name(entity->GetObjectName()))
            {
                return true;
            }

            if (is_terrain_tile_or_water(entity))
            {
                return true;
            }

            if (entity->GetComponent<Camera>() || entity->GetComponent<Light>())
            {
                return true;
            }

            return false;
        }

        bool mesh_sits_on_pad(Entity* entity, const TerrainPlatform& pad)
        {
            BoundingBox aabb;
            if (!get_world_aabb(entity, aabb))
            {
                return false;
            }

            const Vector3 mn = aabb.GetMin();
            const Vector3 mx = aabb.GetMax();
            if (mn.y > pad.height + 12.0f || mx.y < pad.height - 4.0f)
            {
                return false;
            }

            const float xs[3] = { mn.x, (mn.x + mx.x) * 0.5f, mx.x };
            const float zs[3] = { mn.z, (mn.z + mx.z) * 0.5f, mx.z };
            for (float x : xs)
            {
                for (float z : zs)
                {
                    if (obb_outside_distance(x, z, pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw) <= 0.0f)
                    {
                        return true;
                    }
                }
            }

            return false;
        }

        Entity* platform_find_occupant(const TerrainPlatform& pad)
        {
            for (Entity* entity : World::GetEntitiesWithRender())
            {
                if (occupant_skippable(entity))
                {
                    continue;
                }

                if (mesh_sits_on_pad(entity, pad))
                {
                    return entity;
                }
            }

            return nullptr;
        }

        Entity* platform_occupant(TerrainPlatform& pad)
        {
            if (pad.entity_id != 0)
            {
                Entity* entity = World::GetEntityById(pad.entity_id);
                if (entity)
                {
                    return entity->GetActive() ? entity : nullptr;
                }
            }

            // no id or a stale one, a duplicated or reimported building keeps its pad by sitting on
            // it, the pad rebinds to whatever it finds so the walk does not repeat every tick
            Entity* occupant = platform_find_occupant(pad);
            if (occupant)
            {
                pad.entity_id = occupant->GetObjectId();
                pad.anchored  = false;
            }

            return occupant;
        }

        bool aabb_xz_near(const BoundingBox& a, const BoundingBox& b, float gap)
        {
            const bool overlap_x =
                a.GetMin().x - gap <= b.GetMax().x &&
                b.GetMin().x - gap <= a.GetMax().x;
            const bool overlap_z =
                a.GetMin().z - gap <= b.GetMax().z &&
                b.GetMin().z - gap <= a.GetMax().z;

            return overlap_x && overlap_z;
        }

        bool collect_mesh_footprints(const vector<Entity*>& entities, vector<MeshFootprint>& out)
        {
            unordered_set<Entity*> unique;
            for (Entity* entity : entities)
            {
                vector<Entity*> meshes;
                collect_snappable_entities(entity, meshes);
                for (Entity* part : meshes)
                {
                    if (!part || !unique.insert(part).second)
                    {
                        continue;
                    }

                    BoundingBox aabb;
                    if (!get_world_aabb(part, aabb))
                    {
                        continue;
                    }

                    const Vector3 box_min = aabb.GetMin();
                    const Vector3 box_max = aabb.GetMax();
                    const bool usable =
                        isfinite(box_min.x) && isfinite(box_min.z) &&
                        isfinite(box_max.x) && isfinite(box_max.z) &&
                        box_min.x <= box_max.x && box_min.z <= box_max.z;

                    if (!usable)
                    {
                        continue;
                    }

                    MeshFootprint mesh;
                    mesh.entity = part;
                    mesh.aabb   = aabb;
                    mesh.span   = max(box_max.x - box_min.x, box_max.z - box_min.z);
                    mesh.height = box_max.y - box_min.y;
                    mesh.area   = max(box_max.x - box_min.x, 0.0f) * max(box_max.z - box_min.z, 0.0f);
                    mesh.bottom = box_min.y;
                    out.push_back(mesh);
                }
            }

            return !out.empty();
        }

        // the building a part belongs to, it ends below a layer or location root
        Entity* assembly_root(Entity* entity)
        {
            const size_t descendant_cap = 4096;
            vector<Entity*> chain;
            for (Entity* current = entity; current; current = current->GetParent())
            {
                if (current != entity && (current->HasTag("world_layer") || current->HasTag("location_root") ||
                    is_terrain_tile_or_water(current) || has_spline_component(current)))
                {
                    break;
                }

                chain.push_back(current);
            }

            // an untagged world can nest everything under one group, stay below it
            for (size_t i = chain.size(); i-- > 1;)
            {
                vector<Entity*> descendants;
                chain[i]->GetDescendants(&descendants);
                if (descendants.size() <= descendant_cap)
                {
                    return chain[i];
                }
            }

            return entity;
        }

        // grow_over_assembly: the selection is usually one part of a building, the paving or a wall,
        // a pad cut for that part alone leaves the slab next to it floating, so the cluster grows over
        // every floor of the building that touches the selected one at about the same level
        bool find_snap_platform(
            const vector<Entity*>& entities,
            bool require_floor,
            SnapPlatformDesc& out,
            bool grow_over_assembly = false
        )
        {
            vector<MeshFootprint> meshes;
            if (!collect_mesh_footprints(entities, meshes))
            {
                return false;
            }

            vector<MeshFootprint*> floors;
            for (MeshFootprint& mesh : meshes)
            {
                if (is_floor_like(mesh))
                {
                    floors.push_back(&mesh);
                }
            }

            vector<MeshFootprint> assembly_meshes;
            vector<MeshFootprint*> used;
            if (!floors.empty())
            {
                float lowest = numeric_limits<float>::max();
                for (MeshFootprint* mesh : floors)
                {
                    lowest = min(lowest, mesh->bottom);
                }

                vector<MeshFootprint*> band;
                for (MeshFootprint* mesh : floors)
                {
                    if (mesh->bottom <= lowest + 2.0f)
                    {
                        band.push_back(mesh);
                    }
                }

                MeshFootprint* seed = nullptr;
                float best_area     = -1.0f;
                for (MeshFootprint* mesh : band)
                {
                    if (mesh->area > best_area)
                    {
                        best_area = mesh->area;
                        seed      = mesh;
                    }
                }

                if (!seed)
                {
                    return false;
                }

                vector<MeshFootprint*> pool = band;
                if (grow_over_assembly)
                {
                    vector<Entity*> roots;
                    unordered_set<Entity*> unique_roots;
                    for (Entity* entity : entities)
                    {
                        Entity* root = entity ? assembly_root(entity) : nullptr;
                        if (root && unique_roots.insert(root).second)
                        {
                            roots.push_back(root);
                        }
                    }

                    if (collect_mesh_footprints(roots, assembly_meshes))
                    {
                        Entity* seed_entity = seed->entity;
                        pool.clear();
                        seed = nullptr;
                        for (MeshFootprint& mesh : assembly_meshes)
                        {
                            if (mesh.entity == seed_entity)
                            {
                                seed = &mesh;
                                pool.push_back(&mesh);
                            }
                            else if (is_floor_like(mesh))
                            {
                                pool.push_back(&mesh);
                            }
                        }

                        if (!seed)
                        {
                            return false;
                        }
                    }
                }

                used.push_back(seed);
                const float gap = max(2.0f, min(seed->span * 0.08f, 40.0f));
                bool added      = true;
                while (added)
                {
                    added = false;
                    for (MeshFootprint* mesh : pool)
                    {
                        if (fabsf(mesh->bottom - seed->bottom) > 2.0f || find(used.begin(), used.end(), mesh) != used.end())
                        {
                            continue;
                        }

                        bool near = false;
                        for (MeshFootprint* member : used)
                        {
                            if (aabb_xz_near(member->aabb, mesh->aabb, gap))
                            {
                                near = true;
                                break;
                            }
                        }

                        if (near)
                        {
                            used.push_back(mesh);
                            added = true;
                        }
                    }
                }

                // the largest slab owns the pad, so every part of the building names the same one
                MeshFootprint* owner = seed;
                for (MeshFootprint* mesh : used)
                {
                    if (mesh->area > owner->area)
                    {
                        owner = mesh;
                    }
                }
                out.entity_id = owner->entity ? owner->entity->GetObjectId() : 0;

                // the ground meets the highest slab that stands on it so no edge shows a gap, but never
                // climbs past half of any slab, finish floors, walls and whatever rests on another
                // member (planters, beds, furniture) do not touch the ground and do not count
                const float slab_min = 0.2f;
                const float slab_max = 1.5f;
                auto rests_on_member = [&used](const MeshFootprint* mesh)
                {
                    for (const MeshFootprint* other : used)
                    {
                        if (other != mesh && aabb_xz_near(other->aabb, mesh->aabb, 0.0f) && mesh->bottom >= other->aabb.GetMax().y - 0.1f)
                        {
                            return true;
                        }
                    }

                    return false;
                };

                float height = -numeric_limits<float>::max();
                float cap    = numeric_limits<float>::max();
                float thin   = numeric_limits<float>::max();
                for (MeshFootprint* mesh : used)
                {
                    if (mesh->height < slab_min || mesh->height > slab_max || rests_on_member(mesh))
                    {
                        continue;
                    }

                    height = max(height, mesh->bottom);
                    cap    = min(cap, mesh->bottom + mesh->height * 0.5f);
                    thin   = min(thin, mesh->height);
                }

                if (height == -numeric_limits<float>::max())
                {
                    height = owner->bottom;
                    thin   = owner->height;
                }

                out.height    = min(height, cap);
                out.thickness = thin;
            }
            else
            {
                if (require_floor)
                {
                    return false;
                }

                for (MeshFootprint& mesh : meshes)
                {
                    used.push_back(&mesh);
                }

                out.entity_id = (!entities.empty() && entities[0]) ? entities[0]->GetObjectId() : 0;
                out.height    = numeric_limits<float>::max();
                for (MeshFootprint* mesh : used)
                {
                    out.height = min(out.height, mesh->bottom);
                }
            }

            if (used.empty())
            {
                return false;
            }

            if (!fit_floor_obb(used, out))
            {
                return false;
            }

            out.mesh_count = static_cast<uint32_t>(used.size());
            out.floors.clear();
            out.floors.reserve(used.size());
            for (MeshFootprint* mesh : used)
            {
                if (mesh && mesh->entity)
                {
                    out.floors.push_back(mesh->entity);
                }
            }

            return true;
        }

        void level_selection(const vector<Entity*>& entities)
        {
            unordered_set<Entity*> unique;
            auto level = [&](Entity* entity)
            {
                if (!entity || !unique.insert(entity).second)
                {
                    return;
                }

                if (entity->GetComponent<Spline>())
                {
                    return;
                }

                apply_surface_alignment(entity, Vector3::Up);
            };

            for (Entity* entity : entities)
            {
                if (!entity || is_terrain_tile_or_water(entity))
                {
                    continue;
                }

                level(entity);

                vector<Entity*> descendants;
                entity->GetDescendants(&descendants);
                for (Entity* descendant : descendants)
                {
                    if (!descendant || is_spline_owned(descendant) || is_terrain_tile_or_water(descendant))
                    {
                        continue;
                    }

                    level(descendant);
                }
            }
        }

        bool entity_in_selection_tree(Entity* entity, const vector<Entity*>& selection)
        {
            if (!entity)
            {
                return false;
            }

            for (Entity* root : selection)
            {
                if (is_entity_or_descendant(entity, root))
                {
                    return true;
                }
            }

            return false;
        }

        bool sibling_branch_has_spline(Entity* parent, Entity* child_branch)
        {
            if (!parent)
            {
                return false;
            }

            if (has_spline_component(parent))
            {
                return true;
            }

            const uint32_t child_count = parent->GetChildrenCount();
            for (uint32_t i = 0; i < child_count; i++)
            {
                Entity* child = parent->GetChildByIndex(i);
                if (!child || child == child_branch)
                {
                    continue;
                }

                if (entity_has_spline(child))
                {
                    return true;
                }
            }

            return false;
        }

        Entity* floor_movable_root(Entity* floor, const vector<Entity*>& selection)
        {
            if (!floor || has_spline_component(floor) || has_spline_ancestor(floor))
            {
                return nullptr;
            }

            Entity* current = floor;
            while (Entity* parent = current->GetParent())
            {
                if (!entity_in_selection_tree(parent, selection))
                {
                    break;
                }

                if (has_spline_component(parent) || sibling_branch_has_spline(parent, current))
                {
                    break;
                }

                current = parent;
            }

            if (has_spline_component(current))
            {
                return nullptr;
            }

            return current;
        }

        void translate_floor_cluster(
            const vector<Entity*>& floors,
            const vector<Entity*>& selection,
            float delta_y
        )
        {
            if (fabsf(delta_y) < 0.0001f)
            {
                return;
            }

            vector<Entity*> roots;
            unordered_set<Entity*> unique;
            for (Entity* floor : floors)
            {
                Entity* root = floor_movable_root(floor, selection);
                if (!root || !unique.insert(root).second)
                {
                    continue;
                }

                roots.push_back(root);
            }

            for (Entity* entity : roots)
            {
                bool nested = false;
                for (Entity* other : roots)
                {
                    if (other && other != entity && entity->IsDescendantOf(other))
                    {
                        nested = true;
                        break;
                    }
                }

                if (nested)
                {
                    continue;
                }

                const Vector3 position = entity->GetPosition();
                entity->SetPosition(Vector3(position.x, position.y + delta_y, position.z));
            }
        }

        bool sample_terrain_max(
            Terrain* terrain,
            float center_x,
            float center_z,
            float half_x,
            float half_z,
            float yaw,
            float& max_out
        )
        {
            if (!terrain)
            {
                return false;
            }

            const TerrainGridMapping mapping = terrain->GetGridMapping();
            const uint32_t samples_x = footprint_samples(half_x * 2.0f, mapping.scale_x);
            const uint32_t samples_z = footprint_samples(half_z * 2.0f, mapping.scale_z);
            const Vector3 axis_x(cosf(yaw), 0.0f, sinf(yaw));
            const Vector3 axis_z(-sinf(yaw), 0.0f, cosf(yaw));

            float highest  = -numeric_limits<float>::max();
            uint32_t count = 0;

            for (uint32_t iz = 0; iz < samples_z; iz++)
            {
                for (uint32_t ix = 0; ix < samples_x; ix++)
                {
                    const float u = (samples_x > 1) ? (static_cast<float>(ix) / static_cast<float>(samples_x - 1)) * 2.0f - 1.0f : 0.0f;
                    const float v = (samples_z > 1) ? (static_cast<float>(iz) / static_cast<float>(samples_z - 1)) * 2.0f - 1.0f : 0.0f;
                    const float x = center_x + axis_x.x * (u * half_x) + axis_z.x * (v * half_z);
                    const float z = center_z + axis_x.z * (u * half_x) + axis_z.z * (v * half_z);

                    float height = 0.0f;
                    if (terrain->SampleHeight(x, z, height))
                    {
                        highest = max(highest, height);
                        count++;
                    }
                }
            }

            if (count == 0)
            {
                return false;
            }

            max_out = highest;
            return true;
        }

        // drop a vertical ray from the top of the entity, the heightfield is always the floor
        bool find_snap_surface(
            Entity* entity,
            Terrain* terrain,
            const unordered_set<Entity*>& ignored,
            Vector3& position_out,
            Vector3& normal_out
        )
        {
            const Vector3 position = entity->GetPosition();

            float start_y = position.y + 1.0f;
            BoundingBox entity_aabb;
            const bool has_aabb = get_world_aabb(entity, entity_aabb);
            if (has_aabb)
            {
                start_y = max(start_y, entity_aabb.GetMax().y + 0.05f);
            }

            const Vector3 origin(position.x, start_y, position.z);
            const float max_distance = max(start_y - position.y, 1.0f) + 100000.0f;

            bool found = false;
            float best_y = -numeric_limits<float>::max();
            Vector3 best_normal = Vector3::Up;

            // keep the highest surface that is still at or below the entity
            auto consider = [&start_y, &found, &best_y, &best_normal](float hit_y, const Vector3& hit_normal)
            {
                if (hit_y > start_y || hit_y <= best_y)
                {
                    return;
                }

                found       = true;
                best_y      = hit_y;
                best_normal = hit_normal.LengthSquared() > epsilon
                    ? hit_normal.Normalized()
                    : Vector3::Up;
            };

            // static physics first, buildings and props with colliders
            {
                PhysicsRaycastHit physics_hit;
                if (PhysicsWorld::RaycastStatic(
                    origin,
                    Vector3::Down,
                    max_distance,
                    physics_hit,
                    entity
                ))
                {
                    // never rest on a member of the same snap batch, it may still be floating,
                    // and let the heightfield speak for the terrain, its collider can be a rebuild behind
                    const bool usable =
                        ignored.find(physics_hit.entity) == ignored.end() &&
                        !is_terrain_tile_or_water(physics_hit.entity);

                    if (usable)
                    {
                        consider(physics_hit.position.y, physics_hit.normal);
                    }
                }
            }

            // render meshes without physics, same idea as viewport picking
            {
                const Ray ray(origin, Vector3::Down);
                vector<uint32_t> indices;
                vector<RHI_Vertex_PosTexNorTan> vertices;

                for (Entity* candidate : World::GetEntities())
                {
                    if (!candidate || is_entity_or_descendant(candidate, entity))
                    {
                        continue;
                    }

                    // terrain uses the heightfield path below, skip huge tile meshes
                    if (is_terrain_tile_or_water(candidate))
                    {
                        continue;
                    }

                    if (ignored.find(candidate) != ignored.end())
                    {
                        continue;
                    }

                    Render* render = candidate->GetComponent<Render>();
                    if (!render)
                    {
                        continue;
                    }

                    BoundingBox candidate_aabb;
                    if (!get_world_aabb(candidate, candidate_aabb))
                    {
                        continue;
                    }

                    // cheap reject, the box must sit under the ray and reach above the current best
                    if (ray.HitDistance(candidate_aabb) == numeric_limits<float>::infinity() ||
                        candidate_aabb.GetMax().y <= best_y)
                    {
                        continue;
                    }

                    indices.clear();
                    vertices.clear();
                    render->GetGeometry(&indices, &vertices);
                    if (indices.size() < 3 || vertices.empty())
                    {
                        continue;
                    }

                    const Matrix& transform = candidate->GetMatrix();
                    for (size_t i = 0; i + 2 < indices.size(); i += 3)
                    {
                        Vector3 p1(vertices[indices[i]].pos);
                        Vector3 p2(vertices[indices[i + 1]].pos);
                        Vector3 p3(vertices[indices[i + 2]].pos);
                        p1 = p1 * transform;
                        p2 = p2 * transform;
                        p3 = p3 * transform;

                        Vector3 triangle_normal;
                        const float distance = ray.HitDistance(
                            p1, p2, p3, &triangle_normal
                        );
                        if (distance == numeric_limits<float>::infinity())
                        {
                            continue;
                        }

                        consider(start_y - distance, triangle_normal);
                    }
                }
            }

            // the heightfield is the floor, it also lifts entities that ended up buried, probed
            // across the whole footprint so a wide flat mesh never gets half swallowed by a rise
            if (terrain)
            {
                float span_min_x = position.x;
                float span_max_x = position.x;
                float span_min_z = position.z;
                float span_max_z = position.z;
                if (has_aabb)
                {
                    span_min_x = entity_aabb.GetMin().x;
                    span_max_x = entity_aabb.GetMax().x;
                    span_min_z = entity_aabb.GetMin().z;
                    span_max_z = entity_aabb.GetMax().z;
                }

                const TerrainGridMapping mapping = terrain->GetGridMapping();
                const uint32_t samples_x         = footprint_samples(span_max_x - span_min_x, mapping.scale_x);
                const uint32_t samples_z         = footprint_samples(span_max_z - span_min_z, mapping.scale_z);

                float terrain_height = -numeric_limits<float>::max();
                bool has_terrain     = false;

                for (uint32_t iz = 0; iz < samples_z; iz++)
                {
                    for (uint32_t ix = 0; ix < samples_x; ix++)
                    {
                        const float u = (samples_x > 1) ? static_cast<float>(ix) / static_cast<float>(samples_x - 1) : 0.5f;
                        const float v = (samples_z > 1) ? static_cast<float>(iz) / static_cast<float>(samples_z - 1) : 0.5f;
                        const float x = span_min_x + (span_max_x - span_min_x) * u;
                        const float z = span_min_z + (span_max_z - span_min_z) * v;

                        float sampled = 0.0f;
                        if (terrain->SampleHeight(x, z, sampled) && sampled > terrain_height)
                        {
                            terrain_height = sampled;
                            has_terrain    = true;
                        }
                    }
                }

                if (has_terrain && (!found || terrain_height > best_y))
                {
                    found  = true;
                    best_y = terrain_height;

                    // the normal still comes from under the pivot, the highest corner is a poor guide
                    Vector3 terrain_normal = Vector3::Up;
                    if (terrain->SampleNormal(position.x, position.z, terrain_normal))
                    {
                        best_normal = terrain_normal;
                    }
                }
            }

            if (!found)
            {
                return false;
            }

            position_out = Vector3(position.x, best_y, position.z);
            normal_out   = best_normal;
            return true;
        }

        bool snap_mesh_entity(
            Entity* entity,
            Terrain* terrain,
            const unordered_set<Entity*>& ignored,
            float offset
        )
        {
            if (!entity || !entity_has_snappable_mesh(entity))
            {
                return false;
            }

            Vector3 snap_position;
            Vector3 snap_normal = Vector3::Up;
            if (!find_snap_surface(entity, terrain, ignored, snap_position, snap_normal))
            {
                return false;
            }

            // a wide slab has to stay level, tilting a three kilometre plane by a single degree
            // swings its far corner twenty six metres, so only small props follow the slope
            float span = 0.0f;
            BoundingBox pre_alignment_aabb;
            if (get_world_aabb(entity, pre_alignment_aabb))
            {
                const float span_x = pre_alignment_aabb.GetMax().x - pre_alignment_aabb.GetMin().x;
                const float span_z = pre_alignment_aabb.GetMax().z - pre_alignment_aabb.GetMin().z;
                span               = max(span_x, span_z);
                if (span > 50.0f)
                {
                    snap_normal = Vector3::Up;
                }
            }

            // rotate first, tilting moves the lowest point of the mesh
            apply_surface_alignment(entity, snap_normal);

            // rest the base of the mesh on the surface, the pivot is rarely at the bottom
            float pivot_to_bottom = 0.0f;
            BoundingBox aabb;
            if (get_world_aabb(entity, aabb))
            {
                pivot_to_bottom = entity->GetPosition().y - aabb.GetMin().y;
            }

            // a surface resting exactly on the ground loses the depth fight and the terrain shows
            // through it, and the bigger the slab the further away it is seen from, so the gap has
            // to grow with it or the far end starts flickering through
            const float clearance = min(max(span * 0.001f, 0.05f), 0.5f);

            entity->SetPosition(Vector3(
                snap_position.x,
                snap_position.y + pivot_to_bottom + offset + clearance,
                snap_position.z
            ));

            return true;
        }

        bool snap_entity_position(
            Entity* entity,
            Terrain* terrain,
            const unordered_set<Entity*>& ignored,
            float offset
        )
        {
            if (!entity)
            {
                return false;
            }

            Vector3 snap_position;
            Vector3 snap_normal = Vector3::Up;
            if (!find_snap_surface(entity, terrain, ignored, snap_position, snap_normal))
            {
                return false;
            }

            snap_position.y += offset;
            entity->SetPosition(snap_position);
            return true;
        }

        bool snap_spline_to_terrain(
            Entity* entity,
            Terrain* terrain,
            const unordered_set<Entity*>& ignored,
            float offset
        )
        {
            if (!entity)
            {
                return false;
            }

            Spline* spline = entity->GetComponent<Spline>();
            if (!spline)
            {
                return false;
            }

            // dropping only the control points leaves the pivot where it was authored, and every
            // wall, light and camera parented to the road keeps riding it, so land the pivot too,
            // the control points are set in world space right after and do not care where it sits
            const float clearance = 0.05f;
            if (terrain)
            {
                const Vector3 pivot = entity->GetPosition();
                float pivot_ground  = 0.0f;
                if (terrain->SampleHeight(pivot.x, pivot.z, pivot_ground))
                {
                    entity->SetPosition(Vector3(pivot.x, pivot_ground + offset + clearance, pivot.z));
                }
            }

            const uint32_t child_count = entity->GetChildrenCount();
            for (uint32_t i = 0; i < child_count; i++)
            {
                Entity* child = entity->GetChildByIndex(i);
                if (!child)
                {
                    continue;
                }

                if (child->GetObjectName().find("spline_point_") != 0)
                {
                    continue;
                }

                const Vector3 point = child->GetPosition();
                float ground        = 0.0f;
                if (terrain && terrain->SampleHeight(point.x, point.z, ground))
                {
                    child->SetPosition(Vector3(point.x, ground + offset + clearance, point.z));
                }
                else
                {
                    snap_entity_position(child, terrain, ignored, offset + clearance);
                }
            }

            // denser samples between points follow the heightfield
            spline->SetConformToTerrain(true);
            if (spline->GetMeshEnabled() || spline->HasRoadMesh())
            {
                spline->GenerateRoadMesh();
            }

            // props and lights ride the spline frames, rebuild them onto the new path
            if (spline->HasSpawnedInstances())
            {
                spline->SpawnInstances();
            }

            return true;
        }

        uint32_t snap_splines_in_selection(const vector<Entity*>& entities, Terrain* terrain, float offset)
        {
            unordered_set<Entity*> unique;
            uint32_t count = 0;

            for (Entity* entity : entities)
            {
                vector<Entity*> splines;
                collect_spline_entities(entity, splines);
                for (Entity* spline_entity : splines)
                {
                    if (!spline_entity || !unique.insert(spline_entity).second)
                    {
                        continue;
                    }

                    unordered_set<Entity*> ignored;
                    if (snap_spline_to_terrain(spline_entity, terrain, ignored, offset))
                    {
                        count++;
                    }
                }
            }

            return count;
        }

        bool mesh_is_buried(Entity* entity, Terrain* terrain)
        {
            if (!entity || !terrain)
            {
                return false;
            }

            BoundingBox aabb;
            if (!get_world_aabb(entity, aabb))
            {
                return false;
            }

            float ground = 0.0f;
            if (!terrain->SampleHeight(entity->GetPosition().x, entity->GetPosition().z, ground))
            {
                return false;
            }

            return aabb.GetMin().y < (ground - 0.05f);
        }

        uint32_t snap_cargo_after_platform(
            const vector<Entity*>& entities,
            const vector<Entity*>& floors,
            Terrain* terrain,
            float offset
        )
        {
            unordered_set<Entity*> floor_tree;
            for (Entity* floor : floors)
            {
                Entity* root = floor_movable_root(floor, entities);
                if (!root)
                {
                    continue;
                }

                floor_tree.insert(root);
                vector<Entity*> descendants;
                root->GetDescendants(&descendants);
                for (Entity* descendant : descendants)
                {
                    if (descendant)
                    {
                        floor_tree.insert(descendant);
                    }
                }
            }

            unordered_set<Entity*> unique;
            uint32_t count = 0;
            for (Entity* entity : entities)
            {
                vector<Entity*> targets;
                collect_snappable_entities(entity, targets);
                for (Entity* target : targets)
                {
                    if (!target || !unique.insert(target).second)
                    {
                        continue;
                    }

                    if (floor_tree.count(target) > 0)
                    {
                        continue;
                    }

                    if (!has_spline_ancestor(target) && !mesh_is_buried(target, terrain))
                    {
                        continue;
                    }

                    unordered_set<Entity*> ignored;
                    if (snap_mesh_entity(target, terrain, ignored, offset))
                    {
                        count++;
                    }
                }
            }

            return count;
        }
    }

    bool Terrain::SnapEntityToTerrain(Entity* entity, float offset)
    {
        return SnapEntitiesToTerrain({ entity }, offset) > 0;
    }

    bool Terrain::SnapEntityToFlatTerrain(Entity* entity, float offset)
    {
        return SnapEntitiesToFlatTerrain({ entity }, offset) > 0;
    }

    uint32_t Terrain::SnapEntitiesToFlatTerrain(const vector<Entity*>& entities, float offset)
    {
        Terrain* terrain = FindActive();
        if (!terrain)
        {
            SP_LOG_WARNING("no terrain with a heightfield to flatten");
            return 0;
        }

        // a compact building floor gets a tight pad, a road drapes on the hills instead of being
        // dropped as a rigid slab and buried
        const bool had_platform = terrain->BuildSnapPlatform(entities, true);
        if (had_platform)
        {
            snap_splines_in_selection(entities, terrain, offset);
            snap_cargo_after_platform(entities, {}, terrain, offset);
            return 1;
        }

        if (selection_has_spline(entities))
        {
            return SnapEntitiesToTerrain(entities, offset, false);
        }

        if (!terrain->BuildSnapPlatform(entities, false))
        {
            SP_LOG_WARNING("nothing snappable in the selection, no footprint to flatten");
            return 0;
        }

        snap_splines_in_selection(entities, terrain, offset);
        snap_cargo_after_platform(entities, {}, terrain, offset);
        return 1;
    }


    uint32_t Terrain::SnapEntitiesToTerrain(const vector<Entity*>& entities, float offset, bool build_platform)
    {
        Terrain* terrain = FindActive();
        if (build_platform && terrain && terrain->BuildSnapPlatform(entities, true))
        {
            snap_splines_in_selection(entities, terrain, offset);
            snap_cargo_after_platform(entities, {}, terrain, offset);
            return 1;
        }

        unordered_set<Entity*> unique_splines;
        unordered_set<Entity*> unique_targets;
        vector<Entity*> splines;
        vector<Entity*> targets;

        for (Entity* entity : entities)
        {
            vector<Entity*> collected_splines;
            collect_spline_entities(entity, collected_splines);
            for (Entity* spline_entity : collected_splines)
            {
                if (unique_splines.insert(spline_entity).second)
                {
                    splines.push_back(spline_entity);
                }
            }

            vector<Entity*> collected;
            collect_snappable_entities(entity, collected);
            for (Entity* target : collected)
            {
                if (unique_targets.insert(target).second)
                {
                    targets.push_back(target);
                }
            }
        }

        // an entity that has not been snapped yet may still be floating, so it cannot serve as
        // ground, once it lands it becomes a valid surface for whatever sits on top of it
        unordered_set<Entity*> pending = unique_targets;
        for (Entity* spline_entity : splines)
        {
            pending.insert(spline_entity);

            vector<Entity*> spline_descendants;
            spline_entity->GetDescendants(&spline_descendants);
            for (Entity* descendant : spline_descendants)
            {
                pending.insert(descendant);
            }
        }

        uint32_t count = 0;
        for (Entity* spline_entity : splines)
        {
            if (snap_spline_to_terrain(spline_entity, terrain, pending, offset))
            {
                count++;
            }
        }

        // work from the ground up, the lowest entity settles first and then counts as a surface,
        // so a platform lands on the terrain and everything standing on it stacks onto the platform
        struct snap_order
        {
            Entity* entity;
            float bottom;
            uint32_t depth;
        };

        vector<snap_order> ordered;
        ordered.reserve(targets.size());

        for (Entity* target : targets)
        {
            uint32_t depth = 0;
            for (Entity* parent = target->GetParent(); parent; parent = parent->GetParent())
            {
                depth++;
            }

            // a parent sorts with its lowest batch descendant, it must never move after they settle
            float bottom = entity_bottom(target);
            vector<Entity*> descendants;
            target->GetDescendants(&descendants);
            for (Entity* descendant : descendants)
            {
                if (unique_targets.count(descendant) > 0)
                {
                    bottom = min(bottom, entity_bottom(descendant));
                }
            }

            ordered.push_back({ target, bottom, depth });
        }

        sort(ordered.begin(), ordered.end(), [](const snap_order& a, const snap_order& b)
        {
            if (a.bottom != b.bottom)
            {
                return a.bottom < b.bottom;
            }

            return a.depth < b.depth;
        });

        struct snap_shift
        {
            Vector3 position;
            float delta_y;
        };

        vector<snap_shift> shifts;
        unordered_set<Entity*> snapped;

        for (const snap_order& item : ordered)
        {
            // it has had its turn, from now on it is ground for whatever sits above it
            pending.erase(item.entity);

            const float y_before = item.entity->GetPosition().y;
            if (snap_mesh_entity(item.entity, terrain, pending, offset))
            {
                const Vector3 landed = item.entity->GetPosition();
                shifts.push_back({ landed, landed.y - y_before });
                snapped.insert(item.entity);
                count++;
            }
        }

        // lights, markers and other mesh free entities cannot be raycast against anything, so they
        // take the vertical shift of the nearest thing that did move and keep their local layout
        if (!shifts.empty())
        {
            unordered_set<Entity*> has_snapped_below;
            for (Entity* entity : snapped)
            {
                for (Entity* ancestor = entity; ancestor; ancestor = ancestor->GetParent())
                {
                    if (!has_snapped_below.insert(ancestor).second)
                    {
                        break;
                    }
                }
            }

            vector<Entity*> orphans;
            for (Entity* entity : entities)
            {
                collect_unsnapped_roots(entity, snapped, has_snapped_below, orphans);
            }

            for (Entity* orphan : orphans)
            {
                const Vector3 position = orphan->GetPosition();

                float best_distance = numeric_limits<float>::max();
                float best_delta    = 0.0f;
                for (const snap_shift& shift : shifts)
                {
                    const float delta_x  = shift.position.x - position.x;
                    const float delta_z  = shift.position.z - position.z;
                    const float distance = delta_x * delta_x + delta_z * delta_z;

                    if (distance < best_distance)
                    {
                        best_distance = distance;
                        best_delta    = shift.delta_y;
                    }
                }

                orphan->SetPosition(Vector3(position.x, position.y + best_delta, position.z));
                count++;
            }

            SP_LOG_INFO(
                "snap: %zu entities snapped, %zu mesh free entities carried by their neighbours",
                shifts.size(),
                orphans.size()
            );
        }

        // anything visible left hanging in the air, or swallowed by the ground, is a bug, name the
        // worst offenders rather than leaving them to be spotted by eye
        {
            struct offender
            {
                Entity* entity;
                float amount;
            };

            vector<offender> floating;
            vector<offender> buried;

            for (Entity* entity : entities)
            {
                vector<Entity*> parts;
                parts.push_back(entity);
                entity->GetDescendants(&parts);

                for (Entity* part : parts)
                {
                    if (!part || is_terrain_tile_or_water(part))
                    {
                        continue;
                    }

                    // a bare group node has no business on the ground, only things you can see
                    Render* render    = part->GetComponent<Render>();
                    const bool meshed = render && render->GetMesh();
                    const bool visible =
                        meshed ||
                        part->GetComponent<Light>() ||
                        part->GetComponent<Camera>();

                    if (!visible)
                    {
                        continue;
                    }

                    const Vector3 position = part->GetPosition();
                    float ground           = 0.0f;
                    if (!terrain->SampleHeight(position.x, position.z, ground))
                    {
                        continue;
                    }

                    // a spline pivot sits far from its own road mesh, so geometry is judged by its
                    // box and only a light or a camera has to fall back on the pivot
                    BoundingBox aabb;
                    const bool has_box = meshed && get_world_aabb(part, aabb);
                    const float bottom = has_box ? aabb.GetMin().y : position.y;

                    if (bottom - ground > 50.0f)
                    {
                        floating.push_back({ part, bottom - ground });
                    }

                    if (!has_box)
                    {
                        continue;
                    }

                    const Vector3 box_min            = aabb.GetMin();
                    const Vector3 box_max            = aabb.GetMax();
                    const TerrainGridMapping mapping = terrain->GetGridMapping();
                    const uint32_t samples_x         = footprint_samples(box_max.x - box_min.x, mapping.scale_x);
                    const uint32_t samples_z         = footprint_samples(box_max.z - box_min.z, mapping.scale_z);

                    float highest = ground;
                    for (uint32_t iz = 0; iz < samples_z; iz++)
                    {
                        for (uint32_t ix = 0; ix < samples_x; ix++)
                        {
                            const float u = (samples_x > 1) ? static_cast<float>(ix) / static_cast<float>(samples_x - 1) : 0.5f;
                            const float v = (samples_z > 1) ? static_cast<float>(iz) / static_cast<float>(samples_z - 1) : 0.5f;

                            float sampled = 0.0f;
                            if (terrain->SampleHeight(
                                box_min.x + (box_max.x - box_min.x) * u,
                                box_min.z + (box_max.z - box_min.z) * v,
                                sampled
                            ))
                            {
                                highest = max(highest, sampled);
                            }
                        }
                    }

                    if (box_max.y < highest - 0.5f)
                    {
                        buried.push_back({ part, highest - box_max.y });
                    }
                }
            }

            auto worst_first = [](vector<offender>& list)
            {
                sort(list.begin(), list.end(), [](const offender& a, const offender& b)
                {
                    return a.amount > b.amount;
                });

                return min<size_t>(list.size(), 12);
            };

            if (!floating.empty())
            {
                const size_t reported = worst_first(floating);
                SP_LOG_WARNING("snap: %zu visible entities are still over 50 m above the ground", floating.size());

                for (size_t i = 0; i < reported; i++)
                {
                    Entity* parent = floating[i].entity->GetParent();
                    SP_LOG_WARNING(
                        "snap: '%s' floats %.0f m, parent '%s'",
                        floating[i].entity->GetObjectName().c_str(),
                        floating[i].amount,
                        parent ? parent->GetObjectName().c_str() : "none"
                    );
                }
            }

            if (!buried.empty())
            {
                const size_t reported = worst_first(buried);
                SP_LOG_WARNING("snap: %zu meshes are completely under the terrain", buried.size());

                for (size_t i = 0; i < reported; i++)
                {
                    Entity* parent = buried[i].entity->GetParent();
                    SP_LOG_WARNING(
                        "snap: '%s' is buried %.1f m, parent '%s'",
                        buried[i].entity->GetObjectName().c_str(),
                        buried[i].amount,
                        parent ? parent->GetObjectName().c_str() : "none"
                    );
                }
            }
        }

        return count;
    }

    void Terrain::RememberPlatform(const TerrainPlatform& platform_in)
    {
        // a pad is stamped for where its owner stands right now
        TerrainPlatform platform = platform_in;
        if (!platform.anchored)
        {
            if (Entity* owner = World::GetEntityById(platform.entity_id))
            {
                platform.anchored        = true;
                platform.anchor_position = owner->GetPosition();
                platform.anchor_rotation = owner->GetRotation();
                platform.seen_position   = platform.anchor_position;
                platform.seen_rotation   = platform.anchor_rotation;
            }
        }

        auto area = [](const TerrainPlatform& pad) -> float
        {
            if (pad.half_x > 0.0f && pad.half_z > 0.0f)
            {
                return pad.half_x * pad.half_z * 4.0f;
            }

            return max(pad.max_x - pad.min_x, 0.0f) * max(pad.max_z - pad.min_z, 0.0f);
        };

        auto iou = [&](const TerrainPlatform& a, const TerrainPlatform& b) -> float
        {
            const float inter_x = max(0.0f, min(a.max_x, b.max_x) - max(a.min_x, b.min_x));
            const float inter_z = max(0.0f, min(a.max_z, b.max_z) - max(a.min_z, b.min_z));
            const float inter   = inter_x * inter_z;
            const float uni     = area(a) + area(b) - inter;
            return uni > 0.0f ? inter / uni : 0.0f;
        };

        const float span = max(platform.half_x, platform.half_z) * 2.0f;
        if (span > 1200.0f)
        {
            return;
        }

        unique_lock lock(m_platform_mutex);
        m_platform_owner_revision = 0;
        m_platform_index_dirty = true;
        for (TerrainPlatform& existing : m_platforms)
        {
            if ((platform.entity_id != 0 && existing.entity_id == platform.entity_id) ||
                iou(existing, platform) > 0.5f)
            {
                existing = platform;
                return;
            }
        }

        m_platforms.push_back(platform);
    }

    void Terrain::PruneOrphanPlatforms()
    {
        unique_lock lock(m_platform_mutex);
        m_platform_owner_revision = 0;
        const size_t count_before = m_platforms.size();
        m_platforms.erase(
            remove_if(
                m_platforms.begin(),
                m_platforms.end(),
                [](TerrainPlatform& pad)
                {
                    // an anchored pad whose owner is alive is carried along by FollowPlatformOwners
                    if (pad.anchored && pad.entity_id != 0 && World::GetEntityById(pad.entity_id))
                    {
                        return false;
                    }

                    // geometry only, a pad whose building walked away is an orphan even if it is alive
                    Entity* occupant = platform_find_occupant(pad);
                    if (occupant && occupant->GetObjectId() != pad.entity_id)
                    {
                        pad.entity_id = occupant->GetObjectId();
                        pad.anchored  = false;
                    }

                    return occupant == nullptr;
                }
            ),
            m_platforms.end()
        );
        m_platform_index_dirty |= count_before != m_platforms.size();
    }

    void Terrain::ApplyPlatformsToProps()
    {
        if (m_platforms.empty())
        {
            return;
        }

        for (const TerrainPlatform& platform : m_platforms)
        {
            RestampPropsForPad(platform, false);
        }

        if (UploadPropMask())
        {
            WorldHelpers::RefreshTerrainGpuScatter(this);
        }
    }

    void Terrain::OnBiomePropsPopulated(bool seeds_and_exclusions_applied)
    {
        if (!ProgressTracker::IsLoading(ProgressType::World))
        {
            PruneOrphanPlatforms();
        }

        if (seeds_and_exclusions_applied)
        {
            if (!m_platforms.empty())
            {
                for (const TerrainPlatform& platform : m_platforms)
                {
                    RestampPropsForPad(platform, false, false);
                }

                if (UploadPropMask())
                {
                    WorldHelpers::RefreshTerrainGpuScatter(this);
                }
            }
            return;
        }

        SnapshotPropInstances();
        ApplyPlatformsToProps();
        m_road_exclusions_hash = 0;
        MarkSplinePropCarvesDirty();
    }

    void Terrain::OnBiomePropsRepopulated(const vector<uint32_t>& tile_indices)
    {
        if (!m_entity_ptr || tile_indices.empty())
        {
            return;
        }

        // the seeds of the removed props are gone already, the fresh ones come from the tile subtrees
        unordered_set<uint32_t> touched(tile_indices.begin(), tile_indices.end());
        for (Entity* child : m_entity_ptr->GetChildren())
        {
            const int index = ParseTileIndex(child);
            if (index < 0 || touched.find(static_cast<uint32_t>(index)) == touched.end())
            {
                continue;
            }

            SnapshotPropSeedsUnder(child, false);
        }

        // the pads standing on these tiles have to hide the new props the same way they hid the old
        bool mask_changed = false;
        for (const TerrainPlatform& platform : m_platforms)
        {
            unordered_set<uint32_t> pad_tiles;
            CollectTilesInWorldRect(platform.min_x, platform.min_z, platform.max_x, platform.max_z, pad_tiles);

            bool overlaps = false;
            for (uint32_t tile_index : pad_tiles)
            {
                if (touched.find(tile_index) != touched.end())
                {
                    overlaps = true;
                    break;
                }
            }

            if (overlaps)
            {
                RestampPropsForPad(platform, false);
                mask_changed = true;
            }
        }

        if (mask_changed && UploadPropMask())
        {
            WorldHelpers::RefreshTerrainGpuScatter(this);
        }

        MarkSplinePropCarvesDirty();
    }

    void Terrain::ForgetPlatform(uint64_t entity_id)
    {
        if (entity_id == 0)
        {
            return;
        }

        unique_lock lock(m_platform_mutex);
        const size_t count_before = m_platforms.size();
        m_platforms.erase(
            remove_if(
                m_platforms.begin(),
                m_platforms.end(),
                [entity_id](const TerrainPlatform& pad)
                {
                    return pad.entity_id == entity_id;
                }
            ),
            m_platforms.end()
        );
        m_platform_index_dirty |= count_before != m_platforms.size();
    }

    void Terrain::SnapshotSeed()
    {
        m_platform_owner_revision = 0;
        m_positions_seed = m_positions;
    }

    void Terrain::PaintPadFromSeed(
        float center_x,
        float center_z,
        float half_x,
        float half_z,
        float yaw,
        float world_height,
        float blend_margin,
        bool restore_only
    )
    {
        if (!HasHeightfield() || m_positions_seed.size() != m_positions.size())
        {
            return;
        }

        float local_cx     = center_x;
        float local_cz     = center_z;
        float local_hx     = half_x;
        float local_hz     = half_z;
        float local_yaw    = yaw;
        float local_height = world_height;

        if (Entity* entity = GetEntity())
        {
            const Matrix inverse = entity->GetMatrix().Inverted();
            const Vector3 local_center = inverse * Vector3(center_x, world_height, center_z);
            local_cx     = local_center.x;
            local_cz     = local_center.z;
            local_height = local_center.y;

            const Vector3 world_axis(center_x + cosf(yaw), world_height, center_z + sinf(yaw));
            const Vector3 local_axis = inverse * world_axis - local_center;
            local_yaw = atan2f(local_axis.z, local_axis.x);

            const Vector3 world_x(center_x + cosf(yaw) * half_x, world_height, center_z + sinf(yaw) * half_x);
            const Vector3 world_z(center_x - sinf(yaw) * half_z, world_height, center_z + cosf(yaw) * half_z);
            local_hx = (inverse * world_x - local_center).Length();
            local_hz = (inverse * world_z - local_center).Length();
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const float step_x = max(mapping.scale_x, 0.001f);
        const float step_z = max(mapping.scale_z, 0.001f);
        const float cell   = max(step_x, step_z);
        const float margin = max(max(blend_margin, 0.0f), cell);
        const float inner  = min(cell * 0.51f, margin);
        float min_x = 0.0f;
        float min_z = 0.0f;
        float max_x = 0.0f;
        float max_z = 0.0f;
        obb_write_aabb(local_cx, local_cz, local_hx, local_hz, local_yaw, min_x, min_z, max_x, max_z);
        min_x -= margin;
        max_x += margin;
        min_z -= margin;
        max_z += margin;
        const int x0 = max(static_cast<int>(floorf((min_x + mapping.offset_x) / step_x)), 0);
        const int z0 = max(static_cast<int>(floorf((min_z + mapping.offset_z) / step_z)), 0);
        const int x1 = min(static_cast<int>(ceilf((max_x + mapping.offset_x) / step_x)), static_cast<int>(m_dense_width) - 1);
        const int z1 = min(static_cast<int>(ceilf((max_z + mapping.offset_z) / step_z)), static_cast<int>(m_dense_height) - 1);

        // Remove only this region's old road contribution before repainting. Reapply
        // cached road envelopes below, without invalidating or rebuilding whole roads.
        const bool has_road_delta = m_road_carve_delta.size() == m_positions.size();
        if (has_road_delta)
        {
            for (int z = z0; z <= z1; ++z)
            for (int x = x0; x <= x1; ++x)
            {
                const size_t index = static_cast<size_t>(z) * m_dense_width + x;
                m_positions[index].y -= m_road_carve_delta[index];
                m_road_carve_delta[index] = 0.0f;
            }
        }

        for (int z = z0; z <= z1; z++)
        {
            for (int x = x0; x <= x1; x++)
            {
                const uint32_t index = static_cast<uint32_t>(z) * m_dense_width + static_cast<uint32_t>(x);
                Vector3& position    = m_positions[index];
                const float distance = obb_outside_distance(
                    position.x,
                    position.z,
                    local_cx,
                    local_cz,
                    local_hx,
                    local_hz,
                    local_yaw
                );

                if (distance > margin)
                {
                    continue;
                }

                const float seed_y = m_positions_seed[index].y;
                if (restore_only)
                {
                    position.y = seed_y;
                    continue;
                }

                float weight = 1.0f;
                if (distance > inner && margin > inner)
                {
                    const float t = (distance - inner) / (margin - inner);
                    weight        = 1.0f - (t * t * (3.0f - 2.0f * t));
                }

                position.y = seed_y + (local_height - seed_y) * weight;
            }
        }

        ApplyRoadHeightConstraints(m_positions, m_dense_width, mapping,
            x0, z0, x1, z1, 0.75f * cell, has_road_delta ? &m_road_carve_delta : nullptr);

        // the flush repairs mesh, height texture and the flat height mirror for this rect only
        MarkHeightsDirty(x0, z0, x1, z1);

        // whatever painted or restored here, the pages over it are re-derived from the pads that remain
        MarkDetailDirtyCells(x0 - 1, z0 - 1, x1, z1, false);
    }

    void Terrain::MarkRoadCarvesDirtyInGridRect(int32_t x0, int32_t z0, int32_t x1, int32_t z1)
    {
        // only the roads whose footprint overlaps the rect re-carve, the rest keep their delta
        for (const auto& [id, bounds] : m_road_carve_bounds)
        {
            if (bounds[1] < x0 || bounds[0] > x1 || bounds[3] < z0 || bounds[2] > z1)
            {
                continue;
            }

            MarkSplineHeightCarvesDirty(id);
            // Terrain painting changes the base even if the deck samples are identical.
            m_road_carve_jobs.erase(id);
        }
    }

    bool Terrain::PadWithinReach(const TerrainPlatform& pad, float slack)
    {
        if (pad.half_x <= 0.05f || pad.half_z <= 0.05f)
        {
            return true;
        }

        float ground_min = 0.0f;
        float ground_max = 0.0f;
        if (!SampleSeedRange(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, ground_min, ground_max))
        {
            return true;
        }

        return pad_within_reach(pad.height, ground_min, ground_max, pad.half_x, pad.half_z, slack);
    }

    bool Terrain::SampleSeedRange(
        float center_x,
        float center_z,
        float half_x,
        float half_z,
        float yaw,
        float& out_min,
        float& out_max
    )
    {
        out_min = 0.0f;
        out_max = 0.0f;
        if (m_positions_seed.size() != m_positions.size() || !HasHeightfield())
        {
            return false;
        }

        float local_cx  = center_x;
        float local_cz  = center_z;
        float local_hx  = half_x;
        float local_hz  = half_z;
        float local_yaw = yaw;
        if (Entity* entity = GetEntity())
        {
            const Matrix inverse = entity->GetMatrix().Inverted();
            const Vector3 local_center = inverse * Vector3(center_x, 0.0f, center_z);
            local_cx = local_center.x;
            local_cz = local_center.z;
            const Vector3 local_axis = inverse * Vector3(center_x + cosf(yaw), 0.0f, center_z + sinf(yaw)) - local_center;
            local_yaw = atan2f(local_axis.z, local_axis.x);
            local_hx = (inverse * Vector3(center_x + cosf(yaw) * half_x, 0.0f, center_z + sinf(yaw) * half_x) - local_center).Length();
            local_hz = (inverse * Vector3(center_x - sinf(yaw) * half_z, 0.0f, center_z + cosf(yaw) * half_z) - local_center).Length();
        }

        float highest = -numeric_limits<float>::max();
        float lowest  = numeric_limits<float>::max();
        uint32_t count = 0;
        float min_x = 0.0f;
        float min_z = 0.0f;
        float max_x = 0.0f;
        float max_z = 0.0f;
        obb_write_aabb(local_cx, local_cz, local_hx, local_hz, local_yaw, min_x, min_z, max_x, max_z);

        const TerrainGridMapping mapping = GetGridMapping();
        const float step_x = max(mapping.scale_x, 0.001f);
        const float step_z = max(mapping.scale_z, 0.001f);
        const int x0 = max(static_cast<int>(floorf((min_x + mapping.offset_x) / step_x)), 0);
        const int z0 = max(static_cast<int>(floorf((min_z + mapping.offset_z) / step_z)), 0);
        const int x1 = min(static_cast<int>(ceilf((max_x + mapping.offset_x) / step_x)), static_cast<int>(m_dense_width) - 1);
        const int z1 = min(static_cast<int>(ceilf((max_z + mapping.offset_z) / step_z)), static_cast<int>(m_dense_height) - 1);

        for (int z = z0; z <= z1; z++)
        {
            for (int x = x0; x <= x1; x++)
            {
                const uint32_t index = static_cast<uint32_t>(z) * m_dense_width + static_cast<uint32_t>(x);
                const Vector3& local = m_positions_seed[index];
                if (obb_outside_distance(local.x, local.z, local_cx, local_cz, local_hx, local_hz, local_yaw) > 0.0f)
                {
                    continue;
                }

                float world_y = local.y;
                if (Entity* entity = GetEntity())
                {
                    world_y = (entity->GetMatrix() * Vector3(local.x, local.y, local.z)).y;
                }

                highest = max(highest, world_y);
                lowest  = min(lowest, world_y);
                count++;
            }
        }

        // a footprint smaller than a grid cell holds no vertex, the centre and corners still read the ground
        const float c = cosf(local_yaw);
        const float s = sinf(local_yaw);
        const float probes[5][2] = { { 0.0f, 0.0f }, { -1.0f, -1.0f }, { 1.0f, -1.0f }, { -1.0f, 1.0f }, { 1.0f, 1.0f } };
        for (const auto& probe : probes)
        {
            const float lx = local_cx + c * probe[0] * local_hx - s * probe[1] * local_hz;
            const float lz = local_cz + s * probe[0] * local_hx + c * probe[1] * local_hz;
            const float local_y = TerrainSystem::SampleHeight(m_positions_seed, m_dense_width, m_dense_height, lx, lz, mapping);
            float world_y = local_y;
            if (Entity* entity = GetEntity())
            {
                world_y = (entity->GetMatrix() * Vector3(lx, local_y, lz)).y;
            }

            highest = max(highest, world_y);
            lowest  = min(lowest, world_y);
            count++;
        }

        if (count == 0)
        {
            return false;
        }

        out_min = lowest;
        out_max = highest;
        return true;
    }

    void Terrain::DestroyPadOverlays()
    {
        if (!m_entity_ptr)
        {
            return;
        }

        if (Entity* pad = m_entity_ptr->GetChildByName("live_pad"))
        {
            detach_render_mesh(pad);
            World::RemoveEntity(pad);
        }

        if (Entity* pad = m_entity_ptr->GetChildByName("pad_overlay"))
        {
            detach_render_mesh(pad);
            World::RemoveEntity(pad);
        }
    }

    // the pad surfaces live in the terrain detail pages now, these keep the pad bookkeeping's
    // vocabulary and queue the affected cells for a rebuild, see terrain_detail.cpp
    void Terrain::DestroyPadRefine(uint64_t entity_id)
    {
        if (entity_id == 0)
        {
            return;
        }

        // a world saved before the pages existed can still carry an overlay child
        if (m_entity_ptr)
        {
            if (Entity* child = m_entity_ptr->GetChildByName(pad_refine_name(entity_id)))
            {
                detach_render_mesh(child);
                World::RemoveEntity(child);
            }
        }

        for (const TerrainPlatform& pad : m_platforms)
        {
            if (pad.entity_id == entity_id)
            {
                MarkDetailDirtyForPad(pad, true);
            }
        }
    }

    void Terrain::DestroyAllPadRefines()
    {
        if (m_entity_ptr)
        {
            vector<Entity*> children = m_entity_ptr->GetChildren();
            for (Entity* child : children)
            {
                if (child && is_pad_refine_name(child->GetObjectName()))
                {
                    detach_render_mesh(child);
                    World::RemoveEntity(child);
                }
            }
        }

        DestroyDetail();
    }

    void Terrain::SyncPadRefine(const TerrainPlatform& pad, bool cook_physics)
    {
        MarkDetailDirtyForPad(pad, cook_physics);
    }

    void Terrain::CookPadRefine(uint64_t entity_id)
    {
        for (const TerrainPlatform& pad : m_platforms)
        {
            if (pad.entity_id == entity_id)
            {
                MarkDetailDirtyForPad(pad, true);
            }
        }
    }

    void Terrain::RebuildCommittedRefines()
    {
        for (const TerrainPlatform& pad : m_platforms)
        {
            SyncPadRefine(pad, true);
        }
    }

    const TerrainScatterLayer* Terrain::SurfacePropLayer(Entity* entity) const
    {
        while (entity && !entity->HasTag("terrain_prop"))
            entity = entity->GetParent();
        if (entity)
        {
            for (const auto& layer : m_scatter_layers)
                if ((layer.flags & TerrainScatterFlags_FollowSurface) && !layer.mountain_rocks && layer.name == entity->GetObjectName())
                    return &layer;
        }
        return nullptr;
    }

    // Scatter is cached against the coarse terrain. Road detail streams in and out
    // later, so keep the original XZ anchors and refit the base at its final scale.
    void Terrain::SeatSurfaceProp(Instance& local, const Vector3& tile_offset, const TerrainScatterLayer& layer) const
    {
        const float x = tile_offset.x + local.position_x;
        const float z = tile_offset.z + local.position_z;
        const float h = SampleSurfaceLocal(x, z);
        const float r = clamp(0.25f * max(local.scale_x, local.scale_z), 0.08f, 0.75f);
        const float left  = SampleSurfaceLocal(x - r, z);
        const float right = SampleSurfaceLocal(x + r, z);
        const float back  = SampleSurfaceLocal(x, z - r);
        const float front = SampleSurfaceLocal(x, z + r);
        const Vector3 up = Vector3(left - right, 2.0f * r, back - front).Normalized();
        // A convex crest needs extra burial where the base hangs past its peak.
        const float drop = clamp(h - 0.5f * min(left + right, back + front), 0.0f, r * 0.40f);
        local.position_y = h - tile_offset.y - drop + (layer.surface_offset - layer.sink * local.scale_y) / max(up.y, 0.4f);
        if (layer.align_to_normal > 0 && !(layer.flags & TerrainScatterFlags_Tumble))
        {
            const Quaternion original = local.GetRotation();
            const Vector3 old_up = original * Vector3::Up;
            const Quaternion tilt = Quaternion::Lerp(Quaternion::Identity, Quaternion::FromRotation(Vector3::Up, up), saturate(layer.align_to_normal));
            const Quaternion rotation = tilt * Quaternion::FromRotation(old_up, Vector3::Up) * original;
            local.SetMatrix(Matrix(Vector3(local.position_x, local.position_y, local.position_z), rotation,
                Vector3(local.scale_x, local.scale_y, local.scale_z)));
        }
    }

    void Terrain::SnapPropsToSurface(
        float center_x,
        float center_z,
        float deform_hx,
        float deform_hz,
        float object_hx,
        float object_hz,
        float yaw,
        bool detail_only
    )
    {
        if (!m_entity_ptr)
        {
            return;
        }

        auto in_obb = [&](float x, float z, float half_x, float half_z) -> bool
        {
            return obb_outside_distance(x, z, center_x, center_z, half_x, half_z, yaw) <= 0.0f;
        };

        float min_x = 0.0f;
        float min_z = 0.0f;
        float max_x = 0.0f;
        float max_z = 0.0f;
        obb_write_aabb(center_x, center_z, deform_hx, deform_hz, yaw, min_x, min_z, max_x, max_z);
        vector<Entity*> props;
        CollectPropRendersInWorldRect(min_x, min_z, max_x, max_z, true, props);

        for (Entity* entity : props)
        {
            const TerrainScatterLayer* surface = SurfacePropLayer(entity);
            if (detail_only && !surface)
                continue;
            Render* render = entity->GetComponent<Render>();
            if (!render)
            {
                continue;
            }

            if (render->HasInstancing())
            {
                if (surface)
                {
                    const Matrix& world = entity->GetMatrix();
                    const Vector3 offset = (world * m_entity_ptr->GetMatrix().Inverted()).GetTranslation();
                    const auto& instances = render->GetSceneData().instances.Get();
                    vector<Instance> adjusted;
                    for (size_t i = 0; i < instances.size(); ++i)
                    {
                        Instance local = instances[i];
                        const Vector3 p = world * Vector3(local.position_x, local.position_y, local.position_z);
                        if (p.x < min_x || p.x > max_x || p.z < min_z || p.z > max_z)
                            continue;
                        if (!detail_only && (!in_obb(p.x, p.z, deform_hx, deform_hz) || in_obb(p.x, p.z, object_hx, object_hz)))
                            continue;
                        SeatSurfaceProp(local, offset, *surface);
                        if (fabsf(local.position_y - instances[i].position_y) < 0.001f &&
                            local.rotation_xy == instances[i].rotation_xy && local.rotation_zw == instances[i].rotation_zw)
                            continue;
                        if (adjusted.empty()) adjusted = instances;
                        adjusted[i] = local;
                    }
                    if (!adjusted.empty()) render->SetInstances(adjusted);
                    continue;
                }
                vector<Matrix> next;
                const uint32_t count = render->GetInstanceCount();
                next.reserve(count);
                bool changed         = false;
                const Matrix world   = entity->GetMatrix();
                const Matrix inverse = world.Inverted();
                for (uint32_t i = 0; i < count; i++)
                {
                    Matrix local           = render->GetInstance(i, false);
                    const Vector3 position = (local * world).GetTranslation();
                    if (!in_obb(position.x, position.z, deform_hx, deform_hz) ||
                        in_obb(position.x, position.z, object_hx, object_hz))
                    {
                        next.push_back(local);
                        continue;
                    }

                    float height = position.y;
                    if (SampleHeight(position.x, position.z, height))
                    {
                        const Vector3 local_pos = inverse * Vector3(position.x, height, position.z);
                        if (fabsf(local_pos.y - local.m31) > 1e-3f)
                        {
                            local.m30 = local_pos.x;
                            local.m31 = local_pos.y;
                            local.m32 = local_pos.z;
                            changed = true;
                        }
                    }

                    next.push_back(local);
                }

                if (changed)
                {
                    render->SetInstances(next);
                }
            }
            else if (entity->GetChildrenCount() == 0)
            {
                const Vector3 world = entity->GetPosition();
                if (in_obb(world.x, world.z, deform_hx, deform_hz) &&
                    !in_obb(world.x, world.z, object_hx, object_hz))
                {
                    float height = world.y;
                    if (SampleHeight(world.x, world.z, height))
                    {
                        entity->SetPosition(Vector3(world.x, height, world.z));
                    }
                }
            }
        }
    }

    void Terrain::RestampPropsForPad(const TerrainPlatform& pad, bool restore, bool update_instances)
    {
        SP_PROFILE_CPU();
        const TerrainGridMapping mapping = GetGridMapping();
        const float cell = max(max(mapping.scale_x, mapping.scale_z), 1.0f);
        float deform_hx = 0.0f;
        float deform_hz = 0.0f;
        pad_deform_extents(pad, cell, deform_hx, deform_hz);

        RestorePropMaskFootprint(pad.center_x, pad.center_z, deform_hx, deform_hz, pad.yaw);
        if (update_instances)
            RestoreFootprintProps(pad.center_x, pad.center_z, deform_hx, deform_hz, pad.yaw);
        if (restore) return;

        PunchPropMaskFootprint(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw);
        if (update_instances)
        {
            ClearFootprintProps(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw);
            SnapPropsToSurface(pad.center_x, pad.center_z, deform_hx, deform_hz, pad.half_x, pad.half_z, pad.yaw);
        }
    }

    void Terrain::SyncLivePadVisuals(const TerrainPlatform* restore, const TerrainPlatform* paint)
    {
        SP_PROFILE_CPU();
        // heights were already painted by the caller and sit in the dirty rect, everything here is
        // region work, collision waits for the debounce so a drag never cooks a heightfield per frame
        // Keep the last committed prop footprint; intermediate drag positions never
        // changed CPU instances and therefore do not need restoring at commit.
        if (!m_live_pad_props_dirty && (restore || paint))
        {
            m_live_pad_props_previous = restore ? *restore : *paint;
            m_live_pad_props_dirty = true;
        }
        if (restore)
        {
            if (!paint || paint->entity_id != restore->entity_id)
            {
                DestroyPadRefine(restore->entity_id);
            }
            RestampPropsForPad(*restore, true, false);
        }

        if (paint)
        {
            RestampPropsForPad(*paint, false, false);
        }
        else
        {
            if (m_live_pad_props_dirty) RestampPropsForPad(m_live_pad_props_previous, true);
            m_live_pad_props_dirty = false;
            DestroyPadOverlays();
        }

        FlushHeightEdits(false);
        const bool mask_recreated = UploadPropMask();

        // the refine reads the patched grid, so it comes after the flush
        if (paint)
        {
            SyncPadRefine(*paint, false);
        }

        if (mask_recreated)
        {
            PushToRenderer();
            WorldHelpers::RefreshTerrainGpuScatter(this);
        }
    }

    void Terrain::RestorePlatform(const TerrainPlatform& pad)
    {
        PaintPadFromSeed(
            pad.center_x,
            pad.center_z,
            pad.half_x,
            pad.half_z,
            pad.yaw,
            pad.height,
            pad.margin,
            true
        );
        DestroyPadRefine(pad.entity_id);
        ForgetPlatform(pad.entity_id);
        RestampPropsForPad(pad, true);

        FlushHeightEdits(true);
        if (UploadPropMask())
        {
            PushToRenderer();
            WorldHelpers::RefreshTerrainGpuScatter(this);
        }
    }

    void Terrain::RestoreLivePad()
    {
        if (!m_live_pad_active)
        {
            return;
        }

        if (m_live_pad_props_dirty) RestampPropsForPad(m_live_pad_props_previous, true);
        m_live_pad_props_dirty = false;
        RestorePlatform(m_live_pad);
        SetLivePlatform(nullptr);
        m_live_pad_dirty    = false;
        m_live_track_entity = 0;
        m_live_pad          = {};
    }

    void Terrain::FollowPlatformOwners()
    {
        if (ProgressTracker::IsLoading(ProgressType::World) || m_platforms.empty())
        {
            return;
        }

        // A large world can have thousands of stationary pads. Revisit their IDs
        // only when a watched owner changes or the previous scan left work pending.
        const uint64_t revision = Entity::GetWatchedTransformRevision();
        if (m_platform_owner_revision == revision) return;
        m_platform_owner_revision = revision;

        // any move counts, the editor drag, a parent, undo, scripts, mcp or a rewritten world file
        const double now = Timer::GetTimeMs();
        // Resolve the owner once per pad for both removal and motion. Apply
        // removals after traversal since restoring a pad mutates m_platforms.
        vector<TerrainPlatform> gone;
        vector<pair<TerrainPlatform, TerrainPlatform>> moves;
        for (TerrainPlatform& pad : m_platforms)
        {
            Entity* owner = platform_occupant(pad);
            if (!owner)
            {
                m_platform_owner_revision = 0;
                gone.push_back(pad);
                continue;
            }
            if (m_positions_seed.size() != m_positions.size() || (m_live_pad_active && pad.entity_id == m_live_pad.entity_id))
            {
                m_platform_owner_revision = 0;
                continue;
            }

            owner->WatchTransform();
            const Vector3 position    = owner->GetPosition();
            const Quaternion rotation = owner->GetRotation();
            if (!pad.anchored)
            {
                pad.anchored        = true;
                pad.anchor_position = position;
                pad.anchor_rotation = rotation;
                pad.seen_position   = position;
                pad.seen_rotation   = rotation;
                continue;
            }

            auto same_transform = [&](const Vector3& p, const Quaternion& q)
            {
                return (position - p).LengthSquared() < 0.0001f && fabsf(Quaternion::Dot(rotation, q)) > 0.99999f;
            };

            if (same_transform(pad.anchor_position, pad.anchor_rotation))
            {
                pad.seen_position = position;
                pad.seen_rotation = rotation;
                continue;
            }

            // wait for the owner to settle so an animated or scripted move does not recut the ground every frame
            m_platform_owner_revision = 0;
            if (!same_transform(pad.seen_position, pad.seen_rotation))
            {
                pad.seen_position   = position;
                pad.seen_rotation   = rotation;
                pad.seen_changed_ms = now;
                continue;
            }

            if (now - pad.seen_changed_ms < 250.0)
            {
                continue;
            }

            const Quaternion delta = rotation * pad.anchor_rotation.Inverse();
            const Vector3 offset   = delta * Vector3(pad.center_x - pad.anchor_position.x, 0.0f, pad.center_z - pad.anchor_position.z);
            const Vector3 axis     = delta * Vector3(cosf(pad.yaw), 0.0f, sinf(pad.yaw));

            TerrainPlatform moved = pad;
            moved.center_x        = position.x + offset.x;
            moved.center_z        = position.z + offset.z;
            moved.yaw             = atan2f(axis.z, axis.x);
            moved.height          = pad.height + (position.y - pad.anchor_position.y);
            moved.anchor_position = position;
            moved.anchor_rotation = rotation;

            // keep whatever slack the stored bounds had around the oriented box
            float old_min_x, old_min_z, old_max_x, old_max_z;
            obb_write_aabb(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, old_min_x, old_min_z, old_max_x, old_max_z);
            const float slack_x = max(((pad.max_x - pad.min_x) - (old_max_x - old_min_x)) * 0.5f, 0.0f);
            const float slack_z = max(((pad.max_z - pad.min_z) - (old_max_z - old_min_z)) * 0.5f, 0.0f);
            obb_write_aabb(moved.center_x, moved.center_z, moved.half_x, moved.half_z, moved.yaw, moved.min_x, moved.min_z, moved.max_x, moved.max_z);
            moved.min_x -= slack_x;
            moved.max_x += slack_x;
            moved.min_z -= slack_z;
            moved.max_z += slack_z;

            moves.emplace_back(pad, moved);
        }

        for (const TerrainPlatform& pad : gone)
            RestorePlatform(pad);

        if (moves.empty())
        {
            return;
        }

        vector<TerrainPlatform> retired;
        vector<TerrainPlatform> stamped;
        for (const auto& [previous, moved] : moves)
        {
            retired.push_back(previous);
            // a building seated at a street is where it belongs, so the ground comes up or down to it
            Entity* owner         = World::GetEntityById(moved.entity_id);
            const bool street_lot = owner && owner->HasTag("street_lot");
            if (PadWithinReach(moved, street_lot ? pad_saved_slack : 0.0f))
            {
                stamped.push_back(moved);
                float ground_min = 0.0f;
                float ground_max = 0.0f;
                if (street_lot && SampleSeedRange(moved.center_x, moved.center_z, moved.half_x, moved.half_z, moved.yaw, ground_min, ground_max))
                {
                    stamped.back().margin = pad_bank_margin(moved.base_margin >= 0.0f ? moved.base_margin : moved.margin, moved.height, ground_min, ground_max);
                }
            }
            else
            {
                SP_LOG_INFO("terrain pad of entity %llu released, its owner left the ground", static_cast<unsigned long long>(moved.entity_id));
            }
        }
        ReplacePlatforms(retired, stamped, "followed its owner");
    }

    void Terrain::ReplacePlatforms(const vector<TerrainPlatform>& retired, const vector<TerrainPlatform>& stamped, const char* reason)
    {
        const Stopwatch timer;
        // Refitting the plants pad by pad re-uploads the same tiles over and over. A batch, such as
        // the buildings that find their street after a load, refilters all of them once at the end.
        constexpr size_t batch_threshold = 8;
        const bool batch = retired.size() + stamped.size() > batch_threshold;
        BoundingBox batch_bounds(Vector3::Infinity, Vector3::InfinityNeg);
        auto grow = [&](const TerrainPlatform& pad)
        {
            const float reach = max(pad.margin, 0.0f) + 2.0f * max(max(GetGridMapping().scale_x, GetGridMapping().scale_z), 1.0f);
            batch_bounds.Merge(BoundingBox(Vector3(pad.min_x - reach, 0.0f, pad.min_z - reach), Vector3(pad.max_x + reach, 0.0f, pad.max_z + reach)));
        };

        for (const TerrainPlatform& previous : retired)
        {
            PaintPadFromSeed(previous.center_x, previous.center_z, previous.half_x, previous.half_z, previous.yaw, previous.height, previous.margin, true);
            DestroyPadRefine(previous.entity_id);
            ForgetPlatform(previous.entity_id);
            RestampPropsForPad(previous, true, !batch);
            grow(previous);
        }

        // restoring goes back to the seed, so neighbours overlapping a vacated footprint are stamped again
        auto overlaps = [](const TerrainPlatform& a, const TerrainPlatform& b)
        {
            const float reach = max(a.margin, 0.0f) + max(b.margin, 0.0f);
            return a.min_x - reach <= b.max_x && b.min_x - reach <= a.max_x && a.min_z - reach <= b.max_z && b.min_z - reach <= a.max_z;
        };
        vector<TerrainPlatform> neighbours;
        for (const TerrainPlatform& other : m_platforms)
        {
            for (const TerrainPlatform& previous : retired)
            {
                if (overlaps(other, previous))
                {
                    PaintPadFromSeed(other.center_x, other.center_z, other.half_x, other.half_z, other.yaw, other.height, other.margin, false);
                    neighbours.push_back(other);
                    break;
                }
            }
        }

        for (const TerrainPlatform& pad : stamped)
        {
            PaintPadFromSeed(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, pad.height, pad.margin, false);
            RememberPlatform(pad);
            RestampPropsForPad(pad, false, !batch);
            grow(pad);
            if (!batch)
            {
                SP_LOG_INFO("terrain pad of entity %llu %s, %.1f, %.1f at %.2f", static_cast<unsigned long long>(pad.entity_id), reason, pad.center_x, pad.center_z, pad.height);
            }
        }
        if (batch)
        {
            const float paint_ms = timer.GetElapsedTimeMs();
            ApplySplineCarveToProps(batch_bounds.GetMin().x, batch_bounds.GetMin().z, batch_bounds.GetMax().x, batch_bounds.GetMax().z);
            SP_LOG_INFO("%zu terrain pads %s, ground %.2f ms, plants %.2f ms", stamped.size(), reason, paint_ms, timer.GetElapsedTimeMs() - paint_ms);
        }

        FlushHeightEdits(true);
        const bool mask_recreated = UploadPropMask();

        // the refines were destroyed with the old footprints, and a neighbour's refine still shows
        // the ground the vacated pad had painted, both rebuild from the patched grid
        for (const TerrainPlatform& pad : stamped)
        {
            SyncPadRefine(pad, true);
        }
        for (const TerrainPlatform& pad : neighbours)
        {
            SyncPadRefine(pad, true);
        }

        if (mask_recreated)
        {
            PushToRenderer();
            WorldHelpers::RefreshTerrainGpuScatter(this);
        }
    }

    bool Terrain::MeasurePad(const vector<Entity*>& candidates, MeasuredPad& out)
    {
        SnapPlatformDesc desc;
        if (!find_snap_platform(candidates, true, desc, true))
        {
            return false;
        }

        // a terraced building carries a pad per level or part, stepped on purpose, growing over it
        // would flatten the steps into one, so it keeps a pad per selected part like before, a
        // single pad cut for one part of a plain building is the leftover the growth replaces
        unordered_map<uint64_t, uint32_t> pads_per_owner;
        for (const TerrainPlatform& pad : m_platforms)
        {
            pads_per_owner[pad.entity_id]++;
        }
        uint32_t pad_owners = 0;
        bool terraced       = false;
        for (Entity* floor : desc.floors)
        {
            const auto count = pads_per_owner.find(floor->GetObjectId());
            if (count != pads_per_owner.end())
            {
                pad_owners++;
                terraced = terraced || count->second > 1;
            }
        }
        terraced = terraced || pad_owners > 1;

        if (terraced && !find_snap_platform(candidates, true, desc, false))
        {
            return false;
        }

        if (desc.half_x <= 0.05f || desc.half_z <= 0.05f)
        {
            return false;
        }

        const float span = max(desc.half_x, desc.half_z) * 2.0f;
        if (span >= live_pad_span_cap(desc.half_x, desc.half_z))
        {
            return false;
        }

        float seed_min = 0.0f;
        float seed_max = 0.0f;
        if (!SampleSeedRange(desc.center_x, desc.center_z, desc.half_x, desc.half_z, desc.yaw, seed_min, seed_max))
        {
            return false;
        }

        // a building held above the ground is being carried, one sunk below it is buried on purpose
        if (!pad_within_reach(desc.height, seed_min, seed_max, desc.half_x, desc.half_z))
        {
            return false;
        }

        // the ground tucks a few centimetres under the slab, a gap below its edge reads as floating
        const float sink = min(0.04f, desc.thickness * 0.25f);

        TerrainPlatform& wanted = out.pad;
        wanted           = TerrainPlatform();
        wanted.entity_id = desc.entity_id;
        wanted.center_x  = desc.center_x;
        wanted.center_z  = desc.center_z;
        wanted.half_x    = desc.half_x;
        wanted.half_z    = desc.half_z;
        wanted.yaw       = desc.yaw;
        wanted.height    = desc.height + sink;
        wanted.margin    = pad_bank_margin(desc.margin, wanted.height, seed_min, seed_max);
        wanted.base_margin = desc.margin;
        wanted.min_x     = desc.min_x;
        wanted.min_z     = desc.min_z;
        wanted.max_x     = desc.max_x;
        wanted.max_z     = desc.max_z;

        // a terraced building's other pads are its steps, not leftovers to retire
        out.members.clear();
        if (!terraced)
        {
            for (Entity* floor : desc.floors)
            {
                out.members.push_back(floor->GetObjectId());
            }
        }

        return true;
    }

    bool Terrain::RetireClusterPads(const vector<uint64_t>& members, uint64_t keep_id)
    {
        unordered_map<uint64_t, uint32_t> pads_per_owner;
        for (const TerrainPlatform& pad : m_platforms)
        {
            pads_per_owner[pad.entity_id]++;
        }

        // owners with several pads were authored that way on purpose, leave them alone
        vector<TerrainPlatform> stale;
        for (const TerrainPlatform& pad : m_platforms)
        {
            if (pad.entity_id != keep_id && pads_per_owner[pad.entity_id] == 1 &&
                find(members.begin(), members.end(), pad.entity_id) != members.end())
            {
                stale.push_back(pad);
            }
        }

        for (const TerrainPlatform& pad : stale)
        {
            PaintPadFromSeed(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, pad.height, pad.margin, true);
            DestroyPadRefine(pad.entity_id);
            ForgetPlatform(pad.entity_id);
            RestampPropsForPad(pad, true);
            SP_LOG_INFO("retired the terrain pad of entity %llu, its building has one pad now", static_cast<unsigned long long>(pad.entity_id));
        }

        return !stale.empty();
    }

    void Terrain::ConformRequestedEntities()
    {
        vector<ConformRequest> requests;
        {
            lock_guard<mutex> lock(conform_requests_mutex);
            requests.swap(conform_requests);
        }
        if (requests.empty())
        {
            return;
        }

        unordered_map<uint64_t, uint32_t> pads_per_owner;
        for (const TerrainPlatform& pad : m_platforms)
        {
            pads_per_owner[pad.entity_id]++;
        }

        const double now = Timer::GetTimeMs();
        vector<ConformRequest> retry;
        vector<TerrainPlatform> stamped;
        vector<TerrainPlatform> retired;
        unordered_set<uint64_t> owners;
        for (const ConformRequest& request : requests)
        {
            Entity* entity = World::GetEntityById(request.entity_id);
            if (!entity || is_terrain_tile_or_water(entity) || entity->GetComponent<Terrain>())
            {
                continue;
            }

            // the selection is the live pad's, and an owner that has a pad already is followed by it
            if (find(edit_targets.begin(), edit_targets.end(), request.entity_id) != edit_targets.end() || pads_per_owner.count(request.entity_id))
            {
                continue;
            }

            MeasuredPad measured;
            if (!MeasurePad({ entity }, measured))
            {
                if (now < request.deadline_ms)
                {
                    retry.push_back(request);
                }
                continue;
            }

            const uint64_t owner = measured.pad.entity_id;
            if (pads_per_owner.count(owner) || !owners.insert(owner).second)
            {
                continue;
            }

            for (const TerrainPlatform& pad : m_platforms)
            {
                const bool queued = any_of(retired.begin(), retired.end(), [&pad](const TerrainPlatform& other) { return other.entity_id == pad.entity_id; });
                if (!queued && pad.entity_id != owner && pads_per_owner[pad.entity_id] == 1 &&
                    find(measured.members.begin(), measured.members.end(), pad.entity_id) != measured.members.end())
                {
                    retired.push_back(pad);
                }
            }
            stamped.push_back(measured.pad);
        }

        if (!retry.empty())
        {
            lock_guard<mutex> lock(conform_requests_mutex);
            conform_requests.insert(conform_requests.end(), retry.begin(), retry.end());
        }

        if (!stamped.empty())
        {
            ReplacePlatforms(retired, stamped, "conformed to the ground");
        }
    }

    void Terrain::CommitLivePad(bool punch)
    {
        SP_PROFILE_CPU();
        if (!m_live_pad_dirty && !m_live_pad_props_dirty && m_height_dirty.IsEmpty() &&
            m_physics_dirty.IsEmpty() && m_prop_mask_bake_dirty.IsEmpty()) return;
        if (m_live_pad_props_dirty) RestampPropsForPad(m_live_pad_props_previous, true);
        m_live_pad_props_dirty = false;
        if (punch)
        {
            RestampPropsForPad(m_live_pad, false);
        }

        // whatever the drag left unflushed, plus the deferred collision and mask for everything it touched
        FlushHeightEdits(true);
        const bool mask_recreated = UploadPropMask();
        CookPadRefine(m_live_pad.entity_id);
        DestroyPadOverlays();

        if (mask_recreated)
        {
            PushToRenderer();
            WorldHelpers::RefreshTerrainGpuScatter(this);
        }
        m_live_pad_dirty = false;
    }

    void Terrain::UpdateLivePads()
    {
        if (!HasHeightfield())
        {
            return;
        }

        DestroyPadOverlays();
        FollowPlatformOwners();

        if (m_positions_seed.size() != m_positions.size())
        {
            if (!m_platforms.empty())
            {
                return;
            }

            SnapshotSeed();
        }

        if (m_positions_seed.size() != m_positions.size())
        {
            return;
        }

        ConformRequestedEntities();

        vector<Entity*> selected;
        for (uint64_t id : edit_targets)
            if (Entity* entity = World::GetEntityById(id)) selected.push_back(entity);

        vector<Entity*> candidates;
        candidates.reserve(selected.size());
        for (Entity* entity : selected)
        {
            if (!entity || is_terrain_tile_or_water(entity) || entity->GetComponent<Terrain>())
            {
                continue;
            }

            candidates.push_back(entity);
        }

        if (candidates.empty())
        {
            if (m_live_pad_active)
            {
                if (platform_occupant(m_live_pad))
                {
                    CommitLivePad(true);
                }
                else
                {
                    RestoreLivePad();
                }

                SetLivePlatform(nullptr);
                m_live_track_entity = 0;
            }

            return;
        }

        Entity* track = candidates[0];
        if (m_live_pad_active &&
            m_live_track_entity == track->GetObjectId() &&
            (track->GetPosition() - m_live_track_position).LengthSquared() < 0.0001f &&
            fabsf(Quaternion::Dot(track->GetRotation(), m_live_track_rotation)) > 0.99999f &&
            (track->GetScale() - m_live_track_scale).LengthSquared() < 0.0001f)
        {
            if (m_live_pad_dirty && (Timer::GetTimeMs() - m_live_pad_changed_ms) > 250.0)
            {
                CommitLivePad(true);
            }
            return;
        }

        MeasuredPad measured;
        const bool want_pad           = MeasurePad(candidates, measured);
        const TerrainPlatform& wanted = measured.pad;
        const vector<uint64_t>& members = measured.members;

        auto remember_track = [this, track]()
        {
            m_live_track_entity   = track->GetObjectId();
            m_live_track_position = track->GetPosition();
            m_live_track_rotation = track->GetRotation();
            m_live_track_scale    = track->GetScale();
        };

        if (m_live_pad_active && want_pad && wanted.entity_id == m_live_pad.entity_id)
        {
            if (pads_match(m_live_pad, wanted))
            {
                if (m_live_pad_dirty && (Timer::GetTimeMs() - m_live_pad_changed_ms) > 250.0)
                {
                    CommitLivePad(true);
                }

                remember_track();
                return;
            }

            const TerrainPlatform previous = m_live_pad;
            PaintPadFromSeed(
                previous.center_x,
                previous.center_z,
                previous.half_x,
                previous.half_z,
                previous.yaw,
                previous.height,
                previous.margin,
                true
            );
            ForgetPlatform(previous.entity_id);
            PaintPadFromSeed(
                wanted.center_x,
                wanted.center_z,
                wanted.half_x,
                wanted.half_z,
                wanted.yaw,
                wanted.height,
                wanted.margin,
                false
            );
            RememberPlatform(wanted);
            SetLivePlatform(&wanted);
            m_live_pad_dirty      = true;
            m_live_pad_changed_ms = Timer::GetTimeMs();
            SyncLivePadVisuals(&previous, &wanted);
            remember_track();
            return;
        }

        if (m_live_pad_active && want_pad)
        {
            CommitLivePad(true);
            DestroyPadOverlays();
            SetLivePlatform(nullptr);
        }

        if (m_live_pad_active && !want_pad)
        {
            const bool still_holding = m_live_track_entity == track->GetObjectId();
            if (!still_holding)
            {
                CommitLivePad(true);
                DestroyPadOverlays();
                SetLivePlatform(nullptr);
                m_live_track_entity = 0;
                remember_track();
                return;
            }

            const TerrainPlatform previous = m_live_pad;
            PaintPadFromSeed(
                previous.center_x,
                previous.center_z,
                previous.half_x,
                previous.half_z,
                previous.yaw,
                previous.height,
                previous.margin,
                true
            );
            ForgetPlatform(previous.entity_id);
            SetLivePlatform(nullptr);
            SyncLivePadVisuals(&previous, nullptr);
            FlushHeightEdits(true);
            DestroyPadOverlays();
            m_live_pad_dirty    = false;
            m_live_track_entity = 0;
            return;
        }

        if (want_pad)
        {
            // pads an older cut left on single parts of this building would fight the one cut for all of it
            const bool retired = RetireClusterPads(members, wanted.entity_id);
            bool already_there = false;
            for (const TerrainPlatform& existing : m_platforms)
            {
                if (!retired && pads_same_place(existing, wanted) && fabsf(existing.height - wanted.height) < 0.2f)
                {
                    already_there = true;
                    break;
                }
            }

            SetLivePlatform(&wanted);
            m_live_pad_changed_ms = Timer::GetTimeMs();
            m_live_pad_dirty      = !already_there;
            if (already_there)
            {
                remember_track();
                return;
            }

            PaintPadFromSeed(
                wanted.center_x,
                wanted.center_z,
                wanted.half_x,
                wanted.half_z,
                wanted.yaw,
                wanted.height,
                wanted.margin,
                false
            );
            RememberPlatform(wanted);
            SyncLivePadVisuals(nullptr, &wanted);
            // first contact cooks collision once so the object can rest on the pad, later moves debounce it
            CommitLivePad(true);
            remember_track();
        }
    }

    bool Terrain::ApplyPlatformsToHeightfield()
    {
        if (m_platforms.empty() || !HasHeightfield())
        {
            return false;
        }

        // pads saved before the reach rule can hold the ground up to an object floating far above it
        unique_lock lock(m_platform_mutex);
        const size_t count_before = m_platforms.size();
        m_platforms.erase(
            remove_if(
                m_platforms.begin(),
                m_platforms.end(),
                [this](const TerrainPlatform& pad)
                {
                    if (PadWithinReach(pad, pad_saved_slack))
                    {
                        return false;
                    }

                    float ground_min = 0.0f;
                    float ground_max = 0.0f;
                    SampleSeedRange(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, ground_min, ground_max);
                    SP_LOG_WARNING("dropped the terrain pad of entity %llu at %.1f, %.1f, height %.1f is out of reach of the ground %.1f to %.1f",
                        static_cast<unsigned long long>(pad.entity_id), pad.center_x, pad.center_z, pad.height, ground_min, ground_max);
                    return true;
                }
            ),
            m_platforms.end()
        );
        if (m_platforms.size() != count_before)
        {
            m_platform_index_dirty = true;
            SP_LOG_INFO("dropped %zu out of reach terrain pads", count_before - m_platforms.size());
        }
        lock.unlock();

        for (TerrainPlatform& pad : m_platforms)
        {
            float ground_min = 0.0f;
            float ground_max = 0.0f;
            if (pad.half_x > 0.05f && pad.half_z > 0.05f && SampleSeedRange(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, ground_min, ground_max))
            {
                pad.margin = pad_bank_margin(pad.base_margin >= 0.0f ? pad.base_margin : pad.margin, pad.height, ground_min, ground_max);
            }
        }

        for (const TerrainPlatform& platform : m_platforms)
        {
            float center_x = platform.center_x;
            float center_z = platform.center_z;
            float half_x   = platform.half_x;
            float half_z   = platform.half_z;
            float yaw      = platform.yaw;
            const float span = max(
                half_x > 0.05f ? half_x * 2.0f : (platform.max_x - platform.min_x),
                half_z > 0.05f ? half_z * 2.0f : (platform.max_z - platform.min_z)
            );
            if (span > 1200.0f)
            {
                continue;
            }
            if (half_x <= 0.05f || half_z <= 0.05f)
            {
                center_x = (platform.min_x + platform.max_x) * 0.5f;
                center_z = (platform.min_z + platform.max_z) * 0.5f;
                half_x   = (platform.max_x - platform.min_x) * 0.5f;
                half_z   = (platform.max_z - platform.min_z) * 0.5f;
                yaw      = 0.0f;
            }

            ApplyFlattenToPositions(
                center_x,
                center_z,
                half_x,
                half_z,
                yaw,
                platform.height,
                max(platform.margin, 0.0f)
            );
        }

        // a wide bank reaches over its neighbours, every footprint is pinned back to its own height
        const TerrainGridMapping mapping = GetGridMapping();
        const float step_x = max(mapping.scale_x, 0.001f);
        const float step_z = max(mapping.scale_z, 0.001f);
        for (const TerrainPlatform& pad : m_platforms)
        {
            if (pad.half_x <= 0.05f || pad.half_z <= 0.05f)
            {
                continue;
            }

            float cx = 0.0f, cz = 0.0f, hx = 0.0f, hz = 0.0f, yaw = 0.0f, height = 0.0f;
            platform_to_local(GetEntity(), pad, cx, cz, hx, hz, yaw, height);
            float min_x = 0.0f, min_z = 0.0f, max_x = 0.0f, max_z = 0.0f;
            obb_write_aabb(cx, cz, hx, hz, yaw, min_x, min_z, max_x, max_z);
            const int32_t x0 = max(static_cast<int32_t>(floorf((min_x + mapping.offset_x) / step_x)), 0);
            const int32_t z0 = max(static_cast<int32_t>(floorf((min_z + mapping.offset_z) / step_z)), 0);
            const int32_t x1 = min(static_cast<int32_t>(ceilf((max_x + mapping.offset_x) / step_x)), static_cast<int32_t>(m_dense_width) - 1);
            const int32_t z1 = min(static_cast<int32_t>(ceilf((max_z + mapping.offset_z) / step_z)), static_cast<int32_t>(m_dense_height) - 1);
            for (int32_t z = z0; z <= z1; z++)
            {
                for (int32_t x = x0; x <= x1; x++)
                {
                    Vector3& position = m_positions[static_cast<size_t>(z) * m_dense_width + x];
                    if (obb_outside_distance(position.x, position.z, cx, cz, hx, hz, yaw) <= 0.0f)
                    {
                        position.y = height;
                    }
                }
            }
            MarkHeightsDirty(x0, z0, x1, z1);
        }

        SP_LOG_INFO("applied %zu terrain platforms", m_platforms.size());
        return true;
    }

    bool Terrain::BuildSnapPlatform(const vector<Entity*>& entities, bool require_floor)
    {
        if (!HasHeightfield())
        {
            return false;
        }

        // stand the group up first, a tilted floor makes a lying aabb and the pad follows that lie
        level_selection(entities);

        SnapPlatformDesc desc;
        if (!find_snap_platform(entities, require_floor, desc))
        {
            return false;
        }

        const float floor_bottom = desc.height;

        float terrain_max = 0.0f;
        if (!sample_terrain_max(
                this,
                desc.center_x,
                desc.center_z,
                desc.half_x,
                desc.half_z,
                desc.yaw,
                terrain_max))
        {
            SP_LOG_WARNING("the selection footprint does not overlap the terrain");
            return false;
        }

        // sit on the highest ground under the object so nothing is buried, then fill the rest of
        // the pad up to that plane
        desc.height = terrain_max;

        TerrainPlatform platform;
        platform.entity_id = desc.entity_id;
        platform.min_x     = desc.min_x;
        platform.min_z     = desc.min_z;
        platform.max_x     = desc.max_x;
        platform.max_z     = desc.max_z;
        platform.center_x  = desc.center_x;
        platform.center_z  = desc.center_z;
        platform.half_x    = desc.half_x;
        platform.half_z    = desc.half_z;
        platform.yaw       = desc.yaw;
        platform.height    = desc.height;
        platform.margin    = desc.margin;
        platform.base_margin = desc.margin;
        RememberPlatform(platform);

        const float span      = max(desc.half_x, desc.half_z) * 2.0f;
        const float clearance = min(max(span * 0.001f, 0.05f), 0.5f);

        SP_LOG_INFO(
            "snap platform: %u floors, obb %.0f x %.0f yaw %.0f, pad at %.1f, drop %.1f, ramp %.0f",
            desc.mesh_count,
            desc.half_x * 2.0f,
            desc.half_z * 2.0f,
            desc.yaw * (180.0f / 3.14159265f),
            desc.height,
            floor_bottom - (desc.height + clearance),
            desc.margin
        );

        if (!FlattenRegion(
                desc.center_x,
                desc.center_z,
                desc.half_x,
                desc.half_z,
                desc.yaw,
                desc.height,
                desc.margin))
        {
            return false;
        }

        // RebuildSurface used to rebuild every committed refine, now only this pad gets one
        SyncPadRefine(platform, true);
        translate_floor_cluster(desc.floors, entities, (desc.height + clearance) - floor_bottom);
        return true;
    }
}
