/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========================
#include "pch.h"
#include "../profiling/world_work.h"
#include "commands/command_stack.h"
#include <unordered_set>
#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif
#include "world.h"
#include "render_spatial_index.h"
#include "collision_grid.h"
#include "../commands/console/console_commands.h"
#include "terrain/terrain_system.h"
#include "play_session.h"
#include "world_preparation.h"
#include "world_resources.h"
#include "project_health.h"
#include "project_references.h"
#include "resource/project_paths.h"
#include "entity.h"
#include "prefab.h"
#include "world_helpers.h"
#include "environment/weather.h"
#include "../geometry/generated_cache.h"
#include "../rendering/resources/geometry_buffer.h"
#include "../rendering/render_thread.h"
#include "../profiling/profiler.h"
#include "../core/progress_tracker.h"
#include "../core/thread_pool.h"
#include "../core/event.h"
#include "components/render.h"
#include "components/camera.h"
#include "components/spline.h"
#include "components/light.h"
#include "components/audio_source.h"
#include "components/volume.h"
#include "components/particle_system.h"
#include "components/terrain.h"
#include "components/text3d.h"
#include "components/animator.h"
#include "components/ragdoll.h"
#include "components/race_driver.h"
#include "../resource/resource_cache.h"
#include "../resource/import/model_importer.h"
#include "../car/car_presets.h"
#include "../rhi/texture.h"
#include "../rendering/materials/material.h"
#include "../rendering/renderer.h"
#include "components/physics.h"
#include "components/navigation.h"
#include "components/script.h"
#include "../physics/physics_world.h"
#include "../input/input.h"
#include "../core/timer.h"
#include "../core/window.h"
#include "../rhi/compiler.h"
#include "../memory/allocator.h"
#include "../memory/gpu_memory.h"
#include "../rhi/device.h"
#include "../geometry/mesh.h"
#include "../scripting/scripting.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <memory_resource>
#include <sstream>
#include <thread>
SP_WARNINGS_OFF
#include "../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//====================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
    #if defined(__EMSCRIPTEN__)
        // the page hosting the browser build draws its loading screen from this
        namespace web_progress
        {
            string world_path;        // set once the requested world is ready, the startup world has none
            bool announced          = false;
            uint32_t settled_frames = 0;
            string last_key;

            // scripts spawn meshes, textures decode and compress and pipelines compile after the world reports ready,
            // the page is only told once all of that has stayed quiet for a second of frames
            constexpr uint32_t settle_frames = 60;

            void report(const string& step, const float fraction)
            {
                const string key = step + "|" + to_string(static_cast<int>(fraction * 100.0f));
                if (key == last_key)
                    return;
                last_key = key;

                EM_ASM({ if (window.spartan_progress) window.spartan_progress(UTF8ToString($0), $1); }, step.c_str(), fraction);
            }

            void tick()
            {
                if (announced)
                    return;

                const ProgressDisplay display     = ProgressTracker::GetDisplay();
                const uint32_t pipelines_pending = RHI_Device::GetPipelineCompilingCount();
                if (display.count > 0)
                {
                    const ProgressSnapshot& task = display.tasks[0];
                    report(task.step.empty() ? task.title : task.step, task.fraction);
                }
                else if (pipelines_pending > 0)
                {
                    // the count grows as new passes ask for pipelines, so the bar follows the largest backlog seen
                    static uint32_t pipelines_peak = 0;
                    pipelines_peak = max(pipelines_peak, pipelines_pending);
                    report("Compiling pipelines (" + to_string(pipelines_pending) + " left)", 1.0f - static_cast<float>(pipelines_pending) / static_cast<float>(pipelines_peak));
                }
                else if (!world_path.empty())
                {
                    report("Preparing the first frames", static_cast<float>(settled_frames) / static_cast<float>(settle_frames));
                }

                if (world_path.empty())
                    return;

                const bool busy = display.active_count > 0 || pipelines_pending > 0 || World::IsLoadingFromFile() || World::IsPreparing() || World::IsPlayBooting();
                settled_frames  = busy ? 0 : settled_frames + 1;
                if (settled_frames < settle_frames)
                    return;

                announced = true;
                EM_ASM({ if (window.spartan_world_ready) window.spartan_world_ready(UTF8ToString($0)); }, world_path.c_str());
            }
        }
    #endif

        void log_cpu_memory(const char* label)
        {
            constexpr double mb = 1024.0 * 1024.0;
            uint64_t mesh_bytes    = 0;
            uint64_t texture_bytes = 0;
            uint32_t mesh_count    = 0;
            vector<pair<uint64_t, string>> largest_meshes;
            for (const shared_ptr<IResource>& resource : ResourceCache::GetResourcesSnapshot())
            {
                if (resource->GetResourceType() == ResourceType::Mesh)
                {
                    const Mesh* mesh     = static_cast<const Mesh*>(resource.get());
                    const uint64_t bytes = mesh->GetCpuBytes();
                    mesh_bytes += bytes;
                    mesh_count++;
                    largest_meshes.emplace_back(bytes, mesh->GetObjectName());
                }
                else if (resource->GetResourceType() == ResourceType::Texture)
                {
                    texture_bytes += static_cast<const RHI_Texture*>(resource.get())->GetCpuBytes();
                }
            }
            sort(largest_meshes.begin(), largest_meshes.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

            SP_LOG_INFO("Cpu memory (%s): heap %.0f MB (peak %.0f MB), working set %.0f MB, meshes %.0f MB (%u), geometry mirror %.0f MB, texture data %.0f MB",
                label,
                Allocator::GetMemoryAllocatedMb(),
                Allocator::GetMemoryAllocatedPeakMb(),
                Allocator::GetMemoryProcessUsedMb(),
                mesh_bytes / mb,
                mesh_count,
                GeometryBuffer::GetCpuBytes() / mb,
                texture_bytes / mb);
            for (size_t i = 0; i < largest_meshes.size() && i < 8; i++)
            {
                SP_LOG_INFO("Cpu memory (%s):   mesh %s %.1f MB", label, largest_meshes[i].second.c_str(), largest_meshes[i].first / mb);
            }
            Allocator::LogLargestAllocationSites(label, 40);

            vector<GpuMemoryBlock> blocks;
            GpuMemory::GetBlocks(blocks);
            uint64_t kind_bytes[static_cast<size_t>(GpuMemoryKind::Count)] = {};
            unordered_map<string, uint64_t> name_bytes;
            unordered_map<uint64_t, uint64_t> heap_bytes;
            for (const GpuMemoryBlock& block : blocks)
            {
                kind_bytes[static_cast<size_t>(block.kind)] += block.size;
                name_bytes[block.name[0] ? block.name : "(unnamed)"] += block.size;
                heap_bytes[block.heap_id] = max(heap_bytes[block.heap_id], block.heap_size);
            }
            uint64_t committed = 0;
            for (const auto& [heap, bytes] : heap_bytes)
            {
                committed += bytes;
            }
            SP_LOG_INFO("Gpu memory (%s): device local %.0f MB, tracked %.0f MB in %zu allocations, %zu heaps committing %.0f MB", label, static_cast<double>(RHI_Device::MemoryGetAllocatedMb()), GpuMemory::GetAllocatedBytes() / mb, blocks.size(), heap_bytes.size(), committed / mb);
            {
                struct heap_use
                {
                    uint64_t used  = 0;
                    uint32_t count = 0;
                    string largest;
                    uint64_t largest_size = 0;
                };
                unordered_map<uint64_t, heap_use> heap_uses;
                for (const GpuMemoryBlock& block : blocks)
                {
                    heap_use& use = heap_uses[block.heap_id];
                    use.used += block.size;
                    use.count++;
                    if (block.size > use.largest_size)
                    {
                        use.largest_size = block.size;
                        use.largest      = block.name;
                    }
                }
                vector<pair<uint64_t, uint64_t>> slack;
                for (const auto& [heap, use] : heap_uses)
                {
                    slack.emplace_back(heap_bytes[heap] - min(heap_bytes[heap], use.used), heap);
                }
                sort(slack.begin(), slack.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                for (size_t i = 0; i < slack.size() && i < 12 && slack[i].first > 0; i++)
                {
                    const heap_use& use = heap_uses[slack[i].second];
                    SP_LOG_INFO("Gpu memory (%s):   heap %.0f MB, used %.1f MB by %u allocations (largest %s %.1f MB)", label, heap_bytes[slack[i].second] / mb, use.used / mb, use.count, use.largest.c_str(), use.largest_size / mb);
                }
            }
            for (size_t kind = 0; kind < static_cast<size_t>(GpuMemoryKind::Count); kind++)
            {
                if (kind_bytes[kind] > 0)
                {
                    SP_LOG_INFO("Gpu memory (%s):   %s %.0f MB", label, GpuMemory::GetKindName(static_cast<GpuMemoryKind>(kind)), kind_bytes[kind] / mb);
                }
            }
            vector<pair<uint64_t, string>> largest_names;
            for (const auto& [name, bytes] : name_bytes)
            {
                largest_names.emplace_back(bytes, name);
            }
            sort(largest_names.begin(), largest_names.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            for (size_t i = 0; i < largest_names.size() && i < 30; i++)
            {
                SP_LOG_INFO("Gpu memory (%s):   %8.1f MB %s", label, largest_names[i].first / mb, largest_names[i].second.c_str());
            }
            vector<const GpuMemoryBlock*> textures;
            for (const GpuMemoryBlock& block : blocks)
            {
                if (block.kind == GpuMemoryKind::Texture)
                {
                    textures.push_back(&block);
                }
            }
            sort(textures.begin(), textures.end(), [](const GpuMemoryBlock* a, const GpuMemoryBlock* b) { return a->size > b->size; });
            for (size_t i = 0; i < textures.size() && i < 25; i++)
            {
                const GpuMemoryBlock& block = *textures[i];
                SP_LOG_INFO("Gpu memory (%s):   texture %6.1f MB %ux%ux%u mips %u %s %s %s", label, block.size / mb, block.width, block.height, block.depth, block.mip_count, block.format, block.name, block.path);
            }
        }

        ProgressTask world_progress;
        WorldWorkCounters work_counters;
        vector<Entity*> entities;
        // Cache only recent queries. Wildlife activity tags change while driving,
        // but do not affect e.g. an unrelated map marker prefix.
        struct TagQuery
        {
            string tag;
            bool prefix = false;
            bool valid = false;
            vector<Entity*> matches;

            bool Accepts(const string& value) const { return prefix ? value.starts_with(tag) : value == tag; }
        };
        array<TagQuery, 8> tag_queries;
        size_t next_tag_query = 0;
        mutex tag_query_mutex;
        atomic<bool> have_tag_queries = false;
        atomic<uint64_t> tree_tag_revision{1};
        atomic<uint64_t> authored_revision{1};

        // every publication and removal passes through here
        void invalidate_entity_tags(const Entity* entity)
        {
            if (!entity->IsTransient()) authored_revision.fetch_add(1, memory_order_relaxed);
            for (const auto& tag : entity->GetTags()) World::NotifyTagChanged(tag);
        }

        bool memory_steady_log_pending = false;
        uint32_t meshes_released = 0;

        uint32_t release_uploaded_cpu_geometry(size_t first, size_t end)
        {
            uint32_t released = 0;
            for (size_t i = first; i < end; ++i)
            {
                Entity* entity = entities[i];
                Render* render = entity ? entity->GetComponent<Render>() : nullptr;
                Mesh* mesh     = render ? render->GetMesh() : nullptr;
                if (mesh && mesh->ReleaseCpuGeometry())
                {
                    released++;
                }
            }
            return released;
        }

        void log_geometry_release(uint32_t released)
        {
            if (released > 0)
            {
                SP_LOG_INFO("Released cpu geometry of %u uploaded meshes, %u restores so far", released, Mesh::GetCpuGeometryRestoreCount());
            }
        }

        void log_gpu_geometry(const char* label)
        {
            struct group_totals
            {
                uint64_t vertices     = 0;
                uint64_t indices      = 0;
                uint64_t lod0_indices = 0;
                uint32_t meshes       = 0;
                uint32_t entities     = 0;
            };
            unordered_map<const Mesh*, string> mesh_groups;
            unordered_map<string, group_totals> groups;
            for (Entity* entity : entities)
            {
                Render* render = entity ? entity->GetComponent<Render>() : nullptr;
                Mesh* mesh     = render ? render->GetMesh() : nullptr;
                if (!mesh)
                {
                    continue;
                }
                auto found = mesh_groups.find(mesh);
                if (found == mesh_groups.end())
                {
                    string name = mesh->GetObjectName();
                    while (!name.empty() && (isdigit(static_cast<unsigned char>(name.back())) || name.back() == '_'))
                    {
                        name.pop_back();
                    }
                    found = mesh_groups.emplace(mesh, name).first;
                    group_totals& totals = groups[name];
                    totals.vertices += mesh->GetVertexCount();
                    totals.indices  += mesh->GetIndexCount();
                    totals.meshes++;
                    for (uint32_t i = 0; i < mesh->GetSubMeshCount(); i++)
                    {
                        const SubMesh& sub_mesh = mesh->GetSubMesh(i);
                        totals.lod0_indices += sub_mesh.root.index_count == 0 ? 0 : sub_mesh.root.index_count;
                    }
                }
                groups[found->second].entities++;
            }
            vector<pair<uint64_t, string>> largest;
            for (const auto& [name, totals] : groups)
            {
                largest.emplace_back(totals.vertices * sizeof(RHI_Vertex_PosTexNorTan) + totals.indices * sizeof(uint32_t), name);
            }
            sort(largest.begin(), largest.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            for (size_t i = 0; i < largest.size() && i < 30; i++)
            {
                const group_totals& totals = groups[largest[i].second];
                SP_LOG_INFO("Gpu geometry (%s): %8.1f MB %s, %u meshes, %u entities, %llu vertices, %llu indices (lod0 %llu)", label, largest[i].first / (1024.0 * 1024.0), largest[i].second.c_str(), totals.meshes, totals.entities, totals.vertices, totals.indices, totals.lod0_indices);
            }
        }
        TConsoleVar<int32_t> cvar_spatial_render("world.spatial_render", 1, "Persistent render BVH: 0 reference traversal, 1 spatial, 2 validate visibility");
        CollisionGrid collision_grid;
        mutex collision_dirty_mutex;
        // Reuse the small hash nodes across queries. Each queue owns its pool
        // so workers can enqueue changes while the world processes a batch.
        struct CollisionQueue
        {
            pmr::unsynchronized_pool_resource pool{pmr::pool_options{1024, 128}};
            pmr::unordered_set<Entity*> entities{&pool};
        };
        auto collision_dirty = make_unique<CollisionQueue>();
        auto collision_work  = make_unique<CollisionQueue>();
        auto collision_retry = make_unique<CollisionQueue>();
        struct CollisionInterestCache
        {
            Vector3 position = Vector3::Zero;
            float radius     = 0.0f;
            BoundingBox region;
        };
        unordered_map<const void*, CollisionInterestCache> previous_collision_regions;
        uint64_t collision_revision = 0;
        Vector3 collision_position;
        bool collision_had_camera = false;
        bool tracking_controller = false;

        void update_controller_interest(bool playing);

        // Reads baked collision well before the camera needs it. The box leads the camera,
        // so a fast flight gets the same warning time as a slow walk.
        void prefetch_collision(const Vector3& position)
        {
            constexpr float radius     = 400.0f;
            constexpr float step       = 25.0f;
            constexpr float lead_limit = 600.0f;
            constexpr float lead_time  = 2.0f;
            static Vector3 last_position;
            static Vector3 query_position;
            static bool had_position = false;
            const float dt           = static_cast<float>(Timer::GetDeltaTimeSec());
            Vector3 lead             = had_position && dt > 0.0f ? (position - last_position) * (lead_time / dt) : Vector3::Zero;
            last_position            = position;
            // a teleport is not a speed
            if (!lead.IsFinite() || lead.LengthSquared() > 4000.0f * 4000.0f) lead = Vector3::Zero;
            if (const float length = lead.Length(); length > lead_limit) lead = lead * (lead_limit / length);
            const Vector3 centre = position + lead;
            if (had_position && Vector3::DistanceSquared(centre, query_position) < step * step) return;
            had_position   = true;
            query_position = centre;

            SP_PROFILE_CPU_START("collision_prefetch");
            static CollisionQueue found;
            static vector<BoundingBox> queries;
            found.entities.clear();
            queries.clear();
            const Vector3 extent(radius);
            queries.emplace_back(centre - extent, centre + extent);
            collision_grid.Query(queries, found.entities);
            for (Entity* entity : found.entities)
            {
                if (!collision_grid.Contains(entity) || !entity->GetActive()) continue;
                if (Physics* physics = entity->GetComponent<Physics>()) physics->PrefetchCollision();
            }
            SP_PROFILE_CPU_END();
        }

        // Only the owner thread touches the grid. Worker notifications contain
        // pointer identities only and are checked against live membership first.
        void update_collision_streaming()
        {
            if (ProgressTracker::IsLoading()) return;
            SP_PROFILE_CPU_START("world_collision_streaming");
            collision_work->entities.clear();
            {
                lock_guard lock(collision_dirty_mutex);
                collision_work.swap(collision_dirty);
            }
            auto& work = collision_work->entities;
            auto& retry = collision_retry->entities;
            for (Entity* entity : work)
            {
                if (!collision_grid.Contains(entity)) continue;
                if (Render* render = entity->GetComponent<Render>())
                {
                    render->UpdateAabb();
                    collision_grid.Update(entity, render->GetBoundingBox());
                }
            }
            if (!retry.empty())
            {
                // Nodes cannot be transferred between different pools.
                work.insert(retry.begin(), retry.end());
                retry.clear();
            }
            Camera* camera = World::GetCamera();
            const Vector3 position = camera ? camera->GetEntity()->GetPosition() : Vector3::Zero;
            const bool playing = Engine::IsFlagSet(EngineMode::Playing);
            if (camera) prefetch_collision(position);
            update_controller_interest(playing);
            const uint64_t revision = PhysicsWorld::GetCollisionInterestRevision();
            // Play and Stop leave the same static actors in the same grid.
            // The controller interest, edits, teleports and retry list already
            // invalidate their affected regions on either transition.
            const bool state_changed = collision_had_camera != bool(camera);
            // Deactivation already has a wide hysteresis margin over activation; only re-query the spatial grid once the camera moves >= 2 m.
            const bool camera_moved = camera && (!collision_had_camera || Vector3::DistanceSquared(collision_position, position) >= 4.0f);
            const bool revision_changed = revision != collision_revision || collision_had_camera != bool(camera);
            if (!state_changed && !camera_moved && !revision_changed && work.empty())
            {
                SP_PROFILE_CPU_END();
                return;
            }
            static vector<BoundingBox> collision_queries;
            collision_queries.clear();
            // Query both ends of a move. A teleport never visits the cells in between.
            if (camera_moved)
            {
                const Vector3 extent(Physics::deactivation_distance);
                if (collision_had_camera)
                    collision_queries.emplace_back(collision_position - extent, collision_position + extent);
                collision_queries.emplace_back(position - extent, position + extent);
            }
            if (revision_changed)
            {
                static unordered_map<const void*, CollisionInterestCache> regions;
                regions.clear();
                if (camera)
                {
                    for (const auto& interest : PhysicsWorld::GetCollisionInterests())
                    {
                        const auto old = previous_collision_regions.find(interest.owner);
                        const bool moved_enough = old == previous_collision_regions.end() ||
                            Vector3::DistanceSquared(old->second.position, interest.position) >= 4.0f ||
                            fabsf(old->second.radius - interest.radius) > 0.25f;
                        if (moved_enough)
                        {
                            const Vector3 extent(interest.radius + Physics::deactivation_distance - Physics::activation_distance);
                            const BoundingBox region(interest.position - extent, interest.position + extent);
                            regions.emplace(interest.owner, CollisionInterestCache{ interest.position, interest.radius, region });
                            if (old != previous_collision_regions.end()) collision_queries.push_back(old->second.region);
                            collision_queries.push_back(region);
                        }
                        else
                        {
                            regions.emplace(interest.owner, old->second);
                        }
                    }
                }
                for (const auto& [owner, cached] : previous_collision_regions)
                    if (!regions.contains(owner)) collision_queries.push_back(cached.region);
                previous_collision_regions.swap(regions);
                collision_revision = revision;
            }
            if (state_changed)
                collision_grid.All(work);
            else if (!collision_queries.empty())
                collision_grid.Query(collision_queries, work);
            collision_had_camera = camera != nullptr;
            // Measure cumulative motion since the last camera query. Dirty
            // entities, cook retries and moving AI can generate work every
            // frame even as the player descends through the activation radius.
            if (camera_moved || state_changed)
                collision_position = position;
            CountWorldWork(WorldWork::physics_streaming_candidates, work.size());
            for (Entity* entity : work)
            {
                if (!collision_grid.Contains(entity) || !entity->GetActive() || !entity->GetComponent<Render>()) continue;
                Physics* physics = entity->GetComponent<Physics>();
                if (!physics || !physics->StreamsCollision()) continue;
                // Custom bodies own a per-frame update in the ordered pre-tick.
                if (physics->GetBodyType() != BodyType::Custom)
                {
                    if (!playing || physics->NeedsRunningPreTick()) physics->PreTick();
                }
                physics->Tick();
                if (physics->GetBodyType() != BodyType::Custom && physics->NeedsStreamingRetry())
                {
                    retry.insert(entity);
                }
            }
            SP_PROFILE_CPU_END();
        }

        RenderSpatialIndex render_spatial_index;
        bool render_spatial_rebuild = true;
        bool terrain_spatial_update = false;
        vector<size_t> terrain_spatial_erasures;
        mutex render_bounds_mutex;
        vector<Render*> render_bounds_pending;
        vector<const RenderSceneData*> render_candidates;
        vector<const RenderSceneData*> render_previous_candidates;
        uint64_t work_counter_tick = 0;
        unordered_map<uint64_t, Entity*> entities_by_id; // published entities, guarded by entity_access_mutex
        // Cached views borrow entities owned by the world. Keep invalidation and
        // removal together so no view can retain a destroyed entity.
        struct EntityViews
        {
            vector<Entity*> lights, render, ragdolls, race_drivers, logic, icons, particles, volumes, terrains, ambient;
            vector<Entity::PreTickGate*> pretick;
            vector<const RenderSceneData*> render_data;
            vector<uint64_t> render_ids;
            vector<Entity*> render_followups;
            atomic<bool> render_dirty{true};

            void Clear()
            {
                for (auto* list : {&lights, &render, &ragdolls, &race_drivers, &logic, &icons, &particles, &volumes, &terrains, &ambient})
                    list->clear();
                pretick.clear();
                render_data.clear();
                render_ids.clear();
                render_followups.clear();
                render_dirty.store(true, memory_order_relaxed);
            }

            template<typename Removed>
            void RemoveIf(Removed removed)
            {
                for (auto* list : {&lights, &ragdolls, &race_drivers, &logic, &icons, &particles, &volumes, &terrains, &ambient})
                    erase_if(*list, removed);
                erase_if(pretick, [&](const Entity::PreTickGate* gate) { return removed(gate->entity); });
                // A resolve may already have excluded the queued removal.
                if (erase_if(render, removed))
                    render_dirty.store(true, memory_order_relaxed);
            }
        } views;
        string file_path;
        string world_name; // cached to avoid per-frame allocation
        string project_title;
        string world_description;
        GeometryBuffer::Capacity geometry_reserve = {};
        constexpr array<const char*, 6> geometry_streams = {"vertices", "indices", "meshlets", "meshlet_vertices", "micro_indices", "instances"};
        WorldCallbacks callbacks;
        mutex resource_cleanup_mutex;
        vector<string> last_resource_cleanup;
        vector<string> last_resource_cleanup_failures;
        // mcp ai blockout cache (cache/mcp/blockout), empty means none registered
        string generated_resource_directory;
        // curated asset library cache (cache/mcp/library)
        string library_resource_directory;
        // world-scoped console variables: overridden on load and restored on ClearScene/Shutdown so presets never leak across worlds or into spartan.xml
        mutex world_cvar_mutex;
        vector<string> world_console_variables;
        vector<pair<string, string>> world_console_variable_restore;

        GpuMemoryBudget read_vram_budget(const pugi::xml_node& root)
        {
            return {root.attribute("vram_budget_mib").as_uint(), root.attribute("vram_budget_below_mib").as_uint()};
        }

        void restore_world_console_variables()
        {
            vector<pair<string, string>> to_restore;
            {
                lock_guard lock(world_cvar_mutex);
                to_restore.swap(world_console_variable_restore);
                world_console_variables.clear();
            }

            // restore in reverse order in case any cvar callback depends on another
            for (auto it = to_restore.rbegin(); it != to_restore.rend(); ++it)
            {
                ConsoleRegistry::Get().SetValueFromString(it->first, it->second);
            }
        }
        mutex entity_access_mutex;
        // entities created by workers but not yet drained into the live entities vector, the main thread drains this every tick
        // worker model imports enter this queue only when their EntityBatch is complete
        vector<Entity*> entities_pending;
        thread_local World::EntityBatch* entity_batch = nullptr;
        thread_local uint32_t runtime_scopes = 0;
        set<uint64_t> pending_remove;
        uint32_t audio_source_count = 0;
        atomic<bool> resolve = false;
        // Only the owner thread, after the render tick, can publish terrain
        // changes without rebuilding unrelated component views.
        thread_local bool streaming_detail = false;
        thread_local bool attaching_view_component = false;
        thread_local bool attaching_detail_collision = false;
        thread_local bool collect_tick_edits = false;
        vector<uint64_t> emitter_additions;
        struct PhysicsEdit { uint64_t id; bool streaming_only; };
        vector<PhysicsEdit> physics_edits;
        vector<uint64_t> detail_collisions;
        vector<uint64_t> detail_additions;
        vector<uint64_t> detail_removals;

        bool needs_pretick(Entity* entity, Physics* physics, bool streamed)
        {
            return (physics && (!streamed || physics->GetBodyType() == BodyType::Custom)) ||
                entity->GetComponent<Script>() || entity->GetComponent<Ragdoll>();
        }

        enum class WorldIoState : uint8_t { Idle, Saving, Loading, Preparing, Warming };
        struct WorldIoOperation
        {
            atomic<WorldIoState> state = WorldIoState::Idle;
            atomic<bool> defer_scripts = false;
            atomic<bool> ready_for_commit = false;
            mutex script_mutex;
            vector<pair<int, function<void()>>> scripts;
            shared_ptr<pugi::xml_document> document;
            bool notify_loaded = false;
            bool restore_edit_mode = false;
            string pending_path;
            bool pending_new = false;
            ProgressTask pending_progress;
            uint64_t pending_frame = 0;
            Stopwatch load_timer;
            Stopwatch warmup_timer;
            WorldPreparation preparation;
            uint64_t geometry_upload_bytes = 0;
            uint32_t settled_frames = 0;
        };
        WorldIoOperation io;
        BoundingBox bounding_box    = BoundingBox::Unit;
        Entity* camera              = nullptr;
        Entity* camera_override     = nullptr; // set by the sequencer or gameplay, takes precedence over the default camera
        float camera_focus_distance = 0.0f;
        float camera_exposure_bias = 0.0f;
        Entity* light               = nullptr;

        // The default camera belongs to the player capsule. A menu or
        // cinematic can take the view kilometres away while gravity continues.
        void update_controller_interest(bool playing)
        {
            Entity* body = playing && camera && camera->GetActive() ? camera->GetParent() : nullptr;
            Physics* physics = body ? body->GetComponent<Physics>() : nullptr;
            if (physics && physics->GetBodyType() == BodyType::Controller && physics->IsEnabled())
            {
                PhysicsWorld::SetCollisionInterest(&tracking_controller, body->GetPosition(), Physics::activation_distance);
                tracking_controller = true;
            }
            else if (tracking_controller)
            {
                PhysicsWorld::RemoveCollisionInterest(&tracking_controller);
                tracking_controller = false;
            }
        }

        struct SaveStateReset
        {
            ~SaveStateReset()
            {
                io.state.store(
                    WorldIoState::Idle,
                    memory_order_release
                );
            }
        };

        // prefer the player flycam (camera under a controller body) over cinematic sequence cameras
        Entity* pick_default_camera(Entity* current, Entity* candidate)
        {
            if (!candidate || !candidate->GetComponent<Camera>())
            {
                return current;
            }

            auto is_player_camera = [](Entity* entity) -> bool
            {
                Entity* parent = entity->GetParent();
                if (!parent)
                {
                    return false;
                }

                Physics* physics = parent->GetComponent<Physics>();
                return physics && physics->GetBodyType() == BodyType::Controller;
            };

            if (!current)
            {
                return candidate;
            }

            if (!is_player_camera(current) && is_player_camera(candidate))
            {
                return candidate;
            }

            return current;
        }

        void untrack_entity(Entity* entity, bool remove_from_lists = true)
        {
            if (!entity)
            {
                return;
            }

            invalidate_entity_tags(entity);
            collision_grid.Remove(entity);
            collision_retry->entities.erase(entity);
            entities_by_id.erase(entity->GetObjectId());

            if (entity == camera)
            {
                camera = nullptr;
            }
            if (entity == camera_override)
            {
                camera_override = nullptr;
            }
            if (entity == light)
            {
                light = nullptr;
            }

            if (remove_from_lists)
            {
                views.RemoveIf([entity](Entity* item) { return item == entity; });
                erase(entities_pending, entity);
            }
        }

        PlaySession play;

        void compute_bounding_box()
        {
            bounding_box = BoundingBox::Unit;

            for (Entity* entity : entities)
            {
                if (entity->GetActive())
                {
                    if (Render* render = entity->GetComponent<Render>())
                    {
                        bounding_box.Merge(render->GetBoundingBox());
                    }
                }
            }
        }

        // a project with a shared asset library keeps new assets there, they are referenced in place and never pruned
        string content_directory_of(const string& resource_directory)
        {
            const string library = resource_directory + "library/";
            return FileSystem::IsDirectory(library + "materials") ? library : resource_directory;
        }

        string world_file_path_to_resource_directory(const string& world_file_path, bool log_directory = true)
        {
            const string world_name = FileSystem::GetFileNameWithoutExtensionFromFilePath(world_file_path);
            if (world_name.empty() || world_name == "." || world_name == "..") return {};
            const string result = project_paths::resources(world_name);

            if (log_directory)
                SP_LOG_INFO("World resource directory: %s (from world: %s)", result.c_str(), world_file_path.c_str());
            return result;
        }

        bool path_is_within(
            const string& path,
            const string& directory
        )
        {
            // Generated resources may not have a file yet. They belong to no directory.
            if (path.empty() || directory.empty())
            {
                return false;
            }

            filesystem::path normalized_path =
                filesystem::absolute(path).lexically_normal();
            filesystem::path normalized_directory =
                filesystem::absolute(directory).lexically_normal();

            // Directory names commonly end in a separator, which produces an empty
            // final component and would otherwise reject every file inside them.
            if (normalized_directory.filename().empty() && normalized_directory.has_relative_path())
            {
                normalized_directory = normalized_directory.parent_path();
            }

            auto path_it = normalized_path.begin();
            auto directory_it = normalized_directory.begin();
            for (
                ;
                directory_it != normalized_directory.end();
                ++directory_it, ++path_it
            )
            {
                if (path_it == normalized_path.end())
                {
                    return false;
                }

                string path_part = path_it->string();
                string directory_part = directory_it->string();
                transform(
                    path_part.begin(),
                    path_part.end(),
                    path_part.begin(),
                    [](unsigned char character)
                    {
                        return static_cast<char>(
                            tolower(character)
                        );
                    }
                );
                transform(
                    directory_part.begin(),
                    directory_part.end(),
                    directory_part.begin(),
                    [](unsigned char character)
                    {
                        return static_cast<char>(
                            tolower(character)
                        );
                    }
                );
                if (path_part != directory_part)
                {
                    return false;
                }
            }

            return true;
        }

        // the part of a path below a directory it is within, with forward slashes, empty when it is outside
        string path_below(
            const string& path,
            const string& directory
        )
        {
            if (!path_is_within(path, directory))
            {
                return "";
            }

            const filesystem::path normalized_path = filesystem::absolute(path).lexically_normal();
            filesystem::path normalized_directory  = filesystem::absolute(directory).lexically_normal();
            if (normalized_directory.filename().empty() && normalized_directory.has_relative_path())
            {
                normalized_directory = normalized_directory.parent_path();
            }

            auto path_it = normalized_path.begin();
            for (auto directory_it = normalized_directory.begin(); directory_it != normalized_directory.end(); ++directory_it)
            {
                ++path_it;
            }

            filesystem::path below;
            for (; path_it != normalized_path.end(); ++path_it)
            {
                below /= *path_it;
            }
            return below.generic_string();
        }



    }

    void World::ProcessPendingRemovals()
    {
        vector<Entity*> removed;
        unique_lock<mutex> lock(entity_access_mutex);

        if (pending_remove.empty())
        {
            return;
        }

        // wait for any in-flight render frame before freeing entity memory
        lock.unlock();
        RenderThread::WaitForIdle();
        lock.lock();
        if (pending_remove.empty())
        {
            return;
        }

        // Undo can remove an entity before the next frame publishes it. Move only
        // those doomed additions into the removal pass; otherwise clearing the
        // removal queue would let them appear later and survive their own undo.
        for (auto it = entities_pending.begin(); it != entities_pending.end(); )
        {
            Entity* entity = *it;
            if (entity && pending_remove.count(entity->GetObjectId()))
            {
                entities.push_back(entity);
                invalidate_entity_tags(entity);
                entities_by_id[entity->GetObjectId()] = entity;
                it = entities_pending.erase(it);
            }
            else
            {
                ++it;
            }
        }

        // Also covers removals queued in edit mode before the play queue existed.
        play.CancelStarts(pending_remove);

        // Streaming usually removes just a few chunks. Search the contiguous pointer
        // array instead of fetching every entity's id, preserving publication order.
        vector<size_t> indices;
        auto collect_removed = [&]()
        {
            indices.clear();
            removed.clear();
            if (pending_remove.size() <= 8)
            {
                for (uint64_t id : pending_remove)
                {
                    auto found = entities_by_id.find(id);
                    if (found == entities_by_id.end() || found->second->GetObjectId() != id)
                        break;
                    auto it = find(entities.begin(), entities.end(), found->second);
                    if (it == entities.end())
                        break;
                    indices.push_back(it - entities.begin());
                }
            }
            if (indices.size() == pending_remove.size())
            {
                sort(indices.begin(), indices.end());
            }
            else
            {
                indices.clear();
                for (size_t i = 0; i < entities.size(); ++i)
                    if (entities[i] && pending_remove.count(entities[i]->GetObjectId()))
                        indices.push_back(i);
            }
            for (size_t index : indices)
                removed.push_back(entities[index]);
        };
        collect_removed();

        if (play.IsActive() && any_of(removed.begin(), removed.end(), [](Entity* e) { return !e->IsTransient(); }))
        {
            const set<uint64_t> doomed_ids = pending_remove;
            lock.unlock();
            play.CaptureDeletedAuthored(removed, doomed_ids);
            lock.lock();
            collect_removed();
        }

        // Unlink while all the parents and children are still alive.
        for (Entity* entity : removed)
        {
            if (Entity* parent = entity->GetParent())
            {
                if (pending_remove.count(parent->GetObjectId()) == 0)
                {
                    parent->RemoveChild(entity, false);
                }
            }

            const vector<Entity*> children = entity->GetChildren();
            for (Entity* child : children)
            {
                if (!child)
                {
                    continue;
                }

                if (pending_remove.count(child->GetObjectId()) == 0)
                {
                    child->ClearParent();
                }
            }
        }

        // Play can remove an entire population at once. Compact each borrowed
        // view once instead of scanning all island renders for every actor.
        const bool batch = removed.size() > 8;
        if (batch)
        {
            const unordered_set<Entity*> doomed(removed.begin(), removed.end());
            auto removed_entity = [&](Entity* entity) { return doomed.contains(entity); };
            views.RemoveIf(removed_entity);
            erase_if(entities_pending, removed_entity);
        }
        bool reset_scene = false;
        for (Entity* entity : removed)
        {
            untrack_entity(entity, !batch);
            // Streamed detail chunks share their terrain's material.
            reset_scene |= !entity->IsTransient() || !entity->GetObjectName().starts_with("terrain_detail_") || entity->GetComponent<Light>();
        }
        if (reset_scene)
        {
            Renderer::ResetSceneChanges();
            resolve = true;
        }
        else if (!removed.empty())
            Renderer::InvalidateMaterialList();

        // Close each gap once, moving only the surviving ranges.
        for (size_t i = 0; i < indices.size(); ++i)
        {
            const size_t end = i + 1 < indices.size() ? indices[i + 1] : entities.size();
            std::move(entities.begin() + indices[i] + 1, entities.begin() + end, entities.begin() + indices[i] - i);
        }
        entities.resize(entities.size() - indices.size());

        pending_remove.clear();

        lock.unlock();
        for (Entity* entity : removed)
        {
            SP_FIRE_EVENT_DATA(EventType::EntityRemoving, static_cast<void*>(entity));
            delete entity;
        }
    }

    void World::ProcessPendingAdditions()
    {
        lock_guard<mutex> lock(entity_access_mutex);

        if (entities_pending.empty())
        {
            return;
        }

        // publish completed batches; workers must finish component setup before enqueueing
        for (Entity* entity : entities_pending)
        {
            if (!entity) continue;
            entities_by_id[entity->GetObjectId()] = entity;
            invalidate_entity_tags(entity);
        }
        entities.insert(entities.end(), entities_pending.begin(), entities_pending.end());
        // Ordinary creation and any subsequent component change request a full
        // resolve. A batch of new emitters can extend the two views it uses.
        if (!resolve && all_of(entities_pending.begin(), entities_pending.end(), [](Entity* entity)
        {
            return entity && entity->IsTransient() && entity->GetComponentCount() == 1 && entity->GetComponent<ParticleSystem>();
        }))
        {
            for (Entity* entity : entities_pending)
                emitter_additions.push_back(entity->GetObjectId());
        }
        else
        {
            resolve = true;
        }
        entities_pending.clear();
    }

    void World::Initialize()
    {
        scripting::initialize();
        Environment::ResetSpatialWeather();
    }

    void World::ClearScene()
    {
        RenderThread::WaitForIdle();
        CommandStack::Clear();
        Engine::SetFlag(EngineMode::Playing, false); // stop simulation

        // Complete worker construction before visiting components. Stop producers while all
        // entities are still alive, without holding the entity list lock.
        ThreadPool::Flush();
        vector<Entity*> stopping_entities;
        {
            lock_guard lock(entity_access_mutex);
            stopping_entities = entities;
            stopping_entities.insert(stopping_entities.end(), entities_pending.begin(), entities_pending.end());
        }
        for (Entity* entity : stopping_entities) entity->Stop();
        ThreadPool::Flush();
        play.Reset();
        io.preparation.Reset();
        io.geometry_upload_bytes = 0;
        meshes_released = 0;

        io.defer_scripts.store(false, memory_order_release);
        {
            lock_guard lock(io.script_mutex);
            io.scripts.clear();
        }
        io.document.reset();
        io.ready_for_commit.store(false, memory_order_release);
        io.restore_edit_mode = false;

        world_progress.Finish();

        Renderer::DisableGpuScatter();               // drop renderer references to builder owned scatter meshes/materials
        if (!Engine::IsStartupSmokeTest())
            Renderer::DestroyAccelerationStructures(); // destroy tlas/blas before clearing resources

        // cars hold entity pointers, drop them before entity delete
        if (callbacks.before_entities_destroyed) callbacks.before_entities_destroyed();

        update_controller_interest(false);
        // Detach ownership under the lock; destructors may call back into World.
        vector<Entity*> to_delete;
        vector<Entity*> pending_to_delete;
        {
            lock_guard<mutex> lock(entity_access_mutex);
            camera          = nullptr;
            camera_override = nullptr;
            light           = nullptr;

            // drop the live lists first, destructors that walk GetEntities must not see freed pointers
            to_delete.swap(entities);
            entities_by_id.clear();
            {
                lock_guard tag_lock(tag_query_mutex);
                have_tag_queries.store(false, memory_order_relaxed);
                tree_tag_revision.fetch_add(1, memory_order_relaxed);
                authored_revision.fetch_add(1, memory_order_relaxed);
                tag_queries = {};
                next_tag_query = 0;
            }
            collision_grid = {};
            {
                lock_guard dirty_lock(collision_dirty_mutex);
                collision_dirty = make_unique<CollisionQueue>();
                collision_work  = make_unique<CollisionQueue>();
                collision_retry = make_unique<CollisionQueue>();
            }
            collision_had_camera = false;
            physics_edits.clear();
            previous_collision_regions.clear();
            collision_revision = 0;
            pending_to_delete.swap(entities_pending);
            views.Clear();
            pending_remove.clear();

        }
        // WorldUnloading clears CameraController and Selection in bulk, so avoid firing EntityRemoving per entity.
        for (Entity* entity : to_delete)
        {
            delete entity;
        }
        for (Entity* entity : pending_to_delete)
        {
            delete entity;
        }

        if (callbacks.after_entities_destroyed) callbacks.after_entities_destroyed();
        WorldHelpers::Clear();
        SP_FIRE_EVENT(EventType::WorldUnloading);    // editor drops thumbnail pointers before the cache frees them
        restore_world_console_variables();
        Weather::Reset();
        Renderer::ResetSceneChanges();
        resolve = true;
    }

    void World::Shutdown()
    {
        ClearScene();
        Physics::ClearSharedCollisionMeshes();
        generated_cache::ClosePack();
        scripting::collect_garbage();                // drop lua references to world resources before clearing the cache
        ResourceCache::Shutdown();                   // release all resources (textures, materials, meshes, etc)
        camera = nullptr;
        light  = nullptr;
        file_path.clear();
        world_name.clear();
        project_title.clear();
        world_description.clear();
        geometry_reserve = {};
        Environment::SetSettings(EnvironmentSettings{});
        Weather::Reset();

        // every load passes through here, so the next world gets a fresh cloudscape
        Environment::ResetSpatialWeather();

        // clear change tracking

        Renderer::ResetSceneChanges();

        // mark for resolve
        resolve = true;
    }

    void World::RestorePlayState(const shared_ptr<PlayState>& state)
    {
        SP_ASSERT(state && state->document);
        // Imported meshes cache scene hierarchies used as cloning templates. Keep
        // those hidden templates alive with the resource cache, not with play state.
        ThreadPool::Flush();
        ProcessPendingAdditions();
        unordered_set<Entity*> live(entities.begin(), entities.end());
        unordered_set<Entity*> templates;
        vector<pair<shared_ptr<Mesh>, uint64_t>> model_roots;
        for (const auto& resource : ResourceCache::GetByType(ResourceType::Mesh))
        {
            auto mesh = static_pointer_cast<Mesh>(resource);
            Entity* root = mesh->GetRootEntity();
            if (!root || !live.contains(root)) { mesh->SetRootEntity(nullptr); continue; }
            model_roots.emplace_back(mesh, root->GetObjectId());
            if (root->IsTransient() && !root->GetParent())
            {
                vector<Entity*> hierarchy;
                root->GetDescendants(&hierarchy);
                templates.insert(root);
                templates.insert(hierarchy.begin(), hierarchy.end());
            }
            else
            {
                mesh->SetRootEntity(nullptr); // rebind authored roots after loading
            }
        }
        vector<Entity*> retained;
        {
            lock_guard lock(entity_access_mutex);
            erase_if(entities, [&](Entity* entity)
            {
                if (!templates.contains(entity)) return false;
                retained.push_back(entity);
                invalidate_entity_tags(entity);
                entities_by_id.erase(entity->GetObjectId());
                return true;
            });
        }
        ClearScene();
        {
            lock_guard lock(entity_access_mutex);
            entities_pending.insert(entities_pending.end(), retained.begin(), retained.end());
        }
        // the geometry buffer only appends, the restored scene would stack on the one it replaces
        // until the gpu runs out of memory, cached meshes and surviving templates move to a fresh one
        Renderer::ResetWorldGeometry();
        GeometryBuffer::ReserveForWorldLoad(GetResourceDirectory(), geometry_reserve);
        for (const auto& resource : ResourceCache::GetByType(ResourceType::Mesh))
        {
            static_pointer_cast<Mesh>(resource)->ReuploadGpuBuffers();
        }
        for (Entity* entity : retained)
        {
            if (Render* render = entity->GetComponent<Render>())
            {
                render->ReuploadInstances();
            }
        }
        auto world = state->document->child("World");
        if (callbacks.before_load) callbacks.before_load();
        if (callbacks.load) callbacks.load(world);
        Environment::SetSettings(state->environment);
        world_progress = ProgressTracker::Begin(ProgressType::World, "Restoring edit scene", "Loading authored entities");
        io.restore_edit_mode = true;
        io.document = state->document;
        io.defer_scripts.store(true, memory_order_release);
        io.state.store(WorldIoState::Loading, memory_order_release);
        // Reuse the same load and deferred-script paths as file IO and undo.
        for (auto node : world.child("Entities").children("Entity"))
            CreateEntity()->Load(node, true, &state->sculpt);
        for (const auto& [mesh, id] : model_roots) mesh->SetRootEntity(GetEntityById(id));
        io.ready_for_commit.store(true, memory_order_release);
        // Restoration completes in Tick through normal preparation. It must remain in edit mode.
    }

    const WorldWorkCounters& World::GetWorkCounters() { return work_counters; }
    uint64_t World::GetWorkCounterTick() { return work_counter_tick; }

    void World::Tick()
    {
        work_counters = {};
        ++work_counter_tick;
        ScopedWorldWork work_scope(work_counters);
    #if defined(__EMSCRIPTEN__)
        web_progress::tick();
    #endif
        CountWorldWork(WorldWork::entities_total, entities.size());
        {
            static float census_logged_mb = 0.0f;
            const float heap_mb           = Allocator::GetMemoryAllocatedMb();
            if (heap_mb > census_logged_mb + 1024.0f)
            {
                census_logged_mb = heap_mb;
                Allocator::LogLargestAllocationSites("rising", 12);
            }
        }
        // only world file loads park the tick, model importer progress from warm preloads must not freeze play
        if (io.state.load(memory_order_acquire) == WorldIoState::Loading)
        {
            SP_PROFILE_CPU();
            io.notify_loaded = true;

            // only the main thread may publish into entities, the load worker stages into entities_pending
            #if defined(__EMSCRIPTEN__)
            static bool commit_step_painted = false;
            if (io.ready_for_commit.load(memory_order_acquire) && !commit_step_painted)
            {
                commit_step_painted = true;
                world_progress.SetStep("Initializing world scripts");
                web_progress::tick();
                return;
            }
            #endif
            if (io.ready_for_commit.exchange(false, memory_order_acq_rel))
            {
                #if defined(__EMSCRIPTEN__)
                commit_step_painted = false;
                #endif
                ProcessPendingAdditions();

                // The primary world's filename is fixed by the project layout. Publish its title
                // on the main thread and keep it when restoring the edit scene after play.
                if (!io.restore_edit_mode && GetResourceDirectory() == "./")
                    project_title = io.document->child("World").attribute("name").as_string();

                // resolve the loaded camera and directional light before Script::Initialize() so scripts can frame/configure them on load
                for (Entity* entity : entities)
                {
                    if (!entity->GetActive())
                    {
                        continue;
                    }
                    if (entity->GetComponent<Camera>())
                    {
                        camera = pick_default_camera(camera, entity);
                    }
                    if (!light)
                    {
                        if (Light* light_comp = entity->GetComponent<Light>(); light_comp && light_comp->GetLightType() == LightType::Directional)
                        {
                            light = entity;
                        }
                    }
                }

                io.defer_scripts.store(false, memory_order_release);
                {
                    vector<pair<int, function<void()>>> inits;
                    {
                        lock_guard lock(io.script_mutex);
                        inits.swap(io.scripts);
                    }

                    // run lower order first so lights are configured before heavy world builders populate the scene
                    stable_sort(inits.begin(), inits.end(), [](const pair<int, function<void()>>& a, const pair<int, function<void()>>& b)
                    {
                        return a.first < b.first;
                    });

                    if (!inits.empty())
                    {
                        world_progress.SetStep("Initializing world scripts");
                    }

                    for (pair<int, function<void()>>& init : inits)
                    {
                        init.second();
                    }
                }

                // builder scripts may have spawned more entities
                ProcessPendingAdditions();
                io.document.reset();

                world_progress.SetStep("Preparing terrain, roads and population");
                io.preparation.Begin();
                for (Entity* entity : entities)
                    if (entity->GetActive() && entity->GetComponent<Camera>()) camera = pick_default_camera(camera, entity);
                io.state.store(WorldIoState::Preparing, memory_order_release);

                // fall through so resolve rebuilds views.render before Renderer::Tick
                // returning here left that list empty while the renderer still
                // recorded hashes, so bindless materials never uploaded until a later entity spawn
            }
            else
            {
                return;
            }
        }

        SP_PROFILE_CPU();

        if (IsWarmingUp())
        {
            // The editor renders the published view beneath its loading UI. Do
            // not step simulation or hand control to scripts until it settles.
            RenderThread::WaitForIdle();
            if (!Window::IsMinimized())
            {
                const auto blas = Renderer::GetBlasStatus();
                const auto pages = GeometryBuffer::GetPageStatistics();
                const bool busy = blas.active || (!pages.evictions && pages.pending) || GeometryBuffer::GetPendingUploadBytes() ||
                    !RHI_Compiler::Shaders().IsIdle() || RHI_Device::GetPipelineCompilingCount() || ThreadPool::AreTasksRunning();
                if (busy && io.warmup_timer.GetElapsedTimeMs() < 30000.0f)
                {
                    io.settled_frames = 0;
                    return;
                }
                if (++io.settled_frames < 2) return;
                // A world with continuous page churn or perpetual custom jobs
                // must still be editable, even if it never reaches idle.
                if (busy) SP_LOG_WARNING("First frame warmup still active after 30 seconds (BLAS %u, pages %u)", blas.remaining, static_cast<uint32_t>(pages.pending));
            }
            world_progress.Finish();
            io.state.store(WorldIoState::Idle, memory_order_release);
            SP_LOG_INFO("World ready: %.2f ms from load request", io.load_timer.GetElapsedTimeMs());
        }
        else if (IsPreparing())
        {
            if (!io.preparation.Tick(entities, world_progress, callbacks.prepare ? callbacks.prepare : TerrainSystem::PrepareWorld, [] { ProcessPendingRemovals(); })) return;
            if (!io.geometry_upload_bytes)
            {
                world_progress.SetStep("Uploading world geometry");
                Render::UpdateInstanceStreams(GetRenderSceneData(), GetCamera());
                {
                    SP_PROFILE_CPU_START("ready_stream_meshes");
                    // the published view is only rebuilt once preparation is over
                    vector<const RenderSceneData*> scene;
                    scene.reserve(entities.size());
                    for (Entity* entity : entities)
                        if (Render* render = entity ? entity->GetComponent<Render>() : nullptr) scene.push_back(&render->GetSceneData());
                    Mesh::StreamLoadedWorld(scene, GetCamera() ? GetCamera()->GetEntity()->GetPosition() : Vector3::Zero);
                    SP_PROFILE_CPU_END();
                }
                GeometryBuffer::SaveWorldLoadCapacity(GetResourceDirectory());
                io.geometry_upload_bytes = max<uint64_t>(GeometryBuffer::GetPendingUploadBytes(), 1);
            #if defined(__EMSCRIPTEN__)
                web_progress::tick();
                return;
            #endif
            }
            if (!GeometryBuffer::BuildIfDirty(24.0f))
            {
                const float remaining = static_cast<float>(GeometryBuffer::GetPendingUploadBytes()) / static_cast<float>(io.geometry_upload_bytes);
                world_progress.SetFraction(1.0f - remaining);
                return;
            }
            io.geometry_upload_bytes = 0;
            SP_LOG_INFO("World preparation complete: %.2f ms", io.preparation.ElapsedMs());
            SP_PROFILE_CPU_START("ready_release_geometry");
            log_geometry_release(release_uploaded_cpu_geometry(0, entities.size()));
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("ready_collect");
            // Leave room for GPU-addressable geometry by returning the load jobs'
            // unused pages before play starts allocating vehicles and pedestrians.
            if (GpuMemory::GetLocalBudget().limit_mib)
                Allocator::Collect();
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("ready_logs");
            log_gpu_geometry("world ready");
            memory_steady_log_pending = true;
            for (const string& line : generated_cache::GetStatistics()) SP_LOG_INFO("Bake cache %s", line.c_str());
            log_cpu_memory("world ready");
            SP_PROFILE_CPU_END();
            if (GetCamera() && Engine::IsFlagSet(EngineMode::EditorVisible) && !Engine::IsHeadless())
            {
                ProcessPendingAdditions();
                resolve = true;
                Renderer::ResetSceneChanges();
                GetCamera()->RefreshMatrices();
                io.warmup_timer.Start();
                io.settled_frames = 0;
                world_progress.SetStep("Preparing the first frame");
                io.state.store(WorldIoState::Warming, memory_order_release);
            }
            else
            {
                world_progress.Finish();
                io.state.store(WorldIoState::Idle, memory_order_release);
                SP_LOG_INFO("World ready: %.2f ms from load request", io.load_timer.GetElapsedTimeMs());
            }
        #if defined(__EMSCRIPTEN__)
            if (!file_path.empty())
            {
                web_progress::world_path     = file_path;
                web_progress::announced      = false;
                web_progress::settled_frames = 0;
            }
        #endif
        }
        else
        {
            // Sweep meshes built or restored after load over the same 1800 ticks.
            // Recompute ranges from the live list so no entity pointer survives a tick.
            constexpr size_t period = 1800;
            const size_t phase = (work_counter_tick - 1) % period;
            meshes_released += release_uploaded_cpu_geometry(entities.size() * phase / period, entities.size() * (phase + 1) / period);
            if (phase + 1 == period)
            {
                log_geometry_release(meshes_released);
                meshes_released = 0;
                if (memory_steady_log_pending)
                {
                    memory_steady_log_pending = false;
                    log_cpu_memory("steady");
                }
            }
        }

        // notify listeners on the first tick after loading completes
        // any final pending entities are drained so subscribers see a fully populated scene
        if (io.notify_loaded && !IsWarmingUp())
        {
            io.notify_loaded = false;
            ProcessPendingAdditions();
            // force a resolve so the final entity state, deferred script setup like the sun, is rebuilt into the
            // renderer caches, a static world such as empty would otherwise stay on the last unlit loading frame
            resolve = true;
            // drop hashes recorded against an empty views.render during the commit frame gap
            Renderer::ResetSceneChanges();
            SP_FIRE_EVENT(EventType::WorldLoaded);
            if (io.restore_edit_mode)
            {
                Engine::SetFlag(EngineMode::Playing, false);
                io.restore_edit_mode = false;
            }
        }

        // PlaySession owns the transition state; there is no second editor/play flag to drift.
        if (!IsWarmingUp() && Engine::IsFlagSet(EngineMode::Playing) && !play.IsActive())
        {
            ProcessPendingAdditions();
            play.Begin(entities, callbacks);
            ProcessPendingAdditions();
        }
        else if (!Engine::IsFlagSet(EngineMode::Playing) && play.IsActive())
        {
            // Finish and publish play-time worker batches before restoring/removing entities.
            ThreadPool::Flush();
            ProcessPendingAdditions();
            play.Stop(callbacks);
            ProcessPendingAdditions();
            if (IsLoadingFromFile()) return;
        }

        if (!IsWarmingUp() && Engine::IsPlayingUnpaused() && !play.IsStarting())
        {
            if (Light* light = GetDirectionalLight(); light && light->GetFlag(LightFlags::DayNightCycle))
                Environment::Tick(Timer::GetDeltaTimeSec());
        }

        ProcessPendingRemovals();

        // drain capture first, then staged starts, until the scene is ready
        play.Tick();

        // during boot keep rendering, but skip sim ticks and the per entity change scan
        if (!play.IsStarting() && !IsWarmingUp())
        {
            const bool playing = Engine::IsPlayingUnpaused();
            collect_tick_edits = playing;
            if (playing && callbacks.before_tick)
                callbacks.before_tick(static_cast<float>(Timer::GetDeltaTimeSec()));

            SP_PROFILE_CPU_START("world_pretick");
            update_collision_streaming();
            Camera* pretick_camera = GetCamera();
            Vector3 pretick_position = pretick_camera ? pretick_camera->GetEntity()->GetPosition() : Vector3::Zero;
            bool pretick_playing = Engine::IsFlagSet(EngineMode::Playing);
            // Moving autonomous participants invalidate the same conservative
            // sleep proof when their collision envelope changes.
            for (Entity::PreTickGate* gate : views.pretick)
            {
                CountWorldWork(WorldWork::pretick_candidates);
                if (!gate->ShouldRun(pretick_playing, pretick_camera != nullptr, pretick_position, PhysicsWorld::GetCollisionInterestRevision()))
                {
                    CountWorldWork(WorldWork::pretick_sleeping);
                    continue;
                }
                CountWorldWork(WorldWork::pretick_entities);
                gate->entity->PreTick(!collision_grid.Contains(gate->entity));
                // A controller or script can move/switch the camera or stop play.
                // Refresh after each callback to preserve the original entity order.
                pretick_camera = GetCamera();
                pretick_position = pretick_camera ? pretick_camera->GetEntity()->GetPosition() : Vector3::Zero;
                pretick_playing = Engine::IsFlagSet(EngineMode::Playing);
            }

            SP_PROFILE_CPU_END();
            if (callbacks.after_pretick) callbacks.after_pretick();
            // Physics and car follow have settled. Apply camera input and refresh its
            // matrices before either the spatial query or per-render frustum tests.
            if (callbacks.controls) callbacks.controls();
            SP_FIRE_EVENT(EventType::WorldBeforeVisibility);
            if (Camera* active_camera = GetCamera()) active_camera->RefreshMatrices();
            update_collision_streaming();
            Animator::BeginSkinningBatch();
            SP_PROFILE_CPU_START("world_render_tick");
            const auto& all_render_entries = GetRenderSceneData();
            Render::UpdateInstanceStreams(all_render_entries, GetCamera());
            SP_PROFILE_CPU_START("world_spatial_update");
            static vector<Render*> changed;
            {
                lock_guard lock(render_bounds_mutex);
                changed.clear();
                changed.swap(render_bounds_pending);
            }
            // Spawning or despawning renders (cars, terrain detail chunks, props) keeps
            // the tree, removed leaves become holes and new ones are culled loose. Drop
            // only borrowed pointers that no longer belong to the index, without reading them.
            static vector<Render*> spatial_added;
            if (terrain_spatial_update)
            {
                if (!render_spatial_rebuild && cvar_spatial_render.GetValue() != 0)
                {
                    render_spatial_rebuild = !render_spatial_index.UpdateTerrain(all_render_entries, terrain_spatial_erasures);
                    if (!terrain_spatial_erasures.empty())
                        erase_if(changed, [](Render* render) { return !render_spatial_index.IsStatic(render); });
                }
                terrain_spatial_update = false;
                terrain_spatial_erasures.clear();
            }
            if (render_spatial_rebuild && cvar_spatial_render.GetValue() != 0 && render_spatial_index.Update(all_render_entries, views.render_ids, spatial_added))
            {
                erase_if(changed, [](Render* render) { return !render_spatial_index.IsStatic(render); });
                erase_if(render_previous_candidates, [](const RenderSceneData* data) { return !render_spatial_index.Contains(data); });
                // culling reads the bounds before the render ever ticks
                for (Render* render : spatial_added) render->UpdateAabb();
                render_spatial_rebuild = false;
                CountWorldWork(WorldWork::spatial_retains);
            }
            // Membership may have removed previous candidates even in reference
            // mode, where no tree rebuild is performed this frame.
            if (render_spatial_rebuild) render_previous_candidates.clear();
            if (cvar_spatial_render.GetValue() == 0)
            {
                // Reference mode pays no BVH maintenance cost. Rebuild on re-enable.
                render_spatial_rebuild = true;
                render_candidates = all_render_entries;
            }
            else if (render_spatial_rebuild)
            {
                // Destruction invalidates membership before any borrowed pointer
                // is read. Pending pointers may refer to removed components.
                changed.clear();
                render_previous_candidates.clear();
                const uint32_t count   = static_cast<uint32_t>(all_render_entries.size());
                const uint32_t workers = min(max(count, 1u), min(max(ThreadPool::GetThreadCount(), 1u), 32u));
                std::array<WorldWorkCounters, 32> rebuild_work;
                ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
                {
                    ScopedWorldWork scope(rebuild_work[begin]);
                    for (uint32_t i = count * begin / workers; i < count * end / workers; ++i)
                    {
                        all_render_entries[i]->render->AcknowledgeSpatialBounds();
                        all_render_entries[i]->render->Tick();
                    }
                }, workers);
                for (uint32_t w = 0; w < workers; ++w) work_counters.Merge(rebuild_work[w]);
                render_spatial_index.Build(all_render_entries);
                render_spatial_rebuild = false;
                CountWorldWork(WorldWork::spatial_rebuilds);
            }
            else
            {
                std::array<WorldWorkCounters, 8> bounds_work;
                const uint32_t count = static_cast<uint32_t>(changed.size());
                if (count)
                {
                    ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
                    {
                        ScopedWorldWork scope(bounds_work[begin]);
                        for (uint32_t i = count * begin / 8; i < count * end / 8; ++i)
                        {
                            Render* render = changed[i];
                            render->AcknowledgeSpatialBounds();
                            render->UpdateAabb();
                        }
                    }, 8u);
                    for (const auto& batch : bounds_work) work_counters.Merge(batch);
                    for (Render* render : changed) render_spatial_index.Refit(render);
                }
                CountWorldWork(WorldWork::spatial_bounds_updates, changed.size());
            }
            if (cvar_spatial_render.GetValue() != 0)
                render_spatial_index.Query(GetCamera(), render_candidates);
            CountWorldWork(WorldWork::spatial_candidates, render_candidates.size());
            SP_PROFILE_CPU_END();

            const uint32_t work_count = static_cast<uint32_t>(render_candidates.size());
            const uint32_t jobs = min(work_count, 64u);
            std::array<uint32_t, 64> visible_end;
            if (work_count)
            {
                const bool spatial = cvar_spatial_render.GetValue() != 0;
                Camera* const visibility_camera = GetCamera();
                const Vector3 camera_position = visibility_camera ? visibility_camera->GetEntity()->GetPosition() : Vector3::Zero;
                std::array<WorldWorkCounters, 64> batch_work;
                std::atomic<uint32_t> next_job{0};
                ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
                {
                    for (uint32_t job = next_job.fetch_add(1, memory_order_relaxed); job < jobs;
                        job = next_job.fetch_add(1, memory_order_relaxed))
                    {
                        ScopedWorldWork batch_scope(batch_work[job]);
                        // Compact each disjoint range while its visibility data is
                        // hot. No job writes beyond the entry it just consumed.
                        uint32_t out = work_count * job / jobs;
                        for (uint32_t i = out; i < work_count * (job + 1) / jobs; ++i)
                        {
                            const auto* data = render_candidates[i];
                            if (!data->active.load(memory_order_relaxed)) continue;
                            CountWorldWork(WorldWork::render_entities);
                            if (spatial && data->static_bounds_current.load(memory_order_relaxed))
                                Render::TickStaticVisibility(*data, visibility_camera, camera_position, work_counter_tick);
                            else
                                data->render->Tick();
                            if (data->is_visible) render_candidates[out++] = data;
                        }
                        visible_end[job] = out;
                    }
                }, min(jobs, max(ThreadPool::GetThreadCount(), 1u)));
                for (const auto& batch : batch_work) work_counters.Merge(batch);
            }
            // Clear only objects which left the candidate set. Keeping the old
            // visibility until Tick preserves temporal culling and change counters.
            for (auto* data : render_previous_candidates)
            {
                if (data->visibility_tick != work_counter_tick)
                {
                    CountWorldWork(WorldWork::visibility_changes, data->is_visible);
                    data->render->ClearVisibility();
                }
            }
            render_previous_candidates.clear();
            for (uint32_t job = 0; job < jobs; ++job)
                render_previous_candidates.insert(render_previous_candidates.end(),
                    render_candidates.begin() + work_count * job / jobs, render_candidates.begin() + visible_end[job]);
            if (cvar_spatial_render.GetValue() == 2)
            {
                uint32_t mismatches = 0;
                for (const auto* data : all_render_entries)
                {
                    if (!data->active.load(memory_order_relaxed)) continue;
                    const bool spatial_visible = data->is_visible;
                    data->render->UpdateAabb();
                    data->render->UpdateFrustumAndDistanceCulling();
                    mismatches += spatial_visible != data->is_visible;
                }
                CountWorldWork(WorldWork::spatial_visibility_mismatches, mismatches);
                if (mismatches) SP_LOG_WARNING("Spatial visibility differs from full traversal for %u renderables", mismatches);
            }
            SP_PROFILE_CPU_START("world_post_render_tick");
            for (Entity* entity : views.render_followups)
                if (entity->GetActive()) entity->Tick(false);
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("world_logic_tick");
            streaming_detail = Engine::IsPlayingUnpaused() && !ProgressTracker::IsLoading();
            for (Entity* entity : views.logic)
            {
                if (entity->GetActive())
                {
                    CountWorldWork(WorldWork::logic_entities);
                    entity->Tick();
                }
            }

            streaming_detail = false;
            Animator::FlushSkinningBatch();
            Spline::ProcessPendingRoadMeshes();
            Spline::RebuildRoadJunctions();
            SP_PROFILE_CPU_START("world_road_details");
            if (!ProgressTracker::IsLoading())
                if (callbacks.after_tick) callbacks.after_tick(static_cast<float>(Timer::GetDeltaTimeSec()));
            SP_PROFILE_CPU_END();

            // ragdoll hit capsules after scripts/pedestrians moved the bodies
            SP_PROFILE_CPU_START("world_ragdoll_sync");
            for (Entity* entity : views.ragdolls)
            {
                if (entity->GetActive())
                {
                    if (Ragdoll* ragdoll = entity->GetComponent<Ragdoll>())
                    {
                        ragdoll->LateTick();
                    }
                }
            }
            SP_PROFILE_CPU_END();

            // Late scripts and autonomous vehicles can move an interest after the
            // render pass. Make the resulting collision available to the next simulation.
            update_collision_streaming();
            collect_tick_edits = false;
            SP_PROFILE_CPU_END();
        }

        // after the camera settled for the frame, its drops, grid and sound follow it
        Weather::Tick(static_cast<float>(Timer::GetDeltaTimeSec()));

        ProcessPendingAdditions();

        // Pending entities can be published in the middle of logic iteration.
        // Extend the views only now, in publication order, as a full resolve would.
        if (!resolve)
        {
            for (uint64_t id : emitter_additions)
            {
                if (pending_remove.count(id)) continue;
                if (Entity* entity = GetEntityById(id))
                {
                    views.logic.push_back(entity);
                    views.particles.push_back(entity);
                }
            }
        }
        emitter_additions.clear();

        // A streamed static shape is serviced by the collision grid, not
        // the ordered pre-tick list. Register it at the normal resolve point.
        if (!resolve)
        {
            for (uint64_t id : detail_collisions)
            {
                if (pending_remove.count(id)) continue;
                if (Entity* entity = GetEntityById(id))
                {
                    collision_grid.Update(entity, BoundingBox::Infinite);
                    NotifyCollisionChanged(entity);
                }
            }
        }
        detail_collisions.clear();

        // A physics setter changes collision and pre-tick membership, not the component
        // lists. Keep the old views throughout this tick and publish the final state here.
        if (!resolve)
        {
            for (const PhysicsEdit& edit : physics_edits)
            {
                if (pending_remove.count(edit.id)) continue;
                Entity* entity = GetEntityById(edit.id);
                Physics* physics = entity ? entity->GetComponent<Physics>() : nullptr;
                if (!physics)
                {
                    resolve = true;
                    break;
                }

                const bool streamed = entity->GetComponent<Render>() && physics->StreamsCollision();
                const bool in_grid = collision_grid.Contains(entity);
                if (streamed && !in_grid)
                {
                    collision_grid.Update(entity, BoundingBox::Infinite);
                    NotifyCollisionChanged(entity);
                }
                else if (!streamed && in_grid)
                {
                    collision_grid.Remove(entity);
                }
                if (!edit.streaming_only) render_spatial_rebuild = true;

                const bool pretick = needs_pretick(entity, physics, streamed);
                auto& gates = views.pretick;
                auto it = find_if(gates.begin(), gates.end(), [entity](auto* gate) { return gate->entity == entity; });
                if (!pretick && it != gates.end())
                    gates.erase(it);
                else if (pretick && it == gates.end())
                {
                    // Pre-tick callbacks must remain in world order. Walk just the
                    // pointer arrays, without reading unrelated entities' components.
                    it = gates.begin();
                    for (Entity* other : entities)
                    {
                        if (other == entity || it == gates.end()) break;
                        if ((*it)->entity == other) ++it;
                    }
                    gates.insert(it, entity->GetPreTickGate());
                }
            }
        }
        physics_edits.clear();

        // Apply additions in publication order. Other scene edits supersede
        // these changes with a full resolve.
        if (!detail_additions.empty() || !detail_removals.empty())
        {
            if (!resolve && !views.render_dirty.load(memory_order_relaxed))
            {
                for (uint64_t id : detail_additions)
                {
                    if (pending_remove.count(id)) continue;
                    Entity* entity = GetEntityById(id);
                    Render* render = entity ? entity->GetComponent<Render>() : nullptr;
                    if (!render || !entity->CanTickWithParallelRender())
                    {
                        resolve = true;
                        break;
                    }
                    views.render.push_back(entity);
                    views.render_data.push_back(&render->GetSceneData());
                    views.render_ids.push_back(render->GetObjectId());
                    if (entity->GetActive()) bounding_box.Merge(render->GetBoundingBox());
                }
                for (uint64_t id : detail_removals)
                {
                    Entity* entity = GetEntityById(id);
                    auto it = find(views.render.begin(), views.render.end(), entity);
                    if (it == views.render.end()) continue;
                    const auto index = it - views.render.begin();
                    terrain_spatial_erasures.push_back(index);
                    erase(render_previous_candidates, views.render_data[index]);
                    views.render.erase(it);
                    views.render_data.erase(views.render_data.begin() + index);
                    views.render_ids.erase(views.render_ids.begin() + index);
                }
                terrain_spatial_update = true;
            }
            else
            {
                resolve = true;
            }
            detail_additions.clear();
            detail_removals.clear();
        }

        // resolve if needed
        if (resolve)
        {
            SP_PROFILE_CPU_START("world_resolve");
            // track entities
            {
                // the pick below walks the entity list, and that list is reordered as entities come and
                // go, so a blind re-pick can hand the seat to a different camera on any frame where an
                // entity changed, which swaps the view, the frustum and the temporal history at once
                Entity* camera_incumbent   = camera;
                bool camera_incumbent_live = false;

                camera             = nullptr;
                light              = nullptr;
                audio_source_count = 0;
                static vector<uint64_t> previous_render_ids;
                previous_render_ids.swap(views.render_ids);
                views.Clear();
                // Gather the render view during the parallel scan. A streamed collider
                // can trigger a resolve even when every render on the island is unchanged.
                // A later component edit still invalidates the published view as usual.
                views.render_dirty.store(false, memory_order_relaxed);
                render_spatial_rebuild = true;
                bounding_box = BoundingBox::Unit;

                struct ResolveBatch
                {
                    vector<Entity*> terrains;
                    vector<Entity*> ambient;
                    vector<Entity*> volumes;
                    vector<Entity*> lights;
                    vector<Entity*> render;
                    vector<const RenderSceneData*> render_data;
                    vector<uint64_t> render_ids;
                    vector<Entity*> render_followups;
                    vector<Entity*> logic;
                    vector<Entity*> ragdolls;
                    vector<Entity*> race_drivers;
                    vector<Entity::PreTickGate*> pretick;
                    vector<Entity*> particles;
                    vector<Entity*> icons;
                    vector<Entity*> collision_add;
                    vector<Entity*> collision_remove;
                    Entity* camera = nullptr;
                    Entity* directional_light = nullptr;
                    bool camera_incumbent_live = false;
                    uint32_t audio_source_count = 0;
                    BoundingBox bounds = BoundingBox::Unit;
                    bool has_bounds = false;

                    void Clear()
                    {
                        terrains.clear();
                        ambient.clear();
                        volumes.clear();
                        lights.clear();
                        render.clear();
                        render_data.clear();
                        render_ids.clear();
                        render_followups.clear();
                        logic.clear();
                        ragdolls.clear();
                        race_drivers.clear();
                        pretick.clear();
                        particles.clear();
                        icons.clear();
                        collision_add.clear();
                        collision_remove.clear();
                        camera                = nullptr;
                        directional_light     = nullptr;
                        camera_incumbent_live = false;
                        audio_source_count    = 0;
                        bounds                = BoundingBox::Unit;
                        has_bounds            = false;
                    }
                };

                static std::array<ResolveBatch, 32> batches;
                const uint32_t entity_count = static_cast<uint32_t>(entities.size());
                const uint32_t jobs         = entity_count >= 1024 ? min(max(ThreadPool::GetThreadCount(), 1u), 32u) : 1u;
                const bool has_removals     = !pending_remove.empty();

                auto scan = [&](uint32_t first, uint32_t last)
                {
                    for (uint32_t b = first; b < last; ++b)
                    {
                        ResolveBatch& batch = batches[b];
                        batch.Clear();
                        const uint32_t begin = static_cast<uint32_t>(static_cast<uint64_t>(entity_count) * b / jobs);
                        const uint32_t end   = static_cast<uint32_t>(static_cast<uint64_t>(entity_count) * (b + 1) / jobs);
                        for (uint32_t i = begin; i < end; ++i)
                    {
                        Entity* entity = entities[i];
                        if (has_removals && pending_remove.count(entity->GetObjectId()) > 0)
                        {
                            continue;
                        }

                        const bool has_terrain = entity->GetComponent<Terrain>() != nullptr;
                        const bool has_volume  = entity->GetComponent<Volume>() != nullptr;
                        if (has_terrain)
                        {
                            batch.terrains.push_back(entity);
                        }
                        if (has_terrain || has_volume || entity->HasTag("terrain_canopy") || entity->HasTag("terrain_scrub"))
                        {
                            batch.ambient.push_back(entity);
                        }
                        if (has_volume)
                        {
                            batch.volumes.push_back(entity);
                        }

                        Physics* physics        = entity->GetComponent<Physics>();
                        Render* collider_render = entity->GetComponent<Render>();
                        const bool streamed     = physics && collider_render && physics->StreamsCollision();
                        const bool in_grid      = collision_grid.Contains(entity);
                        if (streamed && !in_grid)
                        {
                            batch.collision_add.push_back(entity);
                        }
                        else if (!streamed && in_grid)
                        {
                            batch.collision_remove.push_back(entity);
                        }

                        if (entity->GetActive())
                        {
                            batch.camera = pick_default_camera(batch.camera, entity);
                            batch.camera_incumbent_live |= entity == camera_incumbent;

                            if (Light* light_comp = entity->GetComponent<Light>())
                            {
                                if (!batch.directional_light && light_comp->GetLightType() == LightType::Directional)
                                {
                                    batch.directional_light = entity;
                                }
                            }

                            if (collider_render)
                            {
                                if (!batch.has_bounds)
                                {
                                    batch.bounds     = collider_render->GetBoundingBox();
                                    batch.has_bounds = true;
                                }
                                else
                                {
                                    batch.bounds.Merge(collider_render->GetBoundingBox());
                                }
                            }

                            if (entity->GetComponent<AudioSource>())
                            {
                                batch.audio_source_count++;
                            }
                        }

                        // keep inactive entities in component views so SetActive toggles skip full world_resolve,
                        // spatial BVH rebuilds, and material table repacks; consumers check active inline
                        if (entity->GetComponent<Light>())
                        {
                            batch.lights.push_back(entity);
                        }

                        const bool has_render = collider_render != nullptr;
                        if (has_render)
                        {
                            batch.render.push_back(entity);
                            batch.render_data.push_back(&collider_render->GetSceneData());
                            batch.render_ids.push_back(collider_render->GetObjectId());
                            if (!entity->CanTickWithParallelRender()) batch.render_followups.push_back(entity);
                        }
                        else if (entity->GetComponentCount() > 0)
                        {
                            // lights, scripts, audio, etc without a mesh still need Entity::Tick
                            batch.logic.push_back(entity);
                        }

                        if (entity->GetComponent<RaceDriver>()) batch.race_drivers.push_back(entity);
                        if (entity->GetComponent<Ragdoll>())
                        {
                            batch.ragdolls.push_back(entity);
                        }

                        if (needs_pretick(entity, physics, streamed))
                        {
                            batch.pretick.push_back(entity->GetPreTickGate());
                        }

                        if (entity->GetComponent<ParticleSystem>())
                        {
                            batch.particles.push_back(entity);
                        }

                        // editor icons, skip transient runtime helpers, empty entities and render-only props
                        const uint32_t component_count = entity->GetComponentCount();
                        if (!entity->IsTransient() && component_count > 0 && !(component_count == 1 && has_render))
                        {
                            batch.icons.push_back(entity);
                        }
                    }
                    }
                };

                if (jobs == 1)
                {
                    scan(0, 1);
                }
                else
                {
                    ThreadPool::ParallelLoop(scan, jobs);
                }

                // Merge in deterministic chunk order so entity views, camera selection, and light selection stay identical.
                for (uint32_t b = 0; b < jobs; ++b)
                {
                    const ResolveBatch& batch = batches[b];
                    views.terrains.insert(views.terrains.end(), batch.terrains.begin(), batch.terrains.end());
                    views.ambient.insert(views.ambient.end(), batch.ambient.begin(), batch.ambient.end());
                    views.volumes.insert(views.volumes.end(), batch.volumes.begin(), batch.volumes.end());
                    views.lights.insert(views.lights.end(), batch.lights.begin(), batch.lights.end());
                    views.render.insert(views.render.end(), batch.render.begin(), batch.render.end());
                    views.render_data.insert(views.render_data.end(), batch.render_data.begin(), batch.render_data.end());
                    views.render_ids.insert(views.render_ids.end(), batch.render_ids.begin(), batch.render_ids.end());
                    views.render_followups.insert(views.render_followups.end(), batch.render_followups.begin(), batch.render_followups.end());
                    views.logic.insert(views.logic.end(), batch.logic.begin(), batch.logic.end());
                    views.ragdolls.insert(views.ragdolls.end(), batch.ragdolls.begin(), batch.ragdolls.end());
                    views.race_drivers.insert(views.race_drivers.end(), batch.race_drivers.begin(), batch.race_drivers.end());
                    views.pretick.insert(views.pretick.end(), batch.pretick.begin(), batch.pretick.end());
                    views.particles.insert(views.particles.end(), batch.particles.begin(), batch.particles.end());
                    views.icons.insert(views.icons.end(), batch.icons.begin(), batch.icons.end());
                    for (Entity* entity : batch.collision_add)
                    {
                        collision_grid.Update(entity, BoundingBox::Infinite);
                        NotifyCollisionChanged(entity);
                    }
                    for (Entity* entity : batch.collision_remove)
                    {
                        collision_grid.Remove(entity);
                    }
                    if (batch.camera)
                    {
                        camera = pick_default_camera(camera, batch.camera);
                    }
                    camera_incumbent_live |= batch.camera_incumbent_live;
                    if (!light && batch.directional_light)
                    {
                        light = batch.directional_light;
                    }
                    audio_source_count += batch.audio_source_count;
                    if (batch.has_bounds)
                    {
                        bounding_box.Merge(batch.bounds);
                    }
                }

                // A mesh can finish loading after the last resolve. Its material notification
                // may have been consumed against the old view. Refresh on publication, while
                // keeping the cached list for collider-only changes.
                if (views.render_ids != previous_render_ids)
                    Renderer::InvalidateMaterialList();

                // the incumbent keeps the seat unless it is gone, went inactive, or a player camera showed up
                if (camera_incumbent_live)
                {
                    camera = pick_default_camera(camera_incumbent, camera);
                }
            }

            resolve = false;
            SP_PROFILE_CPU_END();
        }

    }

    string World::GetResourceDirectory()
    {
        return file_path.empty() ? string() : world_file_path_to_resource_directory(file_path, false);
    }

    string World::GetResourceDirectory(
        const string& world_file_path
    )
    {
        return world_file_path_to_resource_directory(
            world_file_path
        );
    }

    string World::GetContentDirectory()
    {
        return file_path.empty() ? string() : content_directory_of(GetResourceDirectory());
    }

    string World::ResolveResourcePath(const string& world_path, const string& shared_path)
    {
        for (const string& directory : { GetResourceDirectory(), GetContentDirectory() })
        {
            if (!directory.empty() && FileSystem::Exists(directory + world_path))
                return filesystem::path(directory + world_path).lexically_normal().generic_string();
        }
        return shared_path;
    }

    void World::SetGeneratedResourceDirectory(
        const string& directory
    )
    {
        generated_resource_directory = directory;
        replace(
            generated_resource_directory.begin(),
            generated_resource_directory.end(),
            '\\',
            '/'
        );
        if (
            !generated_resource_directory.empty() &&
            generated_resource_directory.back() != '/'
        )
        {
            generated_resource_directory += '/';
        }
    }

    const string& World::GetGeneratedResourceDirectory()
    {
        if (generated_resource_directory.empty())
        {
            SetGeneratedResourceDirectory("cache/mcp/blockout/");
        }
        return generated_resource_directory;
    }

    void World::SetLibraryResourceDirectory(
        const string& directory
    )
    {
        library_resource_directory = directory;
        replace(
            library_resource_directory.begin(),
            library_resource_directory.end(),
            '\\',
            '/'
        );
        if (
            !library_resource_directory.empty() &&
            library_resource_directory.back() != '/'
        )
        {
            library_resource_directory += '/';
        }
    }

    const string& World::GetLibraryResourceDirectory()
    {
        if (library_resource_directory.empty())
        {
            SetLibraryResourceDirectory("cache/mcp/library/");
        }
        return library_resource_directory;
    }

    vector<string> World::GetLastResourceCleanup()
    {
        lock_guard<mutex> lock(resource_cleanup_mutex);
        return last_resource_cleanup;
    }

    vector<string>
        World::GetLastResourceCleanupFailures()
    {
        lock_guard<mutex> lock(resource_cleanup_mutex);
        return last_resource_cleanup_failures;
    }

    project_health::CleanupResult project_health::Clean(const Report& report)
    {
        // Serialize disk changes with saves, load requests and other cleanup jobs.
        WorldIoState expected = WorldIoState::Idle;
        if (!io.state.compare_exchange_strong(expected, WorldIoState::Saving))
            return {false, "The world is busy. Try again when loading or saving finishes.", {}};
        SaveStateReset reset;
        if (Engine::IsFlagSet(EngineMode::Playing) || !report.errors.empty() || !report.cleanup_count)
            return {false, "Stop play and complete a scan before cleaning.", {}};

        const auto current = Scan(GetRoots());
        if (!current.errors.empty() || current.cleanup_count != report.cleanup_count)
            return {false, "The cleanup plan changed. Review the new scan.", {}};
        unordered_map<string, const Asset*> approved;
        for (const Asset& item : report.assets)
            if (item.cleanable || !item.replacement.empty()) approved.emplace(item.path, &item);
        for (const Asset& item : current.assets)
        {
            if (!item.cleanable && item.replacement.empty()) continue;
            auto it = approved.find(item.path);
            if (it == approved.end() || it->second->absolute_path != item.absolute_path ||
                it->second->modified != item.modified || it->second->status != item.status ||
                it->second->bytes != item.bytes || it->second->owners.size() != item.owners.size() ||
                it->second->restore != item.restore || it->second->relinked != item.relinked ||
                it->second->replacement != item.replacement)
                return {false, "A cleanup candidate changed. Review the new scan.", {}};
            for (size_t i = 0; i < item.owners.size(); ++i)
            {
                const Asset& before = report.assets.at(it->second->owners[i].world);
                const Asset& after = current.assets.at(item.owners[i].world);
                if (before.absolute_path != after.absolute_path || before.modified != after.modified || before.bytes != after.bytes)
                    return {false, "A world changed since the last scan. Review the new scan.", {}};
            }
        }
        if (Engine::IsFlagSet(EngineMode::Playing))
            return {false, "Cleanup stopped because play started.", {}};
        return project_health::detail::ApplyCleanup(current);
    }

    bool World::SaveToFile(string file_path)
    {
        WorldIoState expected = WorldIoState::Idle;
        if (
            !io.state.compare_exchange_strong(
                expected,
                WorldIoState::Saving
            )
        )
        {
            SP_LOG_WARNING("A world save is already in progress");
            return false;
        }

        SaveStateReset reset;
        try
        {
            return SaveToFileInternal(file_path, false);
        }
        catch (const exception& error)
        {
            SP_LOG_ERROR("Failed to save world '%s': %s", file_path.c_str(), error.what());
            return false;
        }
    }

    bool World::SaveToFileAsync(string file_path)
    {
        WorldIoState expected = WorldIoState::Idle;
        if (
            !io.state.compare_exchange_strong(
                expected,
                WorldIoState::Saving
            )
        )
        {
            SP_LOG_WARNING("A world save is already in progress");
            return false;
        }

        // Capture live state on the caller; resource writes, XML formatting and cleanup run on a worker.
        try
        {
            if (SaveToFileInternal(file_path, true))
            {
                return true; // the worker now owns resetting the save state
            }
        }
        catch (const exception& error)
        {
            SP_LOG_ERROR("Failed to save world '%s': %s", file_path.c_str(), error.what());
        }

        io.state.store(WorldIoState::Idle, memory_order_release);
        return false;
    }

    bool World::IsSaving()
    {
        return
            io.state.load(memory_order_acquire) ==
            WorldIoState::Saving;
    }

    bool World::SaveToFileInternal(string file_path, bool asynchronous)
    {
        if (file_path.empty())
        {
            SP_LOG_ERROR("Cannot save a world without a file path");
            return false;
        }

        if (FileSystem::GetExtensionFromFilePath(file_path) != EXTENSION_WORLD)
        {
            file_path += string(EXTENSION_WORLD);
        }

        auto progress = ProgressTracker::Begin(ProgressType::World, FileSystem::GetFileNameFromFilePath(file_path),
            "Saving world", ProgressMode::Background);
        const Stopwatch timer;

        const auto save_started = filesystem::file_time_type::clock::now();
        vector<function<void()>> writes;
        function<void()> cleanup;
        set<string> owned_files = world_resources::ReadOwnedFiles(file_path);

        // Resolve identities and capture live data on the owner thread. Disk work
        // below only consumes owned snapshots and can safely outlive this frame.
        {
            const string directory = world_file_path_to_resource_directory(file_path);
            if (directory.empty()) throw runtime_error("Invalid world filename: " + file_path);
            const string content_directory = content_directory_of(directory);
            const bool primary = directory == "./";
            // Only a world's private resource directory may contain legacy bare
            // names. The checkout root also contains game.xml and engine files.
            auto can_own = [primary](const string& name)
            {
                return (!primary || name.find('/') != string::npos) && world_resources::IsOwnedFileName(name);
            };
            auto local_resource = [&directory, primary](const string& path)
            {
                return primary ? project_paths::is_content(path_below(path, directory)) : path_is_within(path, directory);
            };
            writes.push_back([directory] {
                filesystem::create_directories(directory);
            });

            // the list is written before the prune runs, so files the last save deleted are dropped here
            erase_if(owned_files, [&directory, can_own](const string& name)
            {
                error_code exists_error;
                return !can_own(name) || !filesystem::exists(filesystem::path(directory) / name, exists_error);
            });

            // terrain sculpt layers are world data written by the component, not resources, they
            // go next to the world so a regenerate on load finds them
            {
                lock_guard<mutex> lock(entity_access_mutex);
                for (Entity* entity : entities)
                {
                    if (!entity || entity->IsTransient())
                    {
                        continue;
                    }

                    if (Terrain* terrain = entity->GetComponent<Terrain>())
                    {
                        writes.push_back(terrain->CreateSculptSaveTask(directory));
                    }
                }
            }
            // Promote referenced MCP cache entries into the world's content folders when saved.
            const string generated_directory = World::GetGeneratedResourceDirectory();
            const string library_directory   = World::GetLibraryResourceDirectory();
            auto is_mcp_owned = [generated_directory, library_directory](const string& path) -> bool
            {
                if (path.empty())
                {
                    return false;
                }
                if (
                    !generated_directory.empty() &&
                    path_is_within(path, generated_directory)
                )
                {
                    return true;
                }
                if (
                    !library_directory.empty() &&
                    path_is_within(path, library_directory)
                )
                {
                    return true;
                }
                return false;
            };

            vector<shared_ptr<IResource>> resources = ResourceCache::GetResourcesSnapshot();
            unordered_set<IResource*> in_snapshot;
            in_snapshot.reserve(resources.size());
            for (const auto& resource : resources) in_snapshot.insert(resource.get());
            set<IResource*> referenced_resources;
            auto reference_material =
                [&referenced_resources, &in_snapshot, &resources](Material* material)
            {
                if (!material || !referenced_resources.insert(material).second)
                {
                    return;
                }
                for (const auto& texture : material->GetTextureBindings())
                {
                    if (!texture) continue;
                    referenced_resources.insert(texture.get());
                    // Path-only masks and unsaved procedural packed maps can be
                    // owned solely by the material. Save As still needs both.
                    if (texture->IsPersistent() && in_snapshot.insert(texture.get()).second &&
                        ((texture->GetFlags() & RHI_Texture_Packed) || FileSystem::IsSupportedImageFile(texture->GetResourceFilePath())))
                        resources.emplace_back(texture);
                }
            };
            {
                lock_guard<mutex> lock(entity_access_mutex);
                for (Entity* entity : entities)
                {
                    if (entity == nullptr)
                    {
                        continue;
                    }
                    // transient hierarchies are never serialized and rebuild from their own sources on load,
                    // so what they render must not become world owned files (scatter would gain a _2 copy per save)
                    bool transient = false;
                    for (Entity* node = entity; node != nullptr && !transient; node = node->GetParent())
                    {
                        transient = node->IsTransient();
                    }
                    if (Render* render = entity->GetComponent<Render>(); render && !transient)
                    {
                        if (Mesh* mesh = render->GetMesh())
                        {
                            referenced_resources.insert(mesh);
                        }
                        if (!render->IsUsingDefaultMaterial())
                        {
                            reference_material(
                                render->GetMaterial()
                            );
                        }
                    }
                    if (
                        ParticleSystem* particles =
                            entity->GetComponent<ParticleSystem>()
                    )
                    {
                        if (RHI_Texture* texture = particles->GetTexture())
                        {
                            referenced_resources.insert(texture);
                        }
                    }
                    if (
                        Terrain* terrain =
                            entity->GetComponent<Terrain>()
                    )
                    {
                        if (
                            RHI_Texture* height_map =
                                terrain->GetHeightMapSeed()
                        )
                        {
                            referenced_resources.insert(height_map);
                        }
                        reference_material(
                            terrain->GetMaterial().get()
                        );
                    }
                    if (
                        Spline* spline =
                            entity->GetComponent<Spline>()
                    )
                    {
                        const string& mesh_path =
                            spline->GetInstanceMeshPath();
                        if (
                            !mesh_path.empty()
                        )
                        {
                            if (
                                shared_ptr<Mesh> mesh =
                                    ResourceCache::GetByPath<Mesh>(
                                        mesh_path
                                    )
                            )
                            {
                                referenced_resources.insert(
                                    mesh.get()
                                );
                            }
                        }
                    }
                }
            }

            // the windows file system is case insensitive so the uniqueness check has to be too
            auto to_file_key = [](const string& file_name)
            {
                string key = file_name;
                transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
                return key;
            };

            // give every resource a unique file, duplicate object names used to overwrite each other and break Render::Load
            struct PendingResourceSave
            {
                IResource* resource;
                string target_path;
                bool path_changed;
            };

            vector<PendingResourceSave> pending_saves;
            vector<pair<string, string>> pending_copies;
            unordered_map<string, string> promoted_mcp_paths;
            auto normalize_rel_path = [](string p)
            {
                replace(p.begin(), p.end(), '\\', '/');
                while (p.size() >= 2 && p[0] == '.' && p[1] == '/')
                {
                    p.erase(0, 2);
                }
                return p;
            };
            auto normalize_path_key = [normalize_rel_path](const string& p)
            {
                string key = filesystem::path(normalize_rel_path(p)).lexically_normal().generic_string();
#if defined(_WIN32)
                transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
#endif
                return key;
            };
            set<string> used_file_names;
            set<string> reserved_file_names;
            set<string> type_directories;
            for (const auto& resource : resources)
            {
                if (local_resource(resource->GetResourceFilePath()))
                {
                    const string key = to_file_key(FileSystem::GetFileNameFromFilePath(resource->GetResourceFilePath()));
                    reserved_file_names.insert(key);
                    // Deferred textures can have no CPU data to save, but their files
                    // are still referenced by materials and must survive pruning.
                    if (referenced_resources.count(resource.get()) != 0)
                    {
                        used_file_names.insert(key);
                        // Files in authored subfolders are referenced in place.
                        const string name = path_below(resource->GetResourceFilePath(), directory);
                        if (resource->IsPersistent() && can_own(name)) owned_files.insert(name);
                    }
                }
            }
            for (shared_ptr<IResource>& resource : resources)
            {
                if (referenced_resources.find(resource.get()) == referenced_resources.end())
                {
                    continue;
                }
                // runtime generated resources are rebuilt by code on load, serializing them only accumulates orphans
                if (!resource->IsPersistent())
                {
                    continue;
                }

                const string current_path = resource->GetResourceFilePath();
                const bool from_mcp_cache = is_mcp_owned(current_path);

                string ext;
                switch (resource->GetResourceType())
                {
                    case ResourceType::Texture:
                    {
                        // Keep authored images editable. A compressed GPU copy is a cache,
                        // not a reason to replace the source reference with a native file.
                        RHI_Texture* texture = static_cast<RHI_Texture*>(resource.get());
                        const bool has_source = FileSystem::IsSupportedImageFile(current_path) && FileSystem::Exists(current_path);
                        if (has_source || !texture->CanSaveToFile())
                        {
                            // External images and temporary library assets must travel with the world.
                            if ((has_source && !local_resource(current_path)) || (from_mcp_cache && FileSystem::Exists(current_path)))
                            {
                                // Different materials can own separate placeholders
                                // for the same image, including glTF channel aliases.
                                const string source_key = normalize_path_key(current_path);
                                if (auto promoted = promoted_mcp_paths.find(source_key); promoted != promoted_mcp_paths.end())
                                {
                                    resource->SetResourceFilePath(promoted->second);
                                    continue;
                                }
                                string source_ext = FileSystem::GetExtensionFromFilePath(current_path);
                                if (source_ext.empty())
                                {
                                    source_ext = ".png";
                                }
                                string name = FileSystem::GetFileNameWithoutExtensionFromFilePath(current_path);
                                if (name.empty())
                                {
                                    name = resource->GetObjectName();
                                }
                                const string type_directory = content_directory + "textures/";
                                string unique_name = name;
                                uint32_t suffix = 2;
                                while (used_file_names.count(to_file_key(unique_name + source_ext)) != 0 ||
                                       reserved_file_names.count(to_file_key(unique_name + source_ext)) != 0 ||
                                       FileSystem::Exists(type_directory + unique_name + source_ext) ||
                                       FileSystem::Exists(directory + unique_name + source_ext))
                                {
                                    unique_name = name + "_" + to_string(suffix++);
                                }
                                const string target_path = normalize_rel_path(type_directory + unique_name + source_ext);
                                type_directories.insert(type_directory);
                                used_file_names.insert(to_file_key(FileSystem::GetFileNameFromFilePath(target_path)));
                                resource->SetResourceFilePath(target_path);
                                promoted_mcp_paths[source_key] = resource->GetResourceFilePath();
                                pending_copies.emplace_back(current_path, target_path);
                            }
                            continue;
                        }
                        ext = EXTENSION_TEXTURE;
                        break;
                    }
                    case ResourceType::Material: ext = EXTENSION_MATERIAL; break;
                    case ResourceType::Mesh:     ext = EXTENSION_MESH;     break;
                    default: continue;
                }

                // strip an embedded extension so a name that already carries one does not save with it doubled
                string name = resource->GetObjectName();
                if (name.size() > ext.size() && name.compare(name.size() - ext.size(), ext.size(), ext) == 0)
                {
                    name = name.substr(0, name.size() - ext.size());
                }

                // Keep existing world-local identities stable regardless of load order. New
                // resources (including anything promoted from the mcp cache) go into their
                // type folder (meshes/, materials/, textures/) and must not claim a filename
                // already owned by a saved texture/mesh.
                string target_path = current_path;
                // A procedural texture may have a placeholder image path with no
                // source file. Never write a native payload under an image extension.
                const bool needs_native_path = resource->GetResourceType() == ResourceType::Texture && !FileSystem::IsEngineTextureFile(current_path);
                if (from_mcp_cache || !local_resource(current_path) || needs_native_path)
                {
                    const string type_directory = content_directory + world_resources::GetTypeDirectory(name + ext);
                    string unique_name = name;
                    uint32_t suffix = 2;
                    while (used_file_names.count(to_file_key(unique_name + ext)) != 0 ||
                           reserved_file_names.count(to_file_key(unique_name + ext)) != 0 ||
                           FileSystem::Exists(type_directory + unique_name + ext) ||
                           FileSystem::Exists(directory + unique_name + ext))
                    {
                        unique_name = name + "_" + to_string(suffix++);
                    }
                    target_path = normalize_rel_path(type_directory + unique_name + ext);
                    type_directories.insert(type_directory);
                }
                used_file_names.insert(to_file_key(FileSystem::GetFileNameFromFilePath(target_path)));

                const bool path_changed  = resource->GetResourceFilePath() != FileSystem::GetRelativePath(target_path);
                resource->SetResourceFilePath(target_path);
                if (from_mcp_cache)
                {
                    promoted_mcp_paths[normalize_path_key(current_path)] = resource->GetResourceFilePath();
                }
                pending_saves.push_back({ resource.get(), target_path, path_changed });
                // source files (png, glb) and authored subfolders inside the directory are referenced in place, not owned
                const string target_name = path_below(target_path, directory);
                if (can_own(target_name))
                {
                    owned_files.insert(target_name);
                }
            }

            // promote any file prefabs referenced from the mcp cache into this world's prefabs/ directory
            struct PendingPrefabPromotion
            {
                string source_path;
                string target_path;
            };
            vector<PendingPrefabPromotion> pending_prefabs;
            unordered_map<string, string> promoted_prefab_targets;
            {
                lock_guard<mutex> lock(entity_access_mutex);
                for (Entity* entity : entities)
                {
                    if (!entity || entity->IsTransient() || !entity->IsFilePrefab())
                    {
                        continue;
                    }
                    const string prefab_path = entity->GetPrefabFilePath();
                    if (!is_mcp_owned(prefab_path) || !FileSystem::Exists(prefab_path))
                    {
                        continue;
                    }
                    const string prefab_key = normalize_path_key(prefab_path);
                    auto existing = promoted_prefab_targets.find(prefab_key);
                    if (existing != promoted_prefab_targets.end())
                    {
                        entity->SetPrefabFilePath(existing->second);
                        continue;
                    }
                    const string prefabs_directory = directory + "prefabs/";
                    string base_name = FileSystem::GetFileNameWithoutExtensionFromFilePath(prefab_path);
                    if (base_name.empty())
                    {
                        base_name = "prefab";
                    }
                    string unique_name = base_name;
                    uint32_t suffix = 2;
                    while (FileSystem::Exists(prefabs_directory + unique_name + EXTENSION_PREFAB))
                    {
                        unique_name = base_name + "_" + to_string(suffix++);
                    }
                    const string target_prefab_path = normalize_rel_path(prefabs_directory + unique_name + EXTENSION_PREFAB);
                    type_directories.insert(prefabs_directory);
                    promoted_prefab_targets[prefab_key] = target_prefab_path;
                    pending_prefabs.push_back({ prefab_path, target_prefab_path });
                    entity->SetPrefabFilePath(target_prefab_path);
                }
            }

            if (!type_directories.empty())
            {
                writes.push_back([type_directories] {
                    for (const string& type_directory : type_directories)
                    {
                        filesystem::create_directories(type_directory);
                    }
                });
            }

            for (const auto& [source_path, target_path] : pending_copies)
            {
                writes.push_back([source_path, target_path] {
                    error_code ec;
                    filesystem::copy_file(source_path, target_path, filesystem::copy_options::overwrite_existing, ec);
                    if (ec)
                    {
                        SP_LOG_ERROR("Failed to promote MCP resource '%s' to '%s': %s", source_path.c_str(), target_path.c_str(), ec.message().c_str());
                    }
                });
            }

            for (const PendingPrefabPromotion& prefab : pending_prefabs)
            {
                writes.push_back([prefab, promoted_mcp_paths, normalize_path_key] {
                    pugi::xml_document prefab_doc;
                    if (!prefab_doc.load_file(prefab.source_path.c_str()))
                    {
                        SP_LOG_ERROR("Failed to read MCP prefab '%s' for promotion", prefab.source_path.c_str());
                        return;
                    }
                    vector<pugi::xml_node> nodes = { prefab_doc.document_element() };
                    while (!nodes.empty())
                    {
                        pugi::xml_node node = nodes.back();
                        nodes.pop_back();
                        for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling())
                        {
                            nodes.push_back(child);
                        }
                        for (const char* attr_name : { "mesh_path", "material_path", "texture_path", "file" })
                        {
                            pugi::xml_attribute attr = node.attribute(attr_name);
                            if (!attr)
                            {
                                continue;
                            }
                            const string value = attr.as_string();
                            if (value.empty())
                            {
                                continue;
                            }
                            auto it = promoted_mcp_paths.find(normalize_path_key(value));
                            if (it != promoted_mcp_paths.end())
                            {
                                attr.set_value(it->second.c_str());
                            }
                        }
                    }
                    if (!prefab_doc.save_file(prefab.target_path.c_str()))
                    {
                        SP_LOG_ERROR("Failed to save promoted prefab '%s'", prefab.target_path.c_str());
                    }
                });
            }


            // Materials must persist the texture paths assigned above, even when their own path stayed the same.
            for (const PendingResourceSave& pending : pending_saves)
            {
                const bool immutable = pending.resource->GetResourceType() != ResourceType::Material;
                if (immutable && !pending.path_changed && FileSystem::Exists(pending.target_path))
                {
                    continue;
                }
                if (auto write = pending.resource->CreateSaveTask(pending.target_path))
                    writes.push_back(move(write));
            }

            // A material can now regenerate a previously owned packed map. Leave
            // its old file available to other materials and older world revisions.
            erase_if(owned_files, [&](const string& name)
            {
                return project_health::detail::IsPackedTexture(name) &&
                    !used_file_names.contains(to_file_key(FileSystem::GetFileNameFromFilePath(name)));
            });
            const bool prune = path_is_within(file_path, "worlds");
            cleanup = [save_started, directory, primary, prune, used_file_names = move(used_file_names), to_file_key, is_mcp_owned, owned_files]() mutable
            {
                if (!prune) return;
                // prefabs on disk reference meshes and materials that no live entity owns,
                // without protecting them a save turns every saved prefab into dangling references
                {
                    auto protect_prefab_references =
                        [&used_file_names, &to_file_key](
                            const string& prefab_path
                        )
                    {
                        pugi::xml_document prefab_document;
                        if (!prefab_document.load_file(prefab_path.c_str()))
                        {
                            throw runtime_error("Cannot inspect prefab: " + prefab_path);
                        }

                        vector<pugi::xml_node> pending =
                        {
                            prefab_document.document_element()
                        };
                        while (!pending.empty())
                        {
                            const pugi::xml_node node = pending.back();
                            pending.pop_back();
                            for (
                                pugi::xml_node child = node.first_child();
                                child;
                                child = child.next_sibling()
                            )
                            {
                                pending.push_back(child);
                            }

                            for (
                                const char* attribute :
                                {
                                    "mesh_path",
                                    "material_path"
                                }
                            )
                            {
                                const string reference =
                                    node.attribute(attribute).as_string();
                                if (!reference.empty())
                                {
                                    used_file_names.insert(
                                        to_file_key(
                                            FileSystem::GetFileNameFromFilePath(
                                                reference
                                            )
                                        )
                                    );
                                }
                            }
                        }
                    };

                    try
                    {
                        auto scan_prefabs = [&](const filesystem::path& folder)
                        {
                            if (!filesystem::exists(folder)) return;
                            if (project_health::detail::IsLink(folder))
                                throw runtime_error("Linked content folder: " + folder.string());
                            for (const auto& entry : filesystem::recursive_directory_iterator(folder))
                            {
                                if (project_health::detail::IsLink(entry.path()))
                                    throw runtime_error("Linked asset: " + entry.path().string());
                                if (entry.is_regular_file() && FileSystem::IsEnginePrefabFile(entry.path().string()))
                                    protect_prefab_references(entry.path().string());
                            }
                        };
                        if (primary)
                        {
                            for (const auto* folder : project_paths::content_folders)
                                scan_prefabs(folder);
                        }
                        else
                        {
                            scan_prefabs(directory);
                        }
                    }
                    catch (const exception& e)
                    {
                        SP_LOG_WARNING(
                            "Failed to scan prefabs for referenced resources: %s",
                            e.what()
                        );
                        return; // Never prune when reference discovery was incomplete.
                    }
                }

                // Only prune explicitly owned resource files. Unlisted assets, sculpt data and caches are untouched.
                vector<string> removed, failures;
                for (const string& name : owned_files)
                {
                    const string existing_file = (filesystem::path(directory) / name).string();
                    // Files created or edited after the snapshot belong to a later edit.
                    error_code time_error;
                    const auto modified = filesystem::last_write_time(existing_file, time_error);
                    if (time_error || modified >= save_started) continue;
                    if (is_mcp_owned(existing_file))
                    {
                        continue;
                    }

                    if (used_file_names.find(to_file_key(FileSystem::GetFileNameFromFilePath(existing_file))) == used_file_names.end())
                    {
                        if (FileSystem::Delete(existing_file))
                        {
                            removed.push_back(
                                existing_file
                            );
                        }
                        else
                        {
                            failures.push_back(
                                existing_file
                            );
                        }
                    }
                }

                // pruning used to be silent, which made deleted resources look like
                // files that never existed
                for (
                    size_t index = 0;
                    index < removed.size();
                    index++
                )
                {
                    if (index == 10)
                    {
                        SP_LOG_INFO(
                            "Pruned %zu more unreferenced resource files",
                            removed.size() - index
                        );
                        break;
                    }

                    SP_LOG_INFO(
                        "Pruned unreferenced resource: %s",
                        removed[index].c_str()
                    );
                }
                {
                    lock_guard<mutex> lock(resource_cleanup_mutex);
                    last_resource_cleanup = move(removed);
                    last_resource_cleanup_failures = move(failures);
                }
            };
        }

        // create document
        auto document = make_shared<pugi::xml_document>();
        auto& doc = *document;
        pugi::xml_node world_node = doc.append_child("World");
        world_resources::WriteOwnedFiles(world_node, owned_files);
        const string stem = FileSystem::GetFileNameWithoutExtensionFromFilePath(file_path);
        const bool use_title = !project_title.empty() && project_paths::resources(stem) == "./";
        world_node.append_attribute("name")        = (use_title ? project_title : stem).c_str();
        world_node.append_attribute("description") = world_description.c_str();
        if (const GpuMemoryBudget budget = GpuMemory::GetLocalBudget(); budget.limit_mib)
        {
            world_node.append_attribute("vram_budget_mib") = budget.limit_mib;
            if (budget.below_mib)
                world_node.append_attribute("vram_budget_below_mib") = budget.below_mib;
        }
        if (geometry_reserve != GeometryBuffer::Capacity{})
        {
            auto reserve = world_node.append_child("GeometryReserve");
            for (size_t i = 0; i < geometry_streams.size(); ++i)
                reserve.append_attribute(geometry_streams[i]) = geometry_reserve[i];
        }
        if (callbacks.save) callbacks.save(world_node);
        auto environment_node = world_node.append_child("Environment");
        Environment::Save(environment_node);

        // console variables (only those explicitly overridden by this world are persisted)
        {
            lock_guard lock(world_cvar_mutex);
            if (!world_console_variables.empty())
            {
                pugi::xml_node cvars_node = world_node.append_child("ConsoleVariables");
                for (const string& cvar_name : world_console_variables)
                {
                    if (cvar_name == "r.fog.debug")
                        continue;
                    optional<string> value = ConsoleRegistry::Get().GetValueAsString(cvar_name);
                    if (!value.has_value())
                    {
                        continue;
                    }

                    pugi::xml_node var_node = cvars_node.append_child("Variable");
                    var_node.append_attribute("name")  = cvar_name.c_str();
                    var_node.append_attribute("value") = value->c_str();
                }
            }
        }

        // entities
        {
            // node
            pugi::xml_node entities_node = world_node.append_child("Entities");

            // get root entities, save them, and they will save their children recursively
            vector<Entity*> root_entities;
            World::GetRootEntities(root_entities);

            // progress tracking
            progress.SetStep("Serializing entities");

            // write entities to node while the world is still owned by this thread
            for (Entity* root : root_entities)
            {
                // transient entities are runtime only, such as skid mark trails, they must never be serialized
                if (root->IsTransient())
                {
                    continue;
                }

                pugi::xml_node entity_node = entities_node.append_child("Entity");
                root->Save(entity_node);
            }

        }

        const float snapshot_ms = timer.GetElapsedTimeMs();
        auto write_snapshot = [progress, file_path, resources = world_file_path_to_resource_directory(file_path, false), document, writes = move(writes), cleanup = move(cleanup), snapshot_ms]() mutable
        {
            progress.SetStep("Writing resources and world");
            const Stopwatch write_timer;
            for (auto& write : writes) write();

            // Commit only a fully written document. A failed write must leave the
            // previous world intact, and cleanup must wait until that commit.
            const string temporary_path = file_path + ".tmp";
            if (!document->save_file(temporary_path.c_str(), " ", pugi::format_indent))
                throw runtime_error("Failed to write world: " + temporary_path);
            filesystem::rename(temporary_path, file_path);
            cleanup();
            const auto cache_result = generated_cache::Maintain(resources);
            if (cache_result.removed) SP_LOG_INFO("Bake cache reclaimed %.1f MB (%llu files)", cache_result.bytes_removed / 1000000.0, static_cast<unsigned long long>(cache_result.removed));
            SP_LOG_INFO("World '%s' saved: snapshot %.2f ms, background work %.2f ms", file_path.c_str(), snapshot_ms, write_timer.GetElapsedTimeMs());
        };

        if (asynchronous)
        {
            ThreadPool::AddTask([write_snapshot = move(write_snapshot)]() mutable {
                SaveStateReset reset;
                try { write_snapshot(); }
                catch (const exception& error) { SP_LOG_ERROR("World save failed: %s", error.what()); }
            });
        }
        else
        {
            write_snapshot();
        }
        return true;
    }

    bool World::LoadFromFile(const string& file_path_)
    {
        if (file_path_.empty())
        {
            return false;
        }

        // Reserve the load and publish progress at the request, before any teardown or job waits.
        WorldIoState expected = WorldIoState::Idle;
        if (!io.state.compare_exchange_strong(expected, WorldIoState::Loading))
        {
            return false;
        }
        io.pending_path = file_path_;
        io.load_timer.Start();
        if (Engine::HasArgument("--record-load") && !Profiler::IsRecording()) Profiler::StartRecording();
        io.pending_progress = ProgressTracker::Begin(ProgressType::World,
            FileSystem::GetFileNameFromFilePath(file_path_), "Finishing previous world work");
        io.pending_frame = Renderer::GetFrameNumber();
        return true;
    }

    bool World::New()
    {
        if (io.state.load(memory_order_acquire) != WorldIoState::Idle)
        {
            return false;
        }

        io.pending_new = true;
        return true;
    }

    bool World::IsLoadingFromFile()
    {
        const auto state = io.state.load(memory_order_acquire);
        return state == WorldIoState::Loading || state == WorldIoState::Preparing || state == WorldIoState::Warming;
    }

    bool World::IsWarmingUp()
    {
        return io.state.load(memory_order_acquire) == WorldIoState::Warming;
    }

    bool World::IsPreparing()
    {
        return io.state.load(memory_order_acquire) == WorldIoState::Preparing;
    }

    void World::ProcessPendingLoad()
    {
        if (io.pending_new || !io.pending_path.empty())
        {
            RenderThread::WaitForIdle();
        }
        if (io.pending_new)
        {
            // workers may still hold resources of the world being cleared
            if (ThreadPool::AreTasksRunning())
            {
                return;
            }

            io.pending_new = false;

            // a pending load tears the world down by itself
            if (io.pending_path.empty())
            {
                // without the geometry reset the global buffer keeps the old world's meshlets
                // after their meshes are freed, and the next gpu cull over it loses the device
                Shutdown();
                GpuMemory::SetLocalBudget({});
                Renderer::ResetWorldGeometry();
                return;
            }
        }

        if (io.pending_path.empty())
        {
            return;
        }

        // The request may arrive after the progress widget has ticked. Give the next
        // complete UI frame time to present it before releasing any old scene resources.
        // Keep pumping frames while workers drain instead of blocking in Shutdown's Flush.
        if (Renderer::GetFrameNumber() <= io.pending_frame + 1 || ThreadPool::AreTasksRunning())
        {
            return;
        }

        const string file_path_ = move(io.pending_path);
        io.pending_path.clear();
        auto load_progress = move(io.pending_progress);
        SP_LOG_INFO("World load: waiting for background jobs %.2f ms", io.load_timer.GetElapsedTimeMs());
        const Stopwatch teardown_timer;

        // ensure prefabs are registered before loading
        if (callbacks.before_load) callbacks.before_load();

        // Shutdown finishes the previous world's handle, so retain the new one locally.
        // shutdown synchronously before async loading
        Shutdown();
        Renderer::ResetWorldGeometry();
        SP_LOG_INFO("World load: teardown and geometry reset %.2f ms", teardown_timer.GetElapsedTimeMs());
        generated_cache::ResetStatistics();

        // publish the loading state now so the progress ui shows this frame instead of only once the worker task starts
        world_progress = move(load_progress);
        world_progress.SetStep("Reading world");

        // copy path for the lambda capture
        string path_copy = file_path_;

        // load asynchronously
        ThreadPool::AddTask([path_copy]()
        {
            // clears the loading state and releases the guard, must run on every exit path
            auto finish = []()
            {
                GpuMemory::SetLocalBudget({});
                geometry_reserve = {};
                world_progress.Finish();
                io.state.store(
                    WorldIoState::Idle,
                    memory_order_release
                );
            };

            try
            {
                file_path  = path_copy;
                world_name = FileSystem::GetFileNameFromFilePath(file_path);

                // start timing
                const Stopwatch timer;

                // load xml document, kept alive until main thread finishes deferred script init
                shared_ptr<pugi::xml_document> doc = make_shared<pugi::xml_document>();
                pugi::xml_parse_result result = doc->load_file(file_path.c_str());
                if (!result)
                {
                    SP_LOG_ERROR("Failed to load XML file: %s", result.description());
                    finish();
                    return;
                }
                io.document = doc;

                // get world node
                pugi::xml_node world_node = doc->child("World");
                if (!world_node)
                {
                    SP_LOG_ERROR("No 'World' node found.");
                    io.document.reset();
                    finish();
                    return;
                }

                // Resource jobs start before the world console variables are applied.
                GpuMemory::SetLocalBudget(read_vram_budget(world_node));
                const auto reserve = world_node.child("GeometryReserve");
                for (size_t i = 0; i < geometry_streams.size(); ++i)
                    geometry_reserve[i] = reserve.attribute(geometry_streams[i]).as_uint();
                generated_cache::OpenPack(GetResourceDirectory());
                generated_cache::LoadChecksumIndex(GetResourceDirectory());
                // Size the first allocation using the same page limit that streaming will see after load.
                const auto pages = world_node.child("ConsoleVariables").find_child_by_attribute("Variable", "name", "r.geometry_page_budget");
                GeometryBuffer::ReserveForWorldLoad(GetResourceDirectory(), geometry_reserve, pages.attribute("value").as_float());

                // deserialize the resources before loading the world (XML), as it references them
                {
                    string directory = world_file_path_to_resource_directory(file_path);
                    const double setup_ms = timer.GetElapsedTimeMs();

                    {
                        vector<string> files;
                        unordered_set<string> resource_paths;
                        auto is_native_sv = [](string_view path) -> bool
                        {
                            const size_t dot = path.rfind('.');
                            if (dot == string_view::npos) return false;
                            const string_view ext = path.substr(dot);
                            auto ieq = [](string_view a, string_view b)
                            {
                                if (a.size() != b.size()) return false;
                                for (size_t i = 0; i < a.size(); ++i)
                                {
                                    char ca = a[i];
                                    if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + ('a' - 'A'));
                                    if (ca != b[i]) return false;
                                }
                                return true;
                            };
                            return ieq(ext, EXTENSION_MESH) || ieq(ext, EXTENSION_TEXTURE) || ieq(ext, EXTENSION_MATERIAL);
                        };
                        const filesystem::path cwd_path = filesystem::current_path();
                        auto normalize_key = [&cwd_path](string_view raw) -> string
                        {
                            filesystem::path p(raw);
                            if (p.is_relative()) p = cwd_path / p;
                            string key = p.lexically_normal().generic_string();
#ifdef _WIN32
                            for (char& c : key)
                            {
                                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
                            }
#endif
                            return key;
                        };
                        // Most resources have explicit paths. Build the legacy filename
                        // index only when an actual name needs resolving.
                        unordered_multimap<string, string> resources_by_name;
                        bool names_indexed = false;
                        auto add_path = [&](const string& path)
                        {
                            if (resource_paths.insert(normalize_key(path)).second) files.push_back(path);
                        };
                        auto add_named = [&](const string& name)
                        {
                            if (name.empty()) return;
                            if (!names_indexed)
                            {
                                for (const char* folder : { "", "meshes/", "materials/", "textures/", "library/meshes/", "library/materials/", "library/textures/" })
                                {
                                    // Root XML files such as game.xml are never material candidates.
                                    if (!*folder && directory == "./") continue;
                                    if (!FileSystem::IsDirectory(directory + folder)) continue;
                                    for (const string& file : FileSystem::GetFilesInDirectory(directory + folder))
                                    {
                                        if (is_native_sv(file))
                                            resources_by_name.emplace(FileSystem::GetFileNameWithoutExtensionFromFilePath(file), file);
                                    }
                                }
                                names_indexed = true;
                            }
                            const auto [begin, end] = resources_by_name.equal_range(name);
                            for (auto it = begin; it != end; ++it) add_path(it->second);
                        };
                        constexpr uintmax_t unknown_size = static_cast<uintmax_t>(-1);
                        unordered_map<string, uintmax_t> dependency_sizes;
                        vector<pair<string, string>> dependencies;
                        unordered_map<string, pugi::xml_document> prefabs;
                        auto queue_dependency = [&](string_view path, string_view fallback = {})
                        {
                            if (path.empty() && fallback.empty()) return;
                            if (!path.empty() && !dependency_sizes.try_emplace(string(path), unknown_size).second && fallback.empty()) return;
                            dependencies.emplace_back(path, fallback);
                        };
                        function<void(pugi::xml_node)> collect_dependencies = [&](pugi::xml_node node)
                        {
                            // Ownership includes retired files awaiting cleanup; it is not a live reference.
                            if (strcmp(node.name(), "OwnedResources") == 0) return;
                            if (strcmp(node.name(), "prefab") == 0)
                            {
                                const string file = node.attribute("file").as_string();
                                if (file.ends_with(".prefab"))
                                {
                                    auto [it, inserted] = prefabs.try_emplace(file);
                                    if (inserted && it->second.load_file(file.c_str()))
                                    {
                                        // Preload file-prefab geometry before sequential entity creation.
                                        for (auto entity : it->second.child("Prefab").children("Entity"))
                                            collect_dependencies(entity);
                                    }
                                }
                            }
                            for (pugi::xml_attribute attribute : node.attributes())
                            {
                                const string_view value(attribute.value());
                                if (is_native_sv(value)) queue_dependency(value);
                                // IResource derives its lookup name from the filename stem.
                                const string_view name(attribute.name());
                                if (!value.empty() && name.size() > 5 && name.ends_with("_name"))
                                {
                                    char path_attr[128];
                                    const size_t stem_len = name.size() - 5;
                                    if (stem_len + 6 <= sizeof(path_attr))
                                    {
                                        memcpy(path_attr, name.data(), stem_len);
                                        memcpy(path_attr + stem_len, "_path", 6);
                                        const string_view saved_path(node.attribute(path_attr).value());
                                        if (is_native_sv(saved_path))
                                        {
                                            queue_dependency(saved_path, value);
                                            continue;
                                        }
                                    }
                                    queue_dependency({}, value);
                                }
                            }
                            for (pugi::xml_node child : node.children()) collect_dependencies(child);
                        };
                        collect_dependencies(world_node);
                        const double scan_ms = timer.GetElapsedTimeMs() - setup_ms;
                        // Probe each unique source once across the pool. Resolve names in
                        // XML order so the same path wins even when an old path is missing.
                        vector<pair<const string, uintmax_t>*> probes;
                        for (auto& item : dependency_sizes) probes.push_back(&item);
                        if (!probes.empty())
                        {
                            ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
                            {
                                for (uint32_t i = first; i < last; ++i)
                                {
                                    error_code error;
                                    probes[i]->second = filesystem::file_size(probes[i]->first, error);
                                }
                            }, static_cast<uint32_t>(probes.size()));
                        }
                        for (const auto& [path, fallback] : dependencies)
                        {
                            if (!path.empty() && dependency_sizes.at(path) != unknown_size) add_path(path);
                            else add_named(fallback);
                        }
                        const double resolve_ms = timer.GetElapsedTimeMs() - setup_ms - scan_ms;

                        // Parse referenced material XMLs in parallel to discover native texture dependencies.
                        vector<string> material_dep_files;
                        map<string, string> missing_material_inputs;
                        for (const string& f : files)
                        {
                            if (FileSystem::IsEngineMaterialFile(f)) material_dep_files.push_back(f);
                        }
                        if (!material_dep_files.empty())
                        {
                            vector<vector<string>> discovered(material_dep_files.size());
                            ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
                            {
                                for (uint32_t i = first; i < last; ++i)
                                {
                                    pugi::xml_document material;
                                    if (!material.load_file(material_dep_files[i].c_str())) continue;
                                    vector<string>& out = discovered[i];
                                    function<void(pugi::xml_node)> scan = [&](pugi::xml_node node)
                                    {
                                        for (pugi::xml_attribute attr : node.attributes())
                                        {
                                            const string_view val(attr.value());
                                            if (is_native_sv(val))
                                            {
                                                out.emplace_back(val);
                                            }
                                            else
                                            {
                                                const string_view attr_name(attr.name());
                                                if (attr_name.size() > 5 && attr_name.ends_with("_name"))
                                                {
                                                    char path_attr[128];
                                                    const size_t stem_len = attr_name.size() - 5;
                                                    if (stem_len + 6 <= sizeof(path_attr))
                                                    {
                                                        memcpy(path_attr, attr_name.data(), stem_len);
                                                        memcpy(path_attr + stem_len, "_path", 6);
                                                        const string_view saved_path(node.attribute(path_attr).value());
                                                        if (is_native_sv(saved_path))
                                                        {
                                                            out.emplace_back(saved_path);
                                                            continue;
                                                        }
                                                    }
                                                    out.emplace_back(string("\1") + string(val));
                                                }
                                            }
                                        }
                                        for (pugi::xml_node child : node.children()) scan(child);
                                    };
                                    scan(material);
                                }
                            }, static_cast<uint32_t>(material_dep_files.size()));
                            for (size_t i = 0; i < discovered.size(); ++i)
                            {
                                for (const string& entry : discovered[i])
                                {
                                    if (!entry.empty() && entry[0] == '\1')
                                    {
                                        add_named(entry.substr(1));
                                    }
                                    else
                                    {
                                        auto [it, inserted] = dependency_sizes.try_emplace(entry, unknown_size);
                                        if (inserted)
                                        {
                                            error_code error;
                                            it->second = filesystem::file_size(entry, error);
                                        }
                                        if (it->second != unknown_size) add_path(entry);
                                        else missing_material_inputs.try_emplace(entry, material_dep_files[i]);
                                    }
                                }
                            }
                        }
                        // Health checks read the same immutable XML and finish before entity
                        // creation. Keep the diagnostic scan off the resource critical path.
                        auto health = ThreadPool::RunDetached([&]
                        {
                            project_health::ReportWorld(file_path, world_node, files, missing_material_inputs);
                        });
                        future<void> car_catalogue;
                        SP_LOG_INFO("World dependencies: %zu native resources referenced (setup %.2f ms, XML scan %.2f ms, file checks %.2f ms, materials %.2f ms)",
                            files.size(), setup_ms, scan_ms, resolve_ms, timer.GetElapsedTimeMs() - setup_ms - scan_ms - resolve_ms);

                        // bucket files by type so we can fan each bucket out across the thread pool
                        // sequential loads here used to dominate world load time on texture heavy scenes
                        vector<string> texture_paths;
                        vector<string> mesh_paths;
                        vector<string> material_paths;
                        texture_paths.reserve(files.size());
                        mesh_paths.reserve(files.size());
                        material_paths.reserve(files.size());

                        for (const string& path : files)
                        {
                            const string file_name =
                                FileSystem::GetFileNameFromFilePath(path);
                            // The material picks the source cache or the legacy packed
                            // file. Eagerly uploading both defeats sharing and streaming.
                            if (project_health::detail::IsPackedTexture(file_name))
                            {
                                continue;
                            }

                            // the terrain reads its own caches while it generates, loading them here as
                            // ordinary resources would build the whole terrain mesh a second time
                            if (
                                file_name.rfind("terrain_cache", 0)      == 0 ||
                                file_name.rfind("terrain_mesh_cache", 0) == 0
                            )
                            {
                                continue;
                            }

                            if (FileSystem::IsEngineTextureFile(path))
                            {
                                texture_paths.push_back(path);
                            }
                            else if (FileSystem::IsEngineMeshFile(path))
                            {
                                mesh_paths.push_back(path);
                            }
                            else if (FileSystem::IsEngineMaterialFile(path))
                            {
                                material_paths.push_back(path);
                            }
                        }

                        // progress counts only what is actually loaded below, counting every file on disk
                        // left the unclassified ones permanently outstanding and pinned the bar under 100 percent
                        uint32_t resource_count = static_cast<uint32_t>(
                            texture_paths.size() + mesh_paths.size() + material_paths.size()
                        );
                        if (resource_count > 0)
                        {
                            world_progress.SetStep("Loading resources");
                        }

                        // pass 1, textures and meshes are independent, fan them out together
                        // ResourceCache::Load uses a per-path in-flight lock so concurrent loads of the same path are deduplicated,
                        // RHI_Texture::PrepareForGpu transitions state via compare_exchange_strong so it is safe across threads
                        {
                            struct ResourceJob
                            {
                                enum class Type : uint8_t { Texture, Mesh, ForeignMesh, ImportMaterial } type;
                                string path;
                                uint64_t size_bytes = 0;
                                uint32_t mesh_flags = 0;

                                int priority() const
                                {
                                    if (type == Type::ImportMaterial) return 2;
                                    if (type == Type::ForeignMesh) return 1;
                                    return 0;
                                }
                            };

                            vector<ResourceJob> jobs;
                            jobs.reserve(texture_paths.size() + mesh_paths.size() + 8);
                            auto add_job = [&jobs](const ResourceJob::Type type, const string& path, const uint32_t mesh_flags = 0)
                            {
                                jobs.push_back({ type, path, 0, mesh_flags });
                            };
                            for (const string& path : texture_paths)
                            {
                                add_job(ResourceJob::Type::Texture, path);
                            }
                            for (const string& path : mesh_paths)
                            {
                                add_job(ResourceJob::Type::Mesh, path);
                            }

                            const size_t native_count = jobs.size();
                            // Include prefab and terrain imports in the initial parallel batch.
                            {
                                unordered_set<string> queued_models;
                                vector<pugi::xml_node> terrains;
                                auto enqueue_car_file = [&](const string& car_file, const bool drivable)
                                {
                                    if (car_file.empty()) return;
                                    pugi::xml_document car_doc;
                                    if (!car_doc.load_file(car_file.c_str())) return;
                                    pugi::xml_node car_node = car_doc.child("car");
                                    if (!car_node) return;
                                    // The first car registers its entire catalogue for the HUD.
                                    // Keep its preset first, as in Car::Create, and finish the
                                    // catalogue before entities or scripts can read the registry.
                                    if (!car_catalogue.valid())
                                    {
                                        car_catalogue = ThreadPool::RunDetached([car_file]
                                        {
                                            if (::car::load_car_file(car_file))
                                                ::car::load_car_directory(FileSystem::GetDirectoryFromFilePath(car_file));
                                        });
                                    }
                                    const uint32_t base_flags = Mesh::GetDefaultFlags() & ~static_cast<uint32_t>(MeshFlags::PostProcessOptimize);
                                    if (pugi::xml_node body_node = car_node.child("body"))
                                    {
                                        const string model = body_node.attribute("model").as_string("");
                                        if (!model.empty() && queued_models.insert(model).second)
                                        {
                                            const uint32_t flags = drivable ? (base_flags | static_cast<uint32_t>(MeshFlags::PreserveSourceGeometry)) : base_flags;
                                            add_job(ResourceJob::Type::ForeignMesh, model, flags);
                                        }
                                    }
                                    if (pugi::xml_node wheels_node = car_node.child("wheels"))
                                    {
                                        const string model = wheels_node.attribute("model").as_string("");
                                        if (!model.empty() && queued_models.insert(model).second)
                                        {
                                            add_job(ResourceJob::Type::ForeignMesh, model, base_flags);
                                        }
                                    }
                                };

                                function<void(pugi::xml_node)> scan_prefabs = [&](pugi::xml_node node)
                                {
                                    for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling())
                                    {
                                        if (string_view(child.name()) == "prefab")
                                        {
                                            const string type = child.attribute("type").as_string("");
                                            const string file = child.attribute("file").as_string("");
                                            if (type == "car" && !file.empty())
                                            {
                                                enqueue_car_file(file, child.attribute("drivable").as_bool(false));
                                            }
                                            else if (auto it = prefabs.find(file); it != prefabs.end())
                                            {
                                                const auto prefab = it->second.child("Prefab").child("prefab");
                                                if (string_view(prefab.attribute("type").value()) == "car")
                                                {
                                                    const bool drivable = child.attribute("drivable").as_bool(prefab.attribute("drivable").as_bool(false));
                                                    enqueue_car_file(prefab.attribute("file").value(), drivable);
                                                }
                                            }
                                        }
                                        else if (string_view(child.name()) == "terrain")
                                        {
                                            terrains.push_back(child);
                                        }
                                        else if (string_view(child.name()) == "Entity")
                                        {
                                            scan_prefabs(child);
                                        }
                                    }
                                };
                                if (pugi::xml_node entities_scan = world_node.child("Entities"))
                                {
                                    scan_prefabs(entities_scan);
                                }
                                // Keep the same import flags as before if a car also uses this model.
                                for (const auto& terrain : terrains)
                                {
                                    WorldHelpers::CollectScatterImports(terrain, [&](const string& path, uint32_t flags)
                                    {
                                        if (queued_models.insert(path).second)
                                            add_job(ResourceJob::Type::ForeignMesh, path, flags);
                                    });
                                }
                            }

                            if (jobs.size() > native_count)
                            {
                                vector<vector<string>> imports(jobs.size() - native_count);
                                ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
                                {
                                    for (uint32_t i = first; i < last; ++i)
                                    {
                                        const auto& job = jobs[native_count + i];
                                        imports[i] = ModelImporter::GetCachedMaterials(job.path, job.mesh_flags);
                                    }
                                }, static_cast<uint32_t>(imports.size()));
                                unordered_set<string> queued_materials;
                                for (const auto& paths : imports)
                                {
                                    for (const auto& path : paths)
                                    {
                                        if (queued_materials.insert(path).second && FileSystem::IsEngineMaterialFile(path))
                                            add_job(ResourceJob::Type::ImportMaterial, path);
                                    }
                                }
                            }

                            if (!jobs.empty())
                            {
                                const uint32_t job_count = static_cast<uint32_t>(jobs.size());
                                // Native files were already probed during discovery. Only additional
                                // imports and name-only references need a filesystem call here.
                                ThreadPool::ParallelLoop([&jobs, &dependency_sizes](uint32_t first, uint32_t last)
                                {
                                    for (uint32_t i = first; i < last; ++i)
                                    {
                                        if (const auto found = dependency_sizes.find(jobs[i].path); found != dependency_sizes.end())
                                        {
                                            if (found->second != unknown_size) jobs[i].size_bytes = found->second;
                                            continue;
                                        }
                                        error_code error;
                                        const uint64_t size = filesystem::file_size(jobs[i].path, error);
                                        if (!error) jobs[i].size_bytes = size;
                                    }
                                }, job_count);

                                // A small glTF can reference a large external binary and hundreds of materials.
                                // Start imports early so they overlap native resource reads.
                                sort(jobs.begin(), jobs.end(), [](const ResourceJob& a, const ResourceJob& b)
                                {
                                    if (a.priority() != b.priority()) return a.priority() > b.priority();
                                    return a.size_bytes > b.size_bytes;
                                });
                                const double discovery_ms = timer.GetElapsedTimeMs();

                                // the loop only decides how many workers take part, each one pulls the next job
                                // from a shared counter so a worker that lands on small files keeps going while
                                // another is still inside a big one, static ranges left most of the pool idle
                                atomic<uint32_t> next_job = 0;
                                vector<shared_ptr<Mesh>> deferred_meshes(job_count);
                                ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
                                {
                                    for (uint32_t i = next_job.fetch_add(1, memory_order_relaxed); i < job_count; i = next_job.fetch_add(1, memory_order_relaxed))
                                    {
                                        if (jobs[i].type == ResourceJob::Type::Texture)
                                        {
                                            if (shared_ptr<RHI_Texture> texture = ResourceCache::Load<RHI_Texture>(jobs[i].path, RHI_Texture_Stream))
                                            {
                                                texture->PrepareForGpu();
                                            }
                                        }
                                        else if (jobs[i].type == ResourceJob::Type::ImportMaterial)
                                        {
                                            // Missing sidecars fall back to regular model import.
                                            if (jobs[i].size_bytes > 0)
                                                ResourceCache::Load<Material>(jobs[i].path);
                                        }
                                        else if (jobs[i].type == ResourceJob::Type::ForeignMesh)
                                        {
                                            ResourceCache::Load<Mesh>(jobs[i].path, jobs[i].mesh_flags);
                                        }
                                        else
                                        {
                                            // Build small meshes while their data is hot. Multi-submesh
                                            // assets can parallelize their parent page builds after the loop.
                                            shared_ptr<Mesh> mesh;
                                            {
                                                struct DeferBuffers
                                                {
                                                    DeferBuffers() { Mesh::SetDeferGpuBuffersOnCurrentThread(true); }
                                                    ~DeferBuffers() { Mesh::SetDeferGpuBuffersOnCurrentThread(false); }
                                                } defer;
                                                mesh = ResourceCache::Load<Mesh>(jobs[i].path);
                                            }
                                            if (mesh && mesh->GetSubMeshCount() >= 4)
                                                deferred_meshes[i] = move(mesh);
                                            else if (mesh)
                                                mesh->CreateGpuBuffers();
                                        }

                                        if (resource_count > 0)
                                        {
                                            world_progress.SetDetail(jobs[i].path);
                                        }
                                    }
                                }, job_count);
                                const double read_ms = timer.GetElapsedTimeMs() - discovery_ms;

                                for (const auto& mesh : deferred_meshes)
                                {
                                    if (mesh) mesh->CreateGpuBuffers();
                                }
                                SP_LOG_INFO("World load: discovery %.2f ms, %u resource jobs %.2f ms, deferred mesh buffers %.2f ms",
                                    discovery_ms, job_count, read_ms, timer.GetElapsedTimeMs() - discovery_ms - read_ms);
                            }
                        }

                        // pass 2, materials reference textures by path so they must run after the texture pass completes
                        if (!material_paths.empty())
                        {
                            atomic<uint32_t> next_material = 0;
                            const uint32_t material_count  = static_cast<uint32_t>(material_paths.size());
                            ThreadPool::ParallelLoop([&material_paths, &next_material, material_count, resource_count](uint32_t, uint32_t)
                            {
                                for (uint32_t i = next_material.fetch_add(1, memory_order_relaxed); i < material_count; i = next_material.fetch_add(1, memory_order_relaxed))
                                {
                                    ResourceCache::Load<Material>(material_paths[i]);

                                    if (resource_count > 0)
                                    {
                                        world_progress.SetDetail(material_paths[i]);
                                    }
                                }
                            }, material_count);
                        }
                        health.get();
                        if (car_catalogue.valid()) car_catalogue.get();
                    }
                }

                SP_LOG_INFO("World load: resources %.2f ms", timer.GetElapsedTimeMs());

                // read metadata
                world_description = world_node.attribute("description").as_string();
                // drop inits a previous load left behind, the load callback may queue this world's own
                {
                    lock_guard lock(io.script_mutex);
                    io.scripts.clear();
                }
                if (callbacks.load) callbacks.load(world_node);
                Environment::Load(world_node);

                // console variables: apply any cvars defined by the world, snapshotting previous values
                // so leaving the world restores the user's preset from spartan.xml (unless the next world defines its own)
                // format:
                //   <ConsoleVariables>
                //     <Variable name="r.restir_pt" value="1" />
                //   </ConsoleVariables>
                restore_world_console_variables();
                // A transport inspection view must not leak into another world.
                cvar_fog_debug.SetValue(0.0f);
                // Each world opts in to its own watermark through its companion script.
                cvar_watermark.SetValue(0.0f);

                auto record_restore_value = [&](const string& canonical_name, const bool persist = true)
                {
                    lock_guard lock(world_cvar_mutex);
                    const bool already_recorded = any_of(
                        world_console_variable_restore.begin(),
                        world_console_variable_restore.end(),
                        [&canonical_name](const pair<string, string>& entry) { return entry.first == canonical_name; }
                    );
                    if (!already_recorded)
                    {
                        if (optional<string> previous = ConsoleRegistry::Get().GetValueAsString(canonical_name))
                        {
                            world_console_variable_restore.emplace_back(canonical_name, *previous);
                        }
                    }
                    if (persist && find(world_console_variables.begin(), world_console_variables.end(), canonical_name) == world_console_variables.end())
                    {
                        world_console_variables.emplace_back(canonical_name);
                    }
                };

                // Reset world lighting, grading and vegetation on load. Track them
                // even on older worlds so edits in Render Options survive saving.
                for (const char* name : { "r.atmosphere.mist_density", "r.atmosphere.mist_height",
                                         "r.atmosphere.ground_mist", "r.atmosphere.mist_variation",
                                         "r.atmosphere.cloud_motion",
                                         "r.grade.exposure", "r.grade.local_exposure", "r.grade.warmth", "r.grade.tint", "r.grade.contrast",
                                         "r.grade.highlights", "r.grade.saturation", "r.grass_dryness" })
                {
                    if (ConsoleVariable* cvar = ConsoleRegistry::Get().Find(name))
                    {
                        record_restore_value(string(cvar->m_name));
                        *cvar->m_value_ptr = cvar->m_default_value;
                    }
                }
                if (pugi::xml_node cvars_node = world_node.child("ConsoleVariables"))
                {
                    // Expand the legacy override first. Saving and restoring each group separately
                    // preserves mixed user settings and gives explicit group overrides precedence.
                    const char* legacy_shadows = nullptr;
                    for (pugi::xml_node variable : cvars_node.children("Variable"))
                    {
                        if (string_view(variable.attribute("name").as_string()) == "r.ray_traced_shadows")
                        {
                            legacy_shadows = variable.attribute("value").as_string();
                        }
                    }
                    if (legacy_shadows)
                    {
                        record_restore_value("r.ray_traced_sun_shadows");
                        record_restore_value("r.ray_traced_local_shadows");
                        ConsoleRegistry::Get().SetValueFromString("r.ray_traced_shadows", legacy_shadows);
                    }
                    const char* previous_reflections = nullptr;
                    const char* specular             = nullptr;
                    for (pugi::xml_node var_node = cvars_node.child("Variable"); var_node; var_node = var_node.next_sibling("Variable"))
                    {
                        const char* name  = var_node.attribute("name").as_string();
                        const char* value = var_node.attribute("value").as_string();

                        if (string_view(name) == "r.fog.debug" || string_view(name) == "r.ray_traced_shadows")
                        {
                            continue;
                        }
                        if (name && name[0] != '\0')
                        {
                            // Canonicalize legacy fog names; old worlds keep their
                            // exact mist values and save with the human-facing names.
                            const ConsoleVariable* cvar = ConsoleRegistry::Get().Find(name);
                            const string canonical_name = cvar ? string(cvar->m_name) : string(name);
                            // Capture the complete coupled state before a callback updates a sibling.
                            if (canonical_name == "r.ray_traced_reflections" || canonical_name == "r.split_rc.specular" || canonical_name == "r.split_rc.previous_reflections")
                            {
                                for (const char* sibling : { "r.split_rc.previous_reflections", "r.split_rc.specular", "r.ray_traced_reflections" })
                                {
                                    record_restore_value(sibling, false);
                                }
                            }
                            record_restore_value(canonical_name);
                            if (canonical_name == "r.split_rc.previous_reflections")
                            {
                                previous_reflections = value;
                            }
                            else if (canonical_name == "r.split_rc.specular")
                            {
                                specular = value;
                            }
                            else
                            {
                                ConsoleRegistry::Get().SetValueFromString(name, value);
                            }
                        }
                    }
                    if (specular)
                    {
                        ConsoleRegistry::Get().SetValueFromString("r.split_rc.specular", specular);
                    }
                    if (previous_reflections)
                    {
                        ConsoleRegistry::Get().SetValueFromString("r.split_rc.previous_reflections", previous_reflections);
                    }
                }

                // entities
                {
                    // get node
                    pugi::xml_node entities_node = world_node.child("Entities");
                    if (!entities_node)
                    {
                        SP_LOG_ERROR("No 'Entities' node found.");
                        io.document.reset();
                        finish();
                        return;
                    }

                    // Flatten in parent-first order so component loads see the complete transform.
                    // parent_index is into this same vector, UINT32_MAX means root
                    struct FlatEntity
                    {
                        pugi::xml_node node;
                        uint32_t parent_index = UINT32_MAX;
                    };

                    vector<FlatEntity> flat_entities;
                    {
                        function<void(pugi::xml_node, uint32_t)> collect = [&](pugi::xml_node node, uint32_t parent_index)
                        {
                            const uint32_t index = static_cast<uint32_t>(flat_entities.size());
                            flat_entities.push_back({ node, parent_index });

                            for (pugi::xml_node child = node.child("Entity"); child; child = child.next_sibling("Entity"))
                            {
                                collect(child, index);
                            }
                        };

                        for (pugi::xml_node entity_node = entities_node.child("Entity"); entity_node; entity_node = entity_node.next_sibling("Entity"))
                        {
                            collect(entity_node, UINT32_MAX);
                        }
                    }

                    // progress tracking
                    uint32_t entity_count = static_cast<uint32_t>(flat_entities.size());
                    world_progress.SetStep("Loading entities");

                    // defer script lua execution, lua is single threaded and cannot run across the worker threads below
                    io.defer_scripts.store(true, memory_order_release);

                    // keep this sequential on the load worker, component Initialize/Load is not safe
                    // across the pool (audio cache, water gpu buffers, renderer ocean state)
                    vector<Entity*> loaded_entities(entity_count, nullptr);
                    if (entity_count > 0)
                    {
                        for (uint32_t i = 0; i < entity_count; i++)
                        {
                            Entity* entity = World::CreateEntity();
                            const Stopwatch entity_timer;
                            const uint32_t parent_index = flat_entities[i].parent_index;
                            if (parent_index != UINT32_MAX)
                            {
                                SP_ASSERT(parent_index < i && loaded_entities[parent_index]);
                                entity->SetParent(loaded_entities[parent_index]);
                            }
                            entity->Load(flat_entities[i].node, false);
                            if (entity_timer.GetElapsedTimeMs() > 100.0)
                            {
                                SP_LOG_INFO("World load: entity '%s' %.2f ms", entity->GetObjectName().c_str(), entity_timer.GetElapsedTimeMs());
                            }
                            loaded_entities[i] = entity;
                            world_progress.SetFraction(static_cast<float>(i + 1) / static_cast<float>(entity_count));
                        }
                    }

                    // leave entities in entities_pending, only the main thread may publish into the live vector
                }

                // report time
                SP_LOG_INFO("World \"%s\" has been loaded. Duration %.2f ms", file_path.c_str(), timer.GetElapsedTimeMs());

                // hand off publish + deferred script init to World::Tick, loading stays up until that finishes
                io.ready_for_commit.store(true, memory_order_release);
            }
            catch (const exception& error)
            {
                SP_LOG_ERROR("World load failed: %s", error.what());
                io.document.reset();
                finish();
            }
        });
    }


    World::EntityBatch::EntityBatch() : previous(entity_batch) { entity_batch = this; }
    World::EntityBatch::~EntityBatch()
    {
        entity_batch = previous;
        // Deletion happens outside entity_access_mutex, just like normal removal.
        for (Entity* entity : entities) delete entity;
    }

    void World::EntityBatch::Commit()
    {
        if (previous)
        {
            previous->entities.insert(previous->entities.end(), entities.begin(), entities.end());
        }
        else
        {
            lock_guard lock(entity_access_mutex);
            entities_pending.insert(entities_pending.end(), entities.begin(), entities.end());
            resolve = true;
        }
        entities.clear();
    }

    Entity* World::CreateEntity()
    {
        lock_guard lock(entity_access_mutex);

        Entity* entity = new Entity();
        // worker builders use EntityBatch; main-thread creation is published at the next drain
        if (entity_batch) entity_batch->entities.push_back(entity);
        else entities_pending.push_back(entity);
        resolve = true;


        return entity;
    }

    Entity* World::CreateTransientEmitter(Entity* parent, const char* name)
    {
        const bool append = collect_tick_edits && !entity_batch && !resolve;
        Entity* entity = append ? new Entity() : CreateEntity();
        entity->SetObjectName(name);
        entity->SetTransient(true);
        entity->SetParent(parent);
        attaching_view_component = append;
        entity->AddComponent<ParticleSystem>();
        attaching_view_component = false;
        if (append)
        {
            lock_guard lock(entity_access_mutex);
            entities_pending.push_back(entity);
        }
        return entity;
    }

    Entity* World::CreateTerrainDetail(Entity* terrain, const string& name)
    {
        const bool append = streaming_detail && !entity_batch && !resolve;
        Entity* child = append ? new Entity() : CreateEntity();
        child->SetObjectName(name);
        child->SetTransient(true);
        child->SetParent(terrain);
        ProcessPendingAdditions();
        if (append)
        {
            // The new render is private until its component is initialized.
            // A worker publishing another batch still requests a full resolve.
            attaching_view_component = true;
            child->AddComponent<Render>();
            attaching_view_component = false;
            lock_guard lock(entity_access_mutex);
            entities_by_id[child->GetObjectId()] = child;
            entities.push_back(child);
            invalidate_entity_tags(child);
            detail_additions.push_back(child->GetObjectId());
        }
        return child;
    }

    void World::AttachTerrainCollision(Entity* child)
    {
        const bool incremental = streaming_detail && !entity_batch && !resolve &&
            child->IsTransient() && child->GetComponentCount() == 1 && child->GetComponent<Render>();
        attaching_detail_collision = incremental;
        Physics* physics = child->AddComponent<Physics>();
        physics->SetUseConvexHull(false);
        physics->SetBodyType(BodyType::Mesh);
        // The terrain queue has already selected one nearby chunk for this frame.
        // Finish deferred creation here so crossing the generic preparation radius
        // cannot trigger a whole row of pending cooks at once.
        if (streaming_detail && physics->NeedsRunningPreTick())
            physics->Rebuild();
        attaching_detail_collision = false;
        if (incremental)
        {
            if (physics->StreamsCollision() && physics->GetBodyType() == BodyType::Mesh)
                detail_collisions.push_back(child->GetObjectId());
            else
                resolve = true;
        }
    }

    bool World::IsDeferringScriptInit()
    {
        return io.defer_scripts.load(memory_order_acquire);
    }

    void World::AddDeferredScriptInit(int order, function<void()>&& init)
    {
        lock_guard lock(io.script_mutex);
        io.scripts.emplace_back(order, std::move(init));
    }

    bool World::EntityExists(Entity* entity)
    {
        SP_ASSERT_MSG(entity != nullptr, "Entity is null");

        return GetEntityById(entity->GetObjectId()) != nullptr;
    }

    void World::RemoveEntity(Entity* entity_to_remove)
    {
        SP_ASSERT_MSG(entity_to_remove != nullptr, "Entity is null");

        lock_guard<mutex> lock(entity_access_mutex);

        const bool terrain_child = streaming_detail && entity_to_remove->GetParent() &&
            entity_to_remove->GetParent()->GetComponent<Terrain>();
        // remove the entity and all of its children
        {
            // get the root entity and its descendants
            vector<Entity*> entities_to_remove;
            entities_to_remove.push_back(entity_to_remove); // add the root entity
            entity_to_remove->GetDescendants(&entities_to_remove); // get descendants

            // keep track of the local camera pointer so we don't have a dangling pointer
            if (find(entities_to_remove.begin(), entities_to_remove.end(), camera) != entities_to_remove.end())
            {
                camera = nullptr;
            }
            if (find(entities_to_remove.begin(), entities_to_remove.end(), camera_override) != entities_to_remove.end())
            {
                camera_override = nullptr;
            }

            // create a set containing the object ids of entities to remove
            set<uint64_t> ids_to_remove;
            for (Entity* entity : entities_to_remove)
            {
                ids_to_remove.insert(entity->GetObjectId());
            }

            // defer removal
            pending_remove.insert(ids_to_remove.begin(), ids_to_remove.end());
            play.CancelStarts(ids_to_remove);

            // detach from parent so it won't hold a dangling pointer after deferred deletion
            if (Entity* parent = entity_to_remove->GetParent())
            {
                parent->RemoveChild(entity_to_remove, false);
            }
        }

        // An interior terrain chunk cannot shrink the world bounds. Its
        // streamed static collision stays registered until normal destruction.
        if (terrain_child && !resolve && entity_to_remove->IsTransient() &&
            !entity_to_remove->HasTag("terrain_canopy") && !entity_to_remove->HasTag("terrain_scrub") &&
            entity_to_remove->GetObjectName().starts_with("terrain_detail_") &&
            entity_to_remove->GetChildrenCount() == 0 && entity_to_remove->CanTickWithParallelRender())
        {
            Render* render = entity_to_remove->GetComponent<Render>();
            Physics* physics = entity_to_remove->GetComponent<Physics>();
            if (render && (!physics || (physics->StreamsCollision() && physics->GetBodyType() != BodyType::Custom)))
            {
                const BoundingBox& box = render->GetBoundingBox();
                const Vector3 low = box.GetMin() - bounding_box.GetMin();
                const Vector3 high = bounding_box.GetMax() - box.GetMax();
                if (low.x > 0 && low.y > 0 && low.z > 0 && high.x > 0 && high.y > 0 && high.z > 0)
                {
                    detail_removals.push_back(entity_to_remove->GetObjectId());
                    return;
                }
            }
        }
        resolve = true;
    }

    bool World::CancelPendingRemoval(Entity* entity)
    {
        if (!entity) return false;
        lock_guard<mutex> lock(entity_access_mutex);
        if (!pending_remove.count(entity->GetObjectId())) return false;
        vector<Entity*> descendants;
        entity->GetDescendants(&descendants);
        descendants.push_back(entity);
        for (auto descendant : descendants) pending_remove.erase(descendant->GetObjectId());
        resolve = true;
        return true;
    }

    void World::RemoveEntityImmediate(Entity* entity_to_remove)
    {
        // Main thread only; EntityRemoving lets owners release external references.
        SP_ASSERT_MSG(entity_to_remove != nullptr, "Entity is null");
        SP_ASSERT_MSG(!ProgressTracker::IsLoading(), "Immediate delete is unsafe during world loading");

        RenderThread::WaitForIdle();
        unique_lock<mutex> lock(entity_access_mutex);

        // get the entity and all of its descendants
        vector<Entity*> entities_to_remove;
        entities_to_remove.push_back(entity_to_remove);
        entity_to_remove->GetDescendants(&entities_to_remove);

        set<uint64_t> ids_to_remove;
        for (Entity* entity : entities_to_remove)
            ids_to_remove.insert(entity->GetObjectId());
        play.CancelStarts(ids_to_remove);

        if (play.IsActive())
        {
            lock.unlock();
            play.CaptureDeletedAuthored(entities_to_remove, ids_to_remove);
            lock.lock();
        }

        // detach from the parent before deleting, re-acquiring here would keep the
        // doomed entity in the list because it is still part of the world
        if (Entity* parent = entity_to_remove->GetParent())
        {
            parent->RemoveChild(entity_to_remove, false);
        }

        // remove and delete immediately
        for (Entity* entity : entities_to_remove)
        {
            uint64_t id = entity->GetObjectId();

            // any child that outlives this entity must not keep a freed parent
            const vector<Entity*> children = entity->GetChildren();
            for (Entity* child : children)
            {
                const bool child_survives =
                    child &&
                    find(
                        entities_to_remove.begin(),
                        entities_to_remove.end(),
                        child
                    ) == entities_to_remove.end();
                if (child_survives)
                {
                    child->ClearParent();
                }
            }

            // remove from entities vector
            auto it = find(entities.begin(), entities.end(), entity);
            if (it != entities.end())
            {
                Renderer::ResetSceneChanges();
                entities.erase(it);
            }

            std::erase(entities_pending, entity);
            untrack_entity(entity);

            pending_remove.erase(id);

        }

        resolve = true;
        lock.unlock();
        for (Entity* entity : entities_to_remove)
        {
            SP_FIRE_EVENT_DATA(EventType::EntityRemoving, static_cast<void*>(entity));
            delete entity;
        }
    }

    void World::GetRootEntities(vector<Entity*>& entities_out)
    {
        lock_guard<mutex> lock(entity_access_mutex);

        entities_out.clear();
        entities_out.reserve(entities.size() + entities_pending.size());

        // include committed entities
        for (Entity* entity : entities)
        {
            if (!entity->GetParent())
            {
                entities_out.emplace_back(entity);
            }
        }

        // also include entities that are still pending, important during world loading when prefabs reference entities that haven't been drained yet
        for (Entity* entity : entities_pending)
        {
            if (!entity->GetParent())
            {
                entities_out.emplace_back(entity);
            }
        }
    }

    void World::MoveEntityToIndex(Entity* entity, uint32_t index)
    {
        if (!entity)
        {
            return;
        }

        lock_guard<mutex> lock(entity_access_mutex);

        // find the entity in the list
        auto it = find(entities.begin(), entities.end(), entity);
        if (it == entities.end())
        {
            return;
        } // entity not found

        // get current position before removing
        uint32_t current_index = static_cast<uint32_t>(distance(entities.begin(), it));

        // remove from current position
        entities.erase(it);

        // adjust target index if the entity was before the target position
        // (removing it shifts all subsequent indices down by 1)
        if (current_index < index && index > 0)
        {
            index--;
        }

        // clamp index to valid range
        if (index > entities.size())
        {
            index = static_cast<uint32_t>(entities.size());
        }

        // insert at new position
        entities.insert(entities.begin() + index, entity);
        invalidate_entity_tags(entity);
        resolve = true;
    }

    void World::MoveRootEntityNear(Entity* entity_to_move, Entity* target_entity, bool insert_after)
    {
        if (!entity_to_move || !target_entity)
        {
            return;
        }

        // both must be root entities (no parent)
        if (entity_to_move->GetParent() || target_entity->GetParent())
        {
            return;
        }

        lock_guard<mutex> lock(entity_access_mutex);

        // find and remove the entity to move
        auto move_it = find(entities.begin(), entities.end(), entity_to_move);
        if (move_it == entities.end())
        {
            return;
        }
        entities.erase(move_it);
        invalidate_entity_tags(entity_to_move);

        // find the target entity's position (after removal of entity_to_move)
        auto target_it = find(entities.begin(), entities.end(), target_entity);
        if (target_it == entities.end())
        {
            // target not found, put entity_to_move back at end
            entities.push_back(entity_to_move);
            resolve = true;
            return;
        }

        // insert before or after the target
        if (insert_after)
        {
            ++target_it;
        }

        entities.insert(target_it, entity_to_move);
        resolve = true;
    }

    // Caller holds entity_access_mutex.
    static Entity* find_published_or_pending_entity(const uint64_t id)
    {
        const auto found = entities_by_id.find(id);
        if (found != entities_by_id.end()) return found->second;

        // entities created this frame are not drained yet, a lookup that misses them
        // makes callers think their own freshly created entity died
        for (const auto& entity : entities_pending)
        {
            if (entity && entity->GetObjectId() == id)
            {
                return entity;
            }
        }

        return nullptr;
    }

    Entity* World::GetEntityById(const uint64_t id)
    {
        // A builder may resolve its own unpublished hierarchy, other threads cannot.
        for (EntityBatch* batch = entity_batch; batch; batch = batch->previous)
            for (Entity* entity : batch->entities)
                if (entity->GetObjectId() == id) return entity;
        lock_guard<mutex> lock(entity_access_mutex);
        return find_published_or_pending_entity(id);
    }

    void World::GetEntitiesById(std::span<const uint64_t> ids, vector<Entity*>& result)
    {
        result.resize(ids.size());
        if (ids.empty()) return;
        if (entity_batch)
        {
            for (size_t i = 0; i < ids.size(); ++i)
                result[i] = GetEntityById(ids[i]);
            return;
        }

        lock_guard<mutex> lock(entity_access_mutex);
        for (size_t i = 0; i < ids.size(); ++i)
            result[i] = find_published_or_pending_entity(ids[i]);
    }

    const vector<Entity*>& World::GetEntities()
    {
        return entities;
    }

    uint64_t World::GetTreeTagRevision()
    {
        return tree_tag_revision.load(memory_order_relaxed);
    }

    uint64_t World::GetAuthoredRevision()
    {
        return authored_revision.load(memory_order_relaxed);
    }

    World::RuntimeScope::RuntimeScope()
    {
        runtime_scopes++;
    }

    World::RuntimeScope::~RuntimeScope()
    {
        runtime_scopes--;
    }

    void World::NotifyAuthoredChanged()
    {
        if (runtime_scopes > 0)
        {
            return;
        }
        authored_revision.fetch_add(1, memory_order_relaxed);
    }

    void World::NotifyTagChanged(const string& tag)
    {
        // Track publication and removal as well as edits, even before the first cached query.
        if (tag == "terrain_tree" || tag == "breakable_tree")
            tree_tag_revision.fetch_add(1, memory_order_relaxed);
        if (tag.starts_with("building_") || tag.starts_with("street_") || tag == "world_layer")
            authored_revision.fetch_add(1, memory_order_relaxed);

        // Worker-built entities can acquire tags before publication. Only the
        // owner accesses result vectors, workers may invalidate metadata.
        if (!have_tag_queries.load(memory_order_relaxed)) return;
        lock_guard lock(tag_query_mutex);
        for (auto& query : tag_queries)
            if (query.valid && query.Accepts(tag)) query.valid = false;
    }

    const vector<Entity*>& World::GetEntitiesWithTag(const string& tag, bool prefix)
    {
        TagQuery* query = nullptr;
        {
            lock_guard lock(tag_query_mutex);
            for (auto& entry : tag_queries)
            {
                if (!entry.valid) query = &entry;
                else if (entry.prefix == prefix && entry.tag == tag) return entry.matches;
            }
            if (!query) query = &tag_queries[next_tag_query++ % tag_queries.size()];
            query->tag = tag;
            query->prefix = prefix;
            query->valid = true;
            have_tag_queries.store(true, memory_order_relaxed);
        }

        // Search cold queries in contiguous ranges and publish in world order.
        array<vector<Entity*>, 16> batches;
        const uint32_t count = entities.size() >= 4096 ? static_cast<uint32_t>(batches.size()) : 1u;
        auto scan = [&](uint32_t first, uint32_t last)
        {
            const size_t end = entities.size() * last / count;
            auto& matches = batches[first];
            for (size_t i = entities.size() * first / count; i < end; ++i)
            {
                Entity* entity = entities[i];
                if (!entity) continue;
                for (const string& value : entity->GetTags())
                {
                    if (!query->Accepts(value)) continue;
                    matches.push_back(entity);
                    break;
                }
            }
        };
        if (count > 1) ThreadPool::ParallelLoop(scan, count);
        else scan(0, count);
        query->matches.clear();
        for (const auto& batch : batches)
            query->matches.insert(query->matches.end(), batch.begin(), batch.end());
        return query->matches;
    }

    const vector<Entity*>& World::GetTerrainCandidates()
    {
        // During loading and edits a newly published component can be queried before resolve.
        return resolve ? entities : views.terrains;
    }

    const vector<Entity*>& World::GetAmbientCandidates()
    {
        return resolve ? entities : views.ambient;
    }

    const vector<Entity*>& World::GetEntitiesLights()
    {
        return views.lights;
    }

    void World::NotifyCollisionChanged(Entity* entity)
    {
        lock_guard lock(collision_dirty_mutex);
        collision_dirty->entities.insert(entity);
    }

    void World::NotifyRenderBoundsChanged(Render* render)
    {
        lock_guard lock(render_bounds_mutex);
        render_bounds_pending.push_back(render);
    }

    void World::InvalidateRenderSceneData()
    {
        if (attaching_view_component) return;
        views.render_dirty.store(true, memory_order_relaxed);
    }

    void World::InvalidateEntityViews()
    {
        if (attaching_view_component || attaching_detail_collision) return;
        views.render_dirty.store(true, memory_order_relaxed);
        resolve = true;
    }

    void World::InvalidateNonRenderEntityViews()
    {
        if (attaching_detail_collision) return;
        resolve = true;
    }

    void World::InvalidatePhysicsViews(Entity* entity, bool streaming_only)
    {
        if (attaching_detail_collision || resolve) return;
        // Only small live edits on the tick thread qualify. A parent's mobility
        // also affects how the spatial index classifies its descendants.
        if (!collect_tick_edits || entity_batch || !entity || physics_edits.size() >= 8 ||
            (!streaming_only && entity->HasChildren()))
        {
            resolve = true;
            return;
        }
        physics_edits.push_back({entity->GetObjectId(), streaming_only});
    }

    const vector<const RenderSceneData*>& World::GetRenderSceneData()
    {
        // Read on the owner thread before dispatch. Component construction/destruction
        // may invalidate this from a loader, but workers never resize the published view.
        if (views.render_dirty.exchange(false, memory_order_relaxed))
        {
            render_spatial_rebuild = true;
            views.render_followups.clear();
            views.render_data.clear();
            views.render_ids.clear();
            views.render_data.reserve(views.render.size());
            for (Entity* entity : views.render)
                if (Render* render = entity->GetComponent<Render>())
                {
                    views.render_data.push_back(&render->GetSceneData());
                    views.render_ids.push_back(render->GetObjectId());
                    if (!entity->CanTickWithParallelRender()) views.render_followups.push_back(entity);
                }
        }
        return views.render_data;
    }

    const vector<Entity*>& World::GetEntitiesWithRender()
    {
        return views.render;
    }

    const vector<Entity*>& World::GetEntitiesWithIcon()
    {
        return views.icons;
    }

    const vector<Entity*>& World::GetEntitiesWithParticles()
    {
        return views.particles;
    }

    const vector<Entity*>& World::GetRaceDriverCandidates()
    {
        // The HUD runs in PreTick, before pending component changes are resolved.
        return resolve ? GetEntities() : views.race_drivers;
    }

    const vector<Entity*>& World::GetEntitiesWithVolume()
    {
        return views.volumes;
    }

    bool World::IsPlayBooting()
    {
        return play.IsStarting() || (Engine::IsFlagSet(EngineMode::Playing) && !play.IsActive());
    }

    const string& World::GetName()
    {
        return world_name;
    }

    const string& World::GetDisplayName()
    {
        return project_title.empty() ? world_name : project_title;
    }

    const string& World::GetFilePath()
    {
        return file_path;
    }

    void World::SetFilePath(const string& path)
    {
        project_title.clear();
        file_path  = path;
        world_name = FileSystem::GetFileNameFromFilePath(file_path);
    }

    BoundingBox& World::GetBoundingBox()
    {
        return bounding_box;
    }

    Camera* World::GetCamera()
    {
        if (camera_override && camera_override->GetActive())
        {
            if (Camera* component = camera_override->GetComponent<Camera>())
            {
                return component;
            }
        }

        return GetGameplayCamera();
    }

    Camera* World::GetGameplayCamera()
    {
        return camera ? camera->GetComponent<Camera>() : nullptr;
    }

    void World::SetActiveCamera(Entity* entity, float focus_distance, float exposure_bias)
    {
        camera_override = entity;
        camera_focus_distance = focus_distance;
        camera_exposure_bias = std::clamp(exposure_bias, -10.f, 10.f);
    }

    float World::GetCameraExposureBias()
    {
        return camera_override ? camera_exposure_bias : 0.f;
    }

    float World::GetCameraFocusDistance()
    {
        return camera_override ? camera_focus_distance : 0.0f;
    }

    Entity* World::GetActiveCameraOverride()
    {
        return camera_override;
    }

    Light* World::GetDirectionalLight()
    {
        return light ? light->GetComponent<Light>() : nullptr;
    }

    float World::GetDaylightIlluminance()
    {
        Light* sun = GetDirectionalLight();
        if (!sun || !sun->GetEntity()->GetActive())
        {
            return 0.0f;
        }

        const Color transmission       = sun->GetColorEffective();
        const float luminance          = 0.2126f * transmission.r + 0.7152f * transmission.g + 0.0722f * transmission.b;
        const float clouds             = Environment::GetCloudCoverageEffective();
        const float cloud_transmission = 1.0f - 0.75f * clouds * clouds * clouds;
        return cloud_transmission * sun->GetIntensityPhotometric() * luminance * max(0.0f, -sun->GetEntity()->GetForward().y);
    }

    uint32_t World::GetLightCount()
    {
        return static_cast<uint32_t>(views.lights.size());
    }

    uint32_t World::GetAudioSourceCount()
    {
        return audio_source_count;
    }

    float World::GetTimeOfDay(bool use_real_world_time)
    {
        return Environment::GetTimeOfDay(use_real_world_time);
    }

    void World::SetTimeOfDay(float time_of_day)
    {
        if (time_of_day < 0.0f)
        {
            time_of_day = 0.0f;
        }
        else if (time_of_day > 1.0f)
        {
            time_of_day = 1.0f;
        }
        Environment::SetTimeOfDay(time_of_day);
    }

    EnvironmentState World::GetEnvironment()
    {
        Light* light = GetDirectionalLight();
        return Environment::Evaluate(light && light->GetFlag(LightFlags::DayNightCycle) && light->GetFlag(LightFlags::RealTimeCycle),
            Environment::GetCloudCoverageEffective(), GetWind().Length());
    }

    const Vector3& World::GetWind()
    {
        return Environment::GetWind();
    }

    Vector3 World::SampleWind(const Vector3& position, float time)
    {
        return Environment::SampleWind(position, time);
    }

    void World::SetWind(const Vector3& wind) { Environment::SetWind(wind); }

    float World::GetPuddliness()
    {
        return Environment::GetPuddliness();
    }

    void World::SetPuddliness(float value) { Environment::SetPuddliness(value); }

    const Vector2& World::GetCloudSeedOffset()
    {
        return Environment::GetCloudSeedOffset();
    }

    const string& World::GetDescription()
    {
        return world_description;
    }

    void World::SetDescription(const string& description)
    {
        world_description = description;
    }

    void World::SetCallbacks(const WorldCallbacks& value)
    {
        callbacks = value;
    }

    bool World::ReadMetadata(const string& world_file_path, WorldMetadata& metadata)
    {
        // the name and description sit on the root tag, so only its opening tag is parsed, a whole world can be megabytes
        {
            ifstream file(world_file_path, ios::binary);
            string head(64 * 1024, '\0');
            file.read(head.data(), static_cast<streamsize>(head.size()));
            head.resize(static_cast<size_t>(file.gcount()));

            size_t tag_begin = head.find("<World");
            while (tag_begin != string::npos && tag_begin + 6 < head.size() && !isspace(static_cast<unsigned char>(head[tag_begin + 6])) && head[tag_begin + 6] != '>' && head[tag_begin + 6] != '/')
            {
                tag_begin = head.find("<World", tag_begin + 6);
            }

            const size_t tag_end = tag_begin == string::npos ? string::npos : head.find('>', tag_begin);
            if (tag_end != string::npos)
            {
                // a '>' inside an attribute value cuts the tag short, the parse below then fails and the full load runs instead
                string root = head.substr(tag_begin, tag_end - tag_begin + 1);
                if (root[root.size() - 2] != '/')
                {
                    root.insert(root.size() - 1, "/");
                }

                pugi::xml_document doc;
                if (doc.load_string(root.c_str()))
                {
                    if (pugi::xml_node world_node = doc.child("World"))
                    {
                        metadata.file_path   = world_file_path;
                        metadata.name        = world_node.attribute("name").as_string();
                        metadata.description = world_node.attribute("description").as_string();
                        metadata.vram_budget = read_vram_budget(world_node);
                        return true;
                    }
                }
            }
        }

        // load xml document
        pugi::xml_document doc;
        pugi::xml_parse_result result = doc.load_file(world_file_path.c_str());
        if (!result)
        {
            SP_LOG_ERROR("Failed to load world file for metadata: %s", result.description());
            return false;
        }

        // get world node
        pugi::xml_node world_node = doc.child("World");
        if (!world_node)
        {
            SP_LOG_ERROR("No 'World' node found in: %s", world_file_path.c_str());
            return false;
        }

        // read metadata
        metadata.file_path   = world_file_path;
        metadata.name        = world_node.attribute("name").as_string();
        metadata.description = world_node.attribute("description").as_string();
        metadata.vram_budget = read_vram_budget(world_node);

        return true;
    }
}
