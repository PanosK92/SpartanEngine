/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================================
#include "pch.h"
#include "../rendering/resources/geometry_buffer.h"
#include "../rendering/renderer_internal.h"
#include "../rendering/render_thread.h"
#include "../world/entity.h"
#include "../world/components/render.h"
#include "../world/components/camera.h"
#include "../geometry/mesh.h"
#include "mcp_commands.h"
#include "mcp_commands_common.h"
#include "../commands/console/console_commands.h"
#include "../core/settings.h"
#include "../logging/log.h"
#include "../profiling/profiler.h"
#include "../profiling/profiler_trace.h"
#include "../memory/allocator.h"
#include "../memory/frame_allocator.h"
#include "../memory/gpu_memory.h"
#include "../world/world.h"
#include "../resource/resource_cache.h"
#include "../rhi/buffer.h"
#include "../rhi/device.h"
#include "../rhi/shader.h"
#include "../rendering/renderer.h"
#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <unordered_map>
//==============================================

#include "mcp_command_groups.h"

namespace spartan::mcp_diagnostics
{
    using namespace mcp_common;
        std::string cvar_type(const CVarVariant& value)
        {
            return std::visit([]<typename T>(const T&) -> std::string
            {
                if constexpr (std::is_same_v<T, int32_t>)
                {
                    return "int";
                }
                else if constexpr (std::is_same_v<T, float>)
                {
                    return "float";
                }
                else if constexpr (std::is_same_v<T, bool>)
                {
                    return "bool";
                }
                else
                {
                    return "string";
                }
            }, value);
        }

        std::string log_type_to_string(LogType type)
        {
            if (type == LogType::Warning)
            {
                return "warning";
            }
            if (type == LogType::Error)
            {
                return "error";
            }

            return "info";
        }

        std::optional<LogType> log_type_from_name(const std::string& name)
        {
            if (name == "info")
            {
                return LogType::Info;
            }
            if (name == "warning")
            {
                return LogType::Warning;
            }
            if (name == "error")
            {
                return LogType::Error;
            }

            return std::nullopt;
        }

        bool log_type_passes_filter(LogType type, LogType minimum_type)
        {
            return static_cast<uint32_t>(type) >= static_cast<uint32_t>(minimum_type);
        }

        bool is_blocked_cvar(const std::string& name)
        {
            static const std::set<std::string> blocked_cvars =
            {
                "r.hdr"
            };

            return blocked_cvars.contains(name);
        }

        std::optional<std::string> renderer_debug_cvar_from_name(const std::string& name)
        {
            if (name == "aabb")
            {
                return "r.aabb";
            }
            if (name == "volumes")
            {
                return "r.volumes";
            }
            if (name == "picking_ray")
            {
                return "r.picking_ray";
            }
            if (name == "grid")
            {
                return "r.grid";
            }
            if (name == "transform_handle")
            {
                return "r.transform_handle";
            }
            if (name == "selection_outline")
            {
                return "r.selection_outline";
            }
            if (name == "entity_icons")
            {
                return "r.entity_icons";
            }
            if (name == "text_3d")
            {
                return "r.text_3d";
            }
            if (name == "performance_metrics")
            {
                return "r.performance_metrics";
            }
            if (name == "physics")
            {
                return "r.physics";
            }
            if (name == "ragdoll")
            {
                return "r.ragdoll";
            }
            if (name == "wireframe")
            {
                return "r.wireframe";
            }
            if (name == "meshlet_visualize")
            {
                return "r.meshlet_visualize";
            }
            if (name == "cluster_visualize")
            {
                return "r.cluster_visualize";
            }

            return std::nullopt;
        }

        std::string renderer_debug_options_json()
        {
            return "[\"aabb\",\"volumes\",\"picking_ray\",\"grid\",\"transform_handle\",\"selection_outline\",\"entity_icons\",\"text_3d\",\"performance_metrics\",\"physics\",\"ragdoll\",\"wireframe\",\"meshlet_visualize\",\"cluster_visualize\"]";
        }

        int profiler_frame(const McpRequest& request)
        {
            const auto frame = get_argument(request, "frame").value_or("selected");
            if (frame == "selected") return ProfilerTrace::Selected();
            if (frame == "latest") return static_cast<int>(ProfilerTrace::History().size()) - 1;
            uint64_t number = 0;
            return parse_uint64(frame, number) ? ProfilerTrace::Find(number) : -1;
        }

        std::string profiler_state()
        {
            const auto& history = ProfilerTrace::History();
            const auto* baseline = ProfilerTrace::Baseline();
            const int selected = ProfilerTrace::Selected();
            std::string state = "{\"paused\":" + json_bool(ProfilerTrace::IsPaused());
            state += ",\"remote_continuous\":" + json_bool(ProfilerTrace::RemoteContinuous());
            state += ",\"editor_continuous\":" + json_bool(Profiler::IsContinuous());
            state += ",\"update_interval_sec\":" + json_number(Profiler::GetUpdateInterval());
            state += ",\"spike_ms\":" + json_number(ProfilerTrace::SpikeMs());
            state += ",\"history_count\":" + std::to_string(history.size());
            state += ",\"selected_frame\":" + (selected >= 0 ? std::to_string(history[selected].revision) : "null");
            state += ",\"latest_frame\":" + (history.empty() ? "null" : std::to_string(history.back().revision));
            state += ",\"baseline_frame\":" + (baseline ? std::to_string(baseline->revision) : "null");
            return state + "}";
        }

        std::string command_profiler_control(const McpRequest& request)
        {
            const auto action = get_argument(request, "action").value_or("");
            const auto threshold = get_argument(request, "spike_ms");
            const auto interval = get_argument(request, "interval_sec");
            float spike_ms = 0, interval_sec = 0;
            if (threshold && (action != "start" && action != "configure"))
                return json_error("spike_ms requires start or configure");
            if (threshold && (!parse_float(*threshold, spike_ms) || spike_ms < 0))
                return json_error("spike_ms must be non-negative, zero disables the trigger");
            if (interval && (action != "configure" || !parse_float(*interval, interval_sec) || interval_sec < 0.05f || interval_sec > 2.0f))
                return json_error("interval_sec requires configure and a value between 0.05 and 2 seconds");
            if (get_argument(request, "frame") && action != "pin" && action != "select")
                return json_error("frame requires select or pin");

            if (action == "start")
            {
                ProfilerTrace::SetPaused(false);
                ProfilerTrace::SetRemoteContinuous(true);
            }
            else if (action == "stop")
                ProfilerTrace::SetRemoteContinuous(false);
            else if (action == "pause" || action == "resume")
                ProfilerTrace::SetPaused(action == "pause");
            else if (action == "select" || action == "pin")
            {
                const int index = profiler_frame(request);
                if (index < 0 || !(action == "select" ? ProfilerTrace::Select(index) : ProfilerTrace::Pin(index)))
                    return json_error("frame unavailable, read profiler_snapshot with history to choose a retained frame");
            }
            else if (action == "unpin")
                ProfilerTrace::Pin(-1);
            else if (action != "configure" || (!interval && !threshold))
                return json_error("expected start, stop, pause, resume, select, pin, unpin, or configure with spike_ms or interval_sec");

            if (threshold) ProfilerTrace::SetSpikeMs(spike_ms);
            if (interval) Profiler::SetUpdateInterval(interval_sec);
            return "{\"ok\":true,\"state\":" + profiler_state() + "}";
        }

        std::string command_profiler_record(const McpRequest& request)
        {
            const std::string action = get_argument(request, "action").value_or("status");
            if (action == "start")
            {
                if (!Profiler::StartRecording())
                    return json_error(Profiler::GetRecordingError().empty() ? "profiler is already recording or stopping" : Profiler::GetRecordingError());
            }
            else if (action == "stop")
            {
                Profiler::StopRecording();
            }
            else if (action != "status")
            {
                return json_error("action must be start, stop or status");
            }
            return "{\"ok\":true,\"recording\":" + json_bool(Profiler::IsRecording()) +
                ",\"stopping\":" + json_bool(Profiler::IsRecordingStopping()) +
                ",\"frames\":" + std::to_string(Profiler::GetRecordedFrameCount()) +
                ",\"path\":" + json_string(Profiler::GetRecordingFilePath()) +
                ",\"recording_error\":" + json_string(Profiler::GetRecordingError()) + "}";
        }

        std::string command_meshlet_snapshot(const McpRequest& request)
        {
            // Explicit diagnostic only: never stall the GPU in normal rendering
            // or contaminate an active timing capture with a synchronous read.
            if (Profiler::IsRecording() || Profiler::IsRecordingStopping())
                return json_error("stop profiler recording before reading meshlet counts");
            RHI_Buffer* instances = Renderer::GetBuffer(Renderer_Buffer::InstanceDispatchArgs);
            RHI_Buffer* meshlets = Renderer::GetBuffer(Renderer_Buffer::TriangleDispatchArgs);
            RHI_Buffer* survivors = Renderer::GetBuffer(Renderer_Buffer::SurvivingInstances);
            RHI_Buffer* meshlet_list = Renderer::GetBuffer(Renderer_Buffer::MeshletInstances);
            if (!instances || !meshlets || !survivors || !meshlet_list ||
                !instances->GetMappedData() || !meshlets->GetMappedData())
                return json_error("GPU culling buffers are not ready");
            RHI_Device::QueueWaitAll();
            uint32_t instance_count = 0;
            uint32_t opaque_count = 0;
            uint32_t alpha_count = 0;
            std::memcpy(&instance_count, instances->GetMappedData(), sizeof(uint32_t));
            std::memcpy(&opaque_count, meshlets->GetMappedData(), sizeof(uint32_t));
            std::memcpy(&alpha_count, static_cast<const uint8_t*>(meshlets->GetMappedData()) + meshlets->GetStride(), sizeof(uint32_t));
            // slots 2 and 3 hold what the late (two-phase) cull added on top of the early survivors
            if (get_argument(request, "breakdown") && !RHI_Device::IsRecording())
            {
                RHI_Buffer readback(RHI_Buffer_Type::Readback, sizeof(Sb_MeshletInstance), meshlet_list->GetElementCount(), nullptr, true, "meshlet_diagnostic");
                RHI_CommandList::CopyBuffer(meshlet_list, &readback, meshlet_list->GetObjectSize());
                RHI_Device::QueueWaitAll();
                const auto* entries = static_cast<const Sb_MeshletInstance*>(readback.GetMappedData());
                std::unordered_map<std::string, uint32_t> counts;
                for (uint32_t category = 0; entries && category < 2; ++category)
                {
                    for (uint32_t j = 0; j < (category ? alpha_count : opaque_count); ++j)
                    {
                        uint32_t index = entries[j + category * meshlet_list->GetElementCount()/2].draw_index_and_wind & 0x7fffffffu;
                        if (index >= Renderer::m_indirect_draw_count) continue;
                        Render* render = Renderer::m_indirect_renders[index];
                        if (render && render->GetMesh())
                            ++counts[render->GetMesh()->GetObjectName()];
                    }
                }
                std::vector<std::pair<uint32_t, std::string>> sorted;
                for (auto& [name, count] : counts) sorted.emplace_back(count, name);
                std::sort(sorted.rbegin(), sorted.rend());
                std::string json = "{\"ok\":true,\"meshes\":[";
                for (size_t j = 0; j < std::min(size_t(20),sorted.size()); ++j)
                    json += (j ? "," : "") + std::string("[") + json_string(sorted[j].second) + "," + std::to_string(sorted[j].first) + "]";
                return json + "]}";
            }
            uint32_t late_opaque_count = 0;
            uint32_t late_alpha_count = 0;
            if (meshlets->GetElementCount() >= 4)
            {
                std::memcpy(&late_opaque_count, static_cast<const uint8_t*>(meshlets->GetMappedData()) + meshlets->GetStride() * 2, sizeof(uint32_t));
                std::memcpy(&late_alpha_count, static_cast<const uint8_t*>(meshlets->GetMappedData()) + meshlets->GetStride() * 3, sizeof(uint32_t));
            }
            return "{\"ok\":true,\"sampled_after_gpu_wait\":true,\"frame\":" + std::to_string(Renderer::GetFrameNumber()) +
                ",\"surviving_instances\":" + std::to_string(instance_count) +
                ",\"opaque_meshlets\":" + std::to_string(opaque_count) +
                ",\"alpha_meshlets\":" + std::to_string(alpha_count) +
                ",\"late_opaque_meshlets\":" + std::to_string(late_opaque_count) +
                ",\"late_alpha_meshlets\":" + std::to_string(late_alpha_count) +
                ",\"instance_capacity\":" + std::to_string(survivors->GetElementCount()) +
                ",\"meshlet_capacity_per_category\":" + std::to_string(meshlet_list->GetElementCount() / 2u) + "}";
        }

        // How much of the resident surface the renderer would replace with a coarser level from where the camera is now.
        std::string geometry_streaming_json()
        {
            struct Need
            {
                float nearest = FLT_MAX;
                bool root     = false; // no coarser level is accurate enough, or none exists
                bool parent   = false;
            };
            Camera* camera = Renderer::GetViewCamera();
            if (!camera) return "";
            const math::Vector3 position = camera->GetEntity()->GetPosition();
            const float pixels           = std::max(Renderer::GetResolutionRender().y, Renderer::GetResolutionOutput().y);
            const float focal            = std::abs(camera->GetProjectionMatrix().m11) * pixels * 0.5f;
            constexpr float error_pixels = 2.5f;

            std::unordered_map<const Mesh*, std::vector<Need>> needs;
            for (Entity* entity : World::GetEntities())
            {
                Render* render   = entity ? entity->GetComponent<Render>() : nullptr;
                const Mesh* mesh = render ? render->GetMesh() : nullptr;
                if (!mesh || render->GetSubMeshIndex() >= mesh->GetSubMeshCount()) continue;
                auto& list = needs[mesh];
                list.resize(mesh->GetSubMeshCount());
                Need& need = list[render->GetSubMeshIndex()];

                float distance = FLT_MAX;
                if (render->HasInstancing() && !render->GetInstanceBoundsGroups().empty())
                {
                    for (const auto& group : render->GetInstanceBoundsGroups())
                    {
                        distance = std::min(distance, math::Vector3::Distance(position, group.bounds.GetClosestPoint(position)));
                    }
                }
                else
                {
                    distance = math::Vector3::Distance(position, render->GetBoundingBox().GetClosestPoint(position));
                }
                need.nearest = std::min(need.nearest, distance);
                if (distance > std::max(render->GetSceneData().max_distance_render, render->GetSceneData().max_distance_shadow)) continue;

                const math::Vector3 scale = entity->GetScale();
                const float instance      = render->HasInstancing() ? render->GetInstanceScaleBound() : 1.0f;
                const float density       = std::max({scale.x, scale.y, scale.z}) * instance * focal / std::max(distance, 0.1f);
                bool covered = false;
                for (const GeometryParentPage* page = mesh->GetSubMesh(render->GetSubMeshIndex()).parent_page.get(); page; page = page->coarser.get())
                {
                    covered |= page->error * density <= error_pixels;
                }
                (covered ? need.parent : need.root) = true;
            }

            uint64_t needed = 0, coarse = 0, out_of_range = 0, unused = 0;
            std::array<uint64_t, 5> no_parent = {}; // by distance of the nearest user
            constexpr std::array<float, 5> limits = { 50.0f, 150.0f, 400.0f, 1000.0f, FLT_MAX };
            Mesh::ForEachLive([&](const Mesh& mesh)
            {
                const uint64_t bytes = mesh.GetGpuGeometry().root;
                const auto found     = needs.find(&mesh);
                if (found == needs.end())
                {
                    unused += bytes;
                    return;
                }
                bool root = false, parent = false, has_parents = true;
                float nearest = FLT_MAX;
                for (uint32_t i = 0; i < found->second.size(); i++)
                {
                    const Need& need = found->second[i];
                    root    |= need.root;
                    parent  |= need.parent;
                    nearest  = std::min(nearest, need.nearest);
                    if (need.root && !mesh.GetSubMesh(i).parent_page) has_parents = false;
                }
                if (root && !has_parents)
                {
                    no_parent[std::find_if(limits.begin(), limits.end(), [nearest](float limit) { return nearest <= limit; }) - limits.begin()] += bytes;
                }
                (root ? needed : parent ? coarse : out_of_range) += bytes;
            });

            // placed copies, by how far beyond their own draw distance they are, shared lists count once
            struct Placed
            {
                uint64_t count = 0;
                float beyond   = FLT_MAX;
                float range    = 0.0f;
                std::string name;
            };
            std::unordered_map<uint32_t, Placed> placed;
            for (Entity* entity : World::GetEntities())
            {
                Render* render = entity ? entity->GetComponent<Render>() : nullptr;
                if (!render || !render->HasInstancing()) continue;
                Placed& list      = placed[render->GetGlobalInstanceOffset()];
                const float range = std::max(render->GetSceneData().max_distance_render, render->GetSceneData().max_distance_shadow);
                list.count        = render->GetInstanceCount();
                list.range        = std::max(list.range, range);
                list.beyond       = std::min(list.beyond, math::Vector3::Distance(position, render->GetBoundingBox().GetClosestPoint(position)) - range);
                if (list.name.empty() && render->GetMesh()) list.name = render->GetMesh()->GetObjectName();
            }
            uint64_t placed_total = 0, placed_drawn = 0, placed_near = 0, placed_flight = 0, placed_unlimited = 0;
            std::map<std::string, std::array<uint64_t, 2>> placed_names;
            for (const auto& [offset, list] : placed)
            {
                const uint64_t bytes = list.count * sizeof(Instance);
                placed_total += bytes;
                if (list.beyond <= 0.0f) placed_drawn += bytes;
                if (list.beyond <= 100.0f) placed_near += bytes;
                if (list.beyond <= 340.0f) placed_flight += bytes;
                if (list.range > 1.0e6f) placed_unlimited += bytes;
                placed_names[list.name][0] += bytes;
                if (list.beyond <= 100.0f) placed_names[list.name][1] += bytes;
            }
            std::vector<std::pair<uint64_t, std::string>> placed_top;
            for (const auto& [name, bytes] : placed_names) placed_top.emplace_back(bytes[0], name);
            std::sort(placed_top.rbegin(), placed_top.rend());

            auto to_mb = [](uint64_t bytes) { return json_number(static_cast<double>(bytes) / (1024.0 * 1024.0)); };
            std::string placed_json = "\"instances\":{\"total_mb\":" + to_mb(placed_total) + ",\"drawn_mb\":" + to_mb(placed_drawn) + ",\"within_100m_mb\":" + to_mb(placed_near) +
                ",\"within_340m_mb\":" + to_mb(placed_flight) + ",\"no_draw_limit_mb\":" + to_mb(placed_unlimited) + ",\"top\":[";
            for (size_t i = 0; i < std::min<size_t>(placed_top.size(), 16); ++i)
                placed_json += (i ? ",[" : "[") + json_string(placed_top[i].second) + "," + to_mb(placed_top[i].first) + "," + to_mb(placed_names[placed_top[i].second][1]) + "]";
            placed_json += "]},";
            const Mesh::StreamingStatistics streaming = Mesh::GetStreamingStatistics();
            return placed_json + "\"streaming\":{\"meshes_streamed_out\":" + std::to_string(streaming.streamed_out) + ",\"loading\":" + std::to_string(streaming.loading) +
                ",\"waiting\":" + std::to_string(streaming.waiting) + ",\"loads\":" + std::to_string(streaming.loads) + ",\"unloads\":" + std::to_string(streaming.unloads) +
                ",\"blas_first\":" + std::to_string(streaming.blas_first) + ",\"blas_again\":" + std::to_string(streaming.blas_again) +
                ",\"blas_reused\":" + std::to_string(streaming.blas_reused) + ",\"blas_kept_mb\":" + to_mb(streaming.blas_kept_bytes) + "},"
                "\"streaming_estimate\":{\"root_needed_mb\":" + to_mb(needed) + ",\"coarse_is_enough_mb\":" + to_mb(coarse) + ",\"beyond_draw_distance_mb\":" + to_mb(out_of_range) +
                ",\"unused_mb\":" + to_mb(unused) + ",\"needed_only_because_no_coarse_level_mb\":{\"50m\":" + to_mb(no_parent[0]) + ",\"150m\":" + to_mb(no_parent[1]) +
                ",\"400m\":" + to_mb(no_parent[2]) + ",\"1000m\":" + to_mb(no_parent[3]) + ",\"farther\":" + to_mb(no_parent[4]) + "}},";
        }

        // The global geometry buffers show up as single allocations, so attribute their contents to the meshes in the world.
        std::string geometry_memory_json(uint32_t top)
        {
            struct geometry_group
            {
                std::string name;
                uint32_t meshes  = 0;
                uint32_t renders = 0;
                Mesh::GpuGeometry bytes;
            };

            // the render thread adds ray tracing copies while it builds acceleration structures
            RenderThread::WaitForIdle();

            std::unordered_map<const Mesh*, uint32_t> meshes;
            for (Entity* entity : World::GetEntities())
            {
                Render* render = entity ? entity->GetComponent<Render>() : nullptr;
                if (const Mesh* mesh = render ? render->GetMesh() : nullptr)
                {
                    meshes[mesh]++;
                }
            }

            std::unordered_map<std::string, geometry_group> by_mesh, by_folder;
            geometry_group total, unused;
            auto add = [](geometry_group& group, const Mesh::GpuGeometry& bytes, uint32_t renders)
            {
                group.meshes++;
                group.renders         += renders;
                group.bytes.root      += bytes.root;
                group.bytes.parents   += bytes.parents;
                group.bytes.reference += bytes.reference;
            };
            Mesh::ForEachLive([&](const Mesh& mesh)
            {
                const auto used               = meshes.find(&mesh);
                const uint32_t renders        = used == meshes.end() ? 0 : used->second;
                const Mesh::GpuGeometry bytes = mesh.GetGpuGeometry();
                const std::string& path       = mesh.GetResourceFilePath();
                std::string generated         = mesh.GetObjectName();
                while (!generated.empty() && (generated.back() == '_' || (generated.back() >= '0' && generated.back() <= '9'))) generated.pop_back();
                const std::string name        = path.empty() ? "(generated) " + generated : path;
                const size_t slash            = path.find_last_of("/\\");
                const std::string folder      = path.empty() ? name : slash == std::string::npos ? "." : path.substr(0, slash);
                by_mesh[name].name     = name;
                by_folder[folder].name = folder;
                add(by_mesh[name], bytes, renders);
                add(by_folder[folder], bytes, renders);
                add(total, bytes, renders);
                total.bytes.vertices += bytes.vertices;
                total.bytes.indices  += bytes.indices;
                if (!renders) add(unused, bytes, 0);
            });

            // how far the resident surface is from the full detail one, and what each band of that error costs
            struct error_band
            {
                float limit         = 0.0f;
                uint32_t sub_meshes = 0;
                uint64_t root       = 0;
                uint64_t copy       = 0;
            };
            std::array<error_band, 9> bands = {{ {0.0f}, {0.001f}, {0.002f}, {0.005f}, {0.01f}, {0.02f}, {0.05f}, {0.2f}, {1e30f} }};
            Mesh::ForEachLive([&](const Mesh& mesh)
            {
                for (uint32_t i = 0; i < mesh.GetSubMeshCount(); i++)
                {
                    const SubMesh& sub = mesh.GetSubMesh(i);
                    const float error  = sub.has_refinements ? sub.max_refinement_error : 0.0f;
                    auto band          = std::find_if(bands.begin(), bands.end(), [error](const error_band& entry) { return error <= entry.limit; });
                    if (band == bands.end()) continue;
                    auto range_bytes = [](const GeometryRange& range) { return range.vertex_count * sizeof(RHI_Vertex_PosTexNorTan) + range.index_count * sizeof(uint32_t); };
                    band->sub_meshes++;
                    band->root += range_bytes(sub.root);
                    if (sub.has_refinements && mesh.HasBlas(i, true)) band->copy += range_bytes(mesh.GetBlasRange(i));
                }
            });

            // whatever the buffers hold beyond the live meshes and the page pool belonged to a mesh that is gone
            const GeometryBuffer::Usage usage = GeometryBuffer::GetUsage();
            const uint64_t held_vertices = total.bytes.vertices + usage.free_vertices;
            const uint64_t held_indices  = total.bytes.indices + usage.free_indices;
            const uint64_t dead_vertices = usage.vertices > held_vertices ? usage.vertices - held_vertices : 0;
            const uint64_t dead_indices  = usage.indices > held_indices ? usage.indices - held_indices : 0;

            auto to_mb = [](uint64_t bytes) { return json_number(static_cast<double>(bytes) / (1024.0 * 1024.0)); };
            auto write = [&](const geometry_group& group)
            {
                std::string json = "{\"name\":" + json_string(group.name);
                json += ",\"meshes\":" + std::to_string(group.meshes);
                json += ",\"renders\":" + std::to_string(group.renders);
                json += ",\"mb\":" + to_mb(group.bytes.Total());
                json += ",\"root_mb\":" + to_mb(group.bytes.root);
                json += ",\"parents_mb\":" + to_mb(group.bytes.parents);
                json += ",\"ray_tracing_copy_mb\":" + to_mb(group.bytes.reference) + "}";
                return json;
            };
            auto write_sorted = [&](const std::unordered_map<std::string, geometry_group>& groups)
            {
                std::vector<const geometry_group*> sorted;
                sorted.reserve(groups.size());
                for (const auto& [key, group] : groups)
                {
                    sorted.push_back(&group);
                }
                std::sort(sorted.begin(), sorted.end(), [](const geometry_group* a, const geometry_group* b) { return a->bytes.Total() > b->bytes.Total(); });
                std::string json = "[";
                for (size_t i = 0; i < sorted.size() && i < top; i++)
                {
                    json += i == 0 ? "" : ",";
                    json += write(*sorted[i]);
                }
                return json + "]";
            };

            total.name  = "total";
            unused.name = "live, not in the world";
            const std::string buffers = "{\"live_vertices\":" + std::to_string(total.bytes.vertices) + ",\"used_vertices\":" + std::to_string(usage.vertices) +
                ",\"live_indices\":" + std::to_string(total.bytes.indices) + ",\"used_indices\":" + std::to_string(usage.indices) +
                ",\"dead_mb\":" + to_mb(dead_vertices * sizeof(RHI_Vertex_PosTexNorTan) + dead_indices * sizeof(uint32_t)) +
                ",\"free_mb\":" + to_mb(usage.free_vertices * sizeof(RHI_Vertex_PosTexNorTan) + usage.free_indices * sizeof(uint32_t)) +
                ",\"page_pool_mb\":" + to_mb(usage.page_vertices * sizeof(RHI_Vertex_PosTexNorTan) + usage.page_indices * sizeof(uint32_t)) + "}";
            std::string error_json = "[";
            for (const error_band& band : bands)
            {
                error_json += error_json.size() > 1 ? "," : "";
                error_json += "{\"error_up_to_m\":" + json_number(band.limit) + ",\"sub_meshes\":" + std::to_string(band.sub_meshes);
                error_json += ",\"root_mb\":" + to_mb(band.root) + ",\"ray_tracing_copy_mb\":" + to_mb(band.copy) + "}";
            }
            error_json += "]";
            return ",\"geometry\":{" + geometry_streaming_json() + "\"refinement_error\":" + error_json + ",\"buffers\":" + buffers + ",\"unused\":" + write(unused) + ",\"total\":" + write(total) + ",\"by_folder\":" + write_sorted(by_folder) + ",\"by_mesh\":" + write_sorted(by_mesh) + "}";
        }

        std::string command_gpu_memory_snapshot(const McpRequest& request)
        {
            uint32_t top = 40;
            if (const std::optional<std::string> value = get_argument(request, "top"))
            {
                uint64_t parsed = 0;
                if (parse_uint64(*value, parsed) && parsed > 0)
                {
                    top = static_cast<uint32_t>(parsed);
                }
            }

            std::string kind_filter;
            if (const std::optional<std::string> value = get_argument(request, "kind"))
            {
                kind_filter = to_lower_copy(*value);
            }

            std::vector<GpuMemoryBlock> blocks;
            GpuMemory::GetBlocks(blocks);

            std::array<uint64_t, static_cast<size_t>(GpuMemoryKind::Count)> kind_bytes = {};
            std::array<uint32_t, static_cast<size_t>(GpuMemoryKind::Count)> kind_count = {};
            uint64_t tracked_bytes   = 0;
            uint64_t dedicated_bytes = 0;
            std::unordered_map<uint64_t, uint64_t> heap_sizes;
            for (const GpuMemoryBlock& block : blocks)
            {
                kind_bytes[static_cast<size_t>(block.kind)] += block.size;
                kind_count[static_cast<size_t>(block.kind)]++;
                tracked_bytes += block.size;
                if (block.heap_id == 0)
                {
                    dedicated_bytes += block.size;
                }
                else
                {
                    heap_sizes[block.heap_id] = block.heap_size;
                }
            }
            uint64_t pooled_heap_bytes = 0;
            for (const auto& [heap_id, heap_size] : heap_sizes)
            {
                pooled_heap_bytes += heap_size;
            }

            // the filter only narrows the groups and the allocation list, the totals always cover everything
            std::vector<const GpuMemoryBlock*> filtered;
            filtered.reserve(blocks.size());
            for (const GpuMemoryBlock& block : blocks)
            {
                if (kind_filter.empty() || to_lower_copy(GpuMemory::GetKindName(block.kind)) == kind_filter)
                {
                    filtered.push_back(&block);
                }
            }

            struct group
            {
                std::string name;
                const char* kind = nullptr;
                uint32_t count   = 0;
                uint64_t bytes   = 0;
            };
            std::unordered_map<std::string, group> groups;
            for (const GpuMemoryBlock* block : filtered)
            {
                const char* name = block->name[0] ? block->name : "(unnamed)";
                const char* kind = GpuMemory::GetKindName(block->kind);
                group& entry = groups[std::string(name) + '\t' + kind];
                if (entry.count == 0)
                {
                    entry.name = name;
                    entry.kind = kind;
                }
                entry.count++;
                entry.bytes += block->size;
            }
            std::vector<const group*> sorted_groups;
            sorted_groups.reserve(groups.size());
            for (const auto& [key, entry] : groups)
            {
                sorted_groups.push_back(&entry);
            }
            std::sort(sorted_groups.begin(), sorted_groups.end(), [](const group* a, const group* b) { return a->bytes > b->bytes; });
            std::sort(filtered.begin(), filtered.end(), [](const GpuMemoryBlock* a, const GpuMemoryBlock* b) { return a->size > b->size; });

            auto to_mb = [](uint64_t bytes) { return json_number(static_cast<double>(bytes) / (1024.0 * 1024.0)); };

            std::string json = "{\"ok\":true";
            json += ",\"device_local_usage_mb\":" + std::to_string(RHI_Device::MemoryGetAllocatedMb());
            json += ",\"device_local_budget_mb\":" + std::to_string(RHI_Device::MemoryGetAvailableMb());
            json += ",\"device_local_total_mb\":" + std::to_string(RHI_Device::MemoryGetTotalMb());
            json += ",\"tracked_mb\":" + to_mb(tracked_bytes);
            json += ",\"dedicated_allocations_mb\":" + to_mb(dedicated_bytes);
            json += ",\"pooled_heaps_mb\":" + to_mb(pooled_heap_bytes);
            json += ",\"pooled_heap_count\":" + std::to_string(heap_sizes.size());
            json += ",\"allocation_count\":" + std::to_string(blocks.size());

            json += ",\"by_kind\":[";
            bool first = true;
            for (uint8_t i = 0; i < static_cast<uint8_t>(GpuMemoryKind::Count); i++)
            {
                if (kind_count[i] == 0)
                {
                    continue;
                }
                json += first ? "" : ",";
                first = false;
                json += "{\"kind\":" + json_string(GpuMemory::GetKindName(static_cast<GpuMemoryKind>(i)));
                json += ",\"count\":" + std::to_string(kind_count[i]);
                json += ",\"mb\":" + to_mb(kind_bytes[i]) + "}";
            }
            json += "]";

            json += ",\"by_name\":[";
            for (size_t i = 0; i < sorted_groups.size() && i < top; i++)
            {
                const group* entry = sorted_groups[i];
                json += i == 0 ? "" : ",";
                json += "{\"name\":" + json_string(entry->name);
                json += ",\"kind\":" + json_string(entry->kind);
                json += ",\"count\":" + std::to_string(entry->count);
                json += ",\"mb\":" + to_mb(entry->bytes) + "}";
            }
            json += "]";

            json += ",\"largest\":[";
            for (size_t i = 0; i < filtered.size() && i < top; i++)
            {
                const GpuMemoryBlock* block = filtered[i];
                json += i == 0 ? "" : ",";
                json += "{\"name\":" + json_string(block->name[0] ? block->name : "(unnamed)");
                json += ",\"kind\":" + json_string(GpuMemory::GetKindName(block->kind));
                json += ",\"mb\":" + to_mb(block->size);
                json += ",\"dedicated\":" + json_bool(block->heap_id == 0);
                if (block->width > 0)
                {
                    json += ",\"size\":[" + std::to_string(block->width) + "," + std::to_string(block->height) + "," + std::to_string(block->depth) + "]";
                    json += ",\"mips\":" + std::to_string(block->mip_count);
                }
                if (block->format[0])
                {
                    json += ",\"format\":" + json_string(block->format);
                }
                json += "}";
            }
            json += "]";
            json += geometry_memory_json(top);
            json += "}";
            return json;
        }

        struct ProfilerQuery
        {
            std::string type, lane, filter, sort;
            uint32_t top = 32, offset = 0, details = 12, history = 0, history_offset = 0;

            bool parse(const McpRequest& request)
            {
                type = to_lower_copy(get_argument(request, "type").value_or("all"));
                lane = to_lower_copy(get_argument(request, "lane").value_or(""));
                filter = to_lower_copy(get_argument(request, "filter").value_or(""));
                sort = to_lower_copy(get_argument(request, "sort").value_or("duration"));
                bool known_lane = lane.empty();
                for (int i = 0; i < ProfilerTrace::LaneCount; ++i)
                    known_lane |= lane == ProfilerTrace::LaneName(i);
                auto count = [&](const char* field, uint32_t& value)
                {
                    const auto arg = get_argument(request, field);
                    return !arg || parse_uint32(*arg, value);
                };
                if (!known_lane || (type != "all" && type != "cpu" && type != "gpu") ||
                    (sort != "duration" && sort != "timeline" && sort != "self") ||
                    !count("top", top) || !count("offset", offset) || !count("detail_limit", details) ||
                    !count("history", history) || !count("history_offset", history_offset))
                    return false;

                top = std::min(top, 200u);
                return history <= 120 && details <= 64;
            }

            bool matches(int track, const std::string& name) const
            {
                return (type == "all" || (type == "cpu") == ProfilerTrace::IsCpu(track)) &&
                    (lane.empty() || lane == ProfilerTrace::LaneName(track)) &&
                    (filter.empty() || to_lower_copy(name).find(filter) != std::string::npos);
            }
        };

        // Scope IDs are local to one captured frame. Edges carry both frame and scope IDs.
        void append_profiler_analysis(std::string& json, int index, const ProfilerQuery& query)
        {
            const auto& analysis = ProfilerTrace::Analyze(index);
            json += ",\"has_neighbours\":" + json_bool(analysis.has_neighbours);
            json += ",\"overlap_valid\":" + json_bool(analysis.overlap_valid);
            json += ",\"queue_overlap_ms\":" + (analysis.overlap_valid ? json_number(analysis.queue_overlap) : "null");
            json += ",\"frame_overlap_ms\":" + (analysis.overlap_valid ? json_number(analysis.frame_overlap) : "null");
            json += ",\"uncovered_ms\":" + (analysis.overlap_valid ? json_number(analysis.gap) : "null");
            json += ",\"baseline_comparable\":" + json_bool(analysis.comparable);
            if (!query.details) return;

            json += ",\"finding_count\":" + std::to_string(analysis.findings.size()) + ",\"findings\":[";
            for (size_t i = 0; i < analysis.findings.size() && i < query.details; ++i)
            {
                const auto& f = analysis.findings[i];
                if (i) json += ",";
                json += "{\"kind\":" + json_string(f.kind) + ",\"title\":" + json_string(f.title) + ",\"detail\":" + json_string(f.detail);
                json += ",\"lane\":" + (f.lane >= 0 && f.lane < ProfilerTrace::LaneCount ? json_string(ProfilerTrace::LaneName(f.lane)) : "null");
                json += ",\"scope_id\":" + std::to_string(f.scope_id);
                json += ",\"start_ms\":" + json_number(f.start) + ",\"end_ms\":" + json_number(f.end) + ",\"duration_ms\":" + json_number(f.duration);
                json += ",\"occurrences\":" + std::to_string(f.occurrences) + ",\"samples\":" + std::to_string(f.samples) + "}";
            }
            json += "],\"edge_count\":" + std::to_string(analysis.edges.size()) + ",\"edges\":[";
            for (size_t i = 0; i < analysis.edges.size() && i < query.details; ++i)
            {
                const auto& e = analysis.edges[i];
                if (i) json += ",";
                json += "{\"producer_frame\":" + std::to_string(e.producer_frame) + ",\"producer_id\":" + std::to_string(e.producer_id);
                json += ",\"producer_lane\":" + json_string(ProfilerTrace::LaneName(e.producer_lane));
                json += ",\"consumer_frame\":" + std::to_string(e.consumer_frame) + ",\"consumer_id\":" + std::to_string(e.consumer_id);
                json += ",\"consumer_lane\":" + json_string(ProfilerTrace::LaneName(e.consumer_lane));
                json += ",\"signal_ms\":" + json_number(e.signal_ms) + ",\"start_ms\":" + json_number(e.start_ms);
                json += ",\"submitted_ms\":" + (e.submit_known ? json_number(e.submitted_ms) : "null") + "}";
            }

            std::vector<const ProfilerTrace::Pass*> passes;
            for (const auto& pass : analysis.passes)
                if (query.matches(pass.lane, pass.name)) passes.push_back(&pass);
            const auto& capture = ProfilerTrace::History()[index];
            const auto* baseline = ProfilerTrace::Baseline();
            auto comparable = [&](const ProfilerTrace::Pass& p)
            {
                return analysis.comparable && p.has_baseline && baseline && !baseline->incomplete && !capture.incomplete &&
                    (ProfilerTrace::IsCpu(p.lane) || (baseline->Reliable() && capture.Reliable()));
            };
            // With a comparable pin, put the biggest regressions first even if a small pass caused them.
            std::stable_sort(passes.begin(), passes.end(), [&](const auto* a, const auto* b)
            {
                if (analysis.comparable)
                {
                    if (comparable(*a) != comparable(*b)) return comparable(*a);
                    if (comparable(*a) && a->delta != b->delta) return a->delta > b->delta;
                }
                return query.sort == "self" ? a->self > b->self : a->total > b->total;
            });
            json += "],\"pass_count\":" + std::to_string(passes.size()) + ",\"passes\":[";
            for (size_t i = 0; i < passes.size() && i < query.details; ++i)
            {
                const auto& p = *passes[i];
                if (i) json += ",";
                json += "{\"name\":" + json_string(p.name) + ",\"lane\":" + json_string(ProfilerTrace::LaneName(p.lane));
                json += ",\"scope_id\":" + std::to_string(p.scope_id) + ",\"calls\":" + std::to_string(p.calls);
                json += ",\"total_ms\":" + json_number(p.total) + ",\"self_ms\":" + json_number(p.self);
                json += ",\"samples\":" + std::to_string(p.samples) + ",\"median_ms\":" + (p.samples ? json_number(p.median) : "null");
                json += ",\"p95_ms\":" + (p.samples ? json_number(p.p95) : "null") + ",\"worst_ms\":" + (p.samples ? json_number(p.worst) : "null");
                json += ",\"baseline_ms\":" + (p.has_baseline ? json_number(p.baseline) : "null");
                json += ",\"delta_ms\":" + (comparable(p) ? json_number(p.delta) : "null") + "}";
            }
            json += "]";
        }

        std::string command_profiler_snapshot(const McpRequest& request)
        {
            ProfilerQuery query;
            if (!query.parse(request))
                return json_error("invalid profiler filter, sort or page size, use history 0..120 and detail_limit 0..64");
            const auto& history = ProfilerTrace::History();
            const int index = profiler_frame(request);
            if (index < 0 && (!history.empty() || get_argument(request, "frame")))
                return json_error("frame unavailable, read profiler_snapshot with history to choose a retained frame");

            std::string json = "{\"ok\":true,\"state\":" + profiler_state();
            if (index < 0)
                return json + ",\"available\":false,\"time_block_count\":0,\"time_blocks\":[],\"history\":[]}";

            const auto& capture = history[index];
            const auto& meta = capture.meta;
            const bool aligned = capture.has_gpu && capture.calibrated;
            json += ",\"available\":true,\"frame\":" + std::to_string(capture.revision) + ",\"capture_id\":" + std::to_string(capture.serial);
            json += ",\"frame_start_ms\":" + json_number(capture.frame_start);
            json += ",\"fps\":" + json_number(meta.fps_rendered);
            json += ",\"fps_generated\":" + json_number(meta.fps_generated);
            json += ",\"fps_presented\":" + json_number(meta.fps_rendered + meta.fps_generated);
            json += ",\"frame_generation\":" + json_bool(meta.fps_generated > 0);
            json += ",\"input_latency_ms\":" + json_number(meta.latency_valid ? meta.latency_ms : 0.0f);
            json += ",\"latency_valid\":" + json_bool(meta.latency_valid);
            json += ",\"frame_generation_latency_ms\":" + json_number(meta.fg_latency_ms);
            json += ",\"frame_ms\":" + json_number(capture.wall) + ",\"frame_ms_last\":" + json_number(capture.wall);
            json += ",\"cpu_ms\":" + json_number(capture.main_active);
            json += ",\"gpu_ms\":" + json_number(aligned ? capture.gpu_covered : 0.0f);
            json += ",\"gpu_span_ms\":" + (aligned ? json_number(capture.gpu) : "null");
            const auto usage_pct = [](float pct) { return pct >= 0.0f ? json_number(pct) : "null"; };
            json += ",\"cpu_process_pct\":" + usage_pct(meta.usage.cpu_process);
            json += ",\"cpu_system_pct\":" + usage_pct(meta.usage.cpu_system);
            json += ",\"gpu_process_pct\":" + usage_pct(meta.usage.gpu_process);
            json += ",\"gpu_system_pct\":" + usage_pct(meta.usage.gpu_system);
            json += ",\"pacing_ms\":" + json_number(capture.pacing);
            json += ",\"target_hz\":" + json_number(meta.target_hz) + ",\"budget_ms\":" + json_number(meta.budget_ms);
            json += ",\"presents_per_frame\":" + std::to_string(meta.presents);
            json += ",\"vsync\":" + json_bool(meta.vsync) + ",\"unlocked\":" + json_bool(meta.unlocked);
            json += ",\"render\":{\"width\":" + std::to_string(meta.width) + ",\"height\":" + std::to_string(meta.height);
            json += ",\"dynamic_resolution\":" + json_bool(meta.dynamic_resolution) + ",\"path_tracing\":" + json_bool(meta.path_tracing);
            json += ",\"restir\":" + json_bool(meta.restir) + ",\"rt_gi\":" + json_bool(meta.rt_gi);
            json += ",\"rt_reflections\":" + json_bool(meta.rt_reflections) + ",\"rt_shadows\":" + json_bool(meta.rt_shadows) + "}";
            json += ",\"confidence\":{\"has_gpu\":" + json_bool(capture.has_gpu) + ",\"calibrated\":" + json_bool(aligned);
            json += ",\"reliable\":" + json_bool(capture.Reliable()) + ",\"calibration_deviation_ms\":" + (aligned ? json_number(capture.calibration_deviation_ms) : "null");
            json += ",\"incomplete\":" + std::to_string(capture.incomplete) + ",\"invalid_gpu\":" + std::to_string(capture.invalid_gpu);
            json += ",\"timestamps_dropped\":" + std::to_string(capture.rhi.timestamps_dropped) + "}";

            json += ",\"lanes\":{";
            for (int lane = 0; lane < ProfilerTrace::LaneCount; ++lane)
            {
                if (lane) json += ",";
                json += json_string(ProfilerTrace::LaneName(lane)) + ":{\"covered_ms\":" + json_number(capture.covered[lane]);
                if (ProfilerTrace::IsCpu(lane))
                {
                    json += ",\"active_ms\":" + json_number(lane == ProfilerTrace::Main ? capture.main_active : capture.render_active);
                    json += ",\"wait_ms\":" + json_number(lane == ProfilerTrace::Main ? capture.main_wait : capture.render_wait);
                }
                json += "}";
            }
            json += "}";

            std::vector<const ProfilerTrace::Scope*> blocks;
            float join_ms = 0;
            for (const auto& block : capture.scopes)
            {
                if (block.lane == ProfilerTrace::Main && block.name == "render_thread_wait") join_ms += block.duration;
                if (query.matches(block.lane, block.name)) blocks.push_back(&block);
            }
            std::stable_sort(blocks.begin(), blocks.end(), [&](const auto* a, const auto* b)
            {
                if (query.sort == "timeline") return a->start < b->start;
                if (query.sort == "self") return a->self > b->self;
                return a->duration > b->duration;
            });
            // Legacy wait is the main thread joining the worker, distinct from the worker's own waits.
            const float render_ms = capture.covered[ProfilerTrace::Render];
            json += ",\"render_thread_enabled\":" + json_bool(meta.render_thread);
            json += ",\"render_thread_ms\":" + json_number(render_ms);
            json += ",\"render_thread_active_ms\":" + json_number(capture.render_active);
            json += ",\"render_thread_wait_ms\":" + json_number(join_ms);
            json += ",\"render_thread_overlap_ms\":" + json_number(std::max(0.0f, render_ms - join_ms));
            json += ",\"cpu_stuttering\":" + json_bool(Profiler::IsCpuStuttering());
            json += ",\"gpu_stuttering\":" + json_bool(Profiler::IsGpuStuttering());
            json += ",\"update_interval_sec\":" + json_number(Profiler::GetUpdateInterval());
            json += ",\"visualized\":" + json_bool(Profiler::IsVisualized());

            const auto& rhi = capture.rhi;
            json += ",\"rhi\":{\"draw_calls\":" + std::to_string(rhi.draws);
            json += ",\"compute_dispatches\":" + std::to_string(rhi.dispatches);
            json += ",\"pipeline_count\":" + std::to_string(rhi.pipeline_count);
            if (Profiler::TracksBarriersAndPipelineBinds())
            {
                json += ",\"pipeline_barriers\":" + std::to_string(rhi.barrier_batches);
                json += ",\"layout_barriers\":" + std::to_string(rhi.layout_transitions);
                json += ",\"pipeline_bindings\":" + std::to_string(rhi.pipeline_binds);
            }
            json += ",\"timestamps_dropped\":" + std::to_string(rhi.timestamps_dropped) + "}";

            // These legacy diagnostics aren't stored per frame. Keep their time domain explicit.
            json += ",\"live_fields\":[\"cpu_stuttering\",\"gpu_stuttering\",\"geometry_pages\",\"memory.heap_allocated_mb\",\"memory.heap_peak_mb\","
                    "\"memory.live_allocations\",\"memory.allocations_last_frame\",\"memory.frame_allocator_bytes_last_frame\"]";
            const auto pages = GeometryBuffer::GetPageStatistics();
            json += ",\"geometry_pages\":{\"resident\":" + std::to_string(pages.resident);
            json += ",\"medium_resident\":" + std::to_string(pages.medium_resident);
            json += ",\"medium_peak\":" + std::to_string(pages.medium_peak);
            json += ",\"large_resident\":" + std::to_string(pages.large_resident);
            json += ",\"large_peak\":" + std::to_string(pages.large_peak);
            json += ",\"pending\":" + std::to_string(pages.pending);
            json += ",\"requested\":" + std::to_string(pages.requested);
            json += ",\"uploads\":" + std::to_string(pages.uploads);
            json += ",\"evictions\":" + std::to_string(pages.evictions) + "}";
            json += ",\"memory\":{\"heap_allocated_mb\":" + json_number(Allocator::GetMemoryAllocatedMb());
            json += ",\"heap_peak_mb\":" + json_number(Allocator::GetMemoryAllocatedPeakMb());
            json += ",\"process_mb\":" + json_number(meta.ram_used_mb);
            json += ",\"vram_used_mb\":" + json_number(meta.vram_used_mb) + ",\"vram_budget_mb\":" + json_number(meta.vram_budget_mb);
            json += ",\"live_allocations\":" + std::to_string(Allocator::GetAllocationCount());
            json += ",\"allocations_last_frame\":" + std::to_string(Allocator::GetAllocationsLastFrame());
            json += ",\"frame_allocator_bytes_last_frame\":" + std::to_string(FrameAllocator::GetBytesLastFrame()) + "}";

            const size_t begin = std::min<size_t>(query.offset, blocks.size());
            const size_t end = std::min(blocks.size(), begin + query.top);
            json += ",\"time_block_count\":" + std::to_string(blocks.size());
            json += ",\"next_offset\":" + (end < blocks.size() && end > begin ? std::to_string(end) : "null");
            json += ",\"time_blocks\":[";
            for (size_t i = begin; i < end; i++)
            {
                const auto& b = *blocks[i];
                if (i != begin) json += ",";
                const bool cpu = ProfilerTrace::IsCpu(b.lane);
                const char* lane = ProfilerTrace::LaneName(b.lane);
                json += "{\"name\":" + json_string(b.name) + ",\"type\":" + json_string(cpu ? "cpu" : "gpu");
                json += ",\"lane\":" + json_string(lane) + ",\"queue\":" + json_string(cpu ? "none" : lane);
                json += ",\"id\":" + std::to_string(b.id) + ",\"parent_id\":" + std::to_string(b.parent_id);
                json += ",\"origin_frame\":" + std::to_string(b.origin_frame);
                json += ",\"duration_ms\":" + json_number(b.duration) + ",\"self_ms\":" + json_number(b.self);
                json += ",\"start_ms\":" + json_number(b.start) + ",\"end_ms\":" + json_number(b.end);
                json += ",\"tree_depth\":" + std::to_string(b.depth) + ",\"wait\":" + json_bool(b.wait);
                json += ",\"submission\":" + json_bool(b.submission) + "}";
            }
            json += "],\"history\":[";
            const size_t last = history.size() - std::min<size_t>(history.size(), query.history_offset);
            const size_t first = last - std::min<size_t>(last, query.history);
            for (size_t i = first; i < last; ++i)
            {
                if (i != first) json += ",";
                const auto& h = history[i];
                json += "{\"frame\":" + std::to_string(h.revision) + ",\"frame_ms\":" + json_number(h.wall);
                json += ",\"main_ms\":" + json_number(h.main_active) + ",\"render_ms\":" + json_number(h.render_active);
                json += ",\"gpu_ms\":" + (h.has_gpu && h.calibrated ? json_number(h.gpu_covered) : "null");
                json += ",\"reliable\":" + json_bool(h.Reliable()) + "}";
            }
            json += "]";
            append_profiler_analysis(json, index, query);
            return json + "}";
        }

        // action start records every allocation of min_size bytes or more (default 0), report lists the busiest call sites, stop ends recording
        std::string command_memory_allocation_sites(const McpRequest& request)
        {
            const std::string action = to_lower_copy(get_argument(request, "action").value_or("report"));

            uint64_t min_size = 0;
            if (const std::optional<std::string> value = get_argument(request, "min_size"))
            {
                parse_uint64(*value, min_size);
            }

            uint64_t top = 20;
            if (const std::optional<std::string> value = get_argument(request, "top"))
            {
                parse_uint64(*value, top);
            }

            if (action == "start")
            {
                Allocator::SetAllocationCensus(true, static_cast<size_t>(min_size));
            }
            else if (action == "stop")
            {
                Allocator::SetAllocationCensus(false, 0);
            }
            else if (action != "report")
            {
                return "{\"ok\":false,\"error\":\"action must be start, report or stop\"}";
            }

            std::string json = "{\"ok\":true";
            json += ",\"recording\":" + json_bool(Allocator::IsAllocationCensusEnabled());
            json += ",\"allocations_last_frame\":" + std::to_string(Allocator::GetAllocationsLastFrame());
            json += ",\"sites\":[";
            if (action == "report")
            {
                const std::vector<AllocationSite> sites = Allocator::GetBusiestAllocationSites(static_cast<uint32_t>(top));
                for (size_t i = 0; i < sites.size(); i++)
                {
                    if (i != 0)
                    {
                        json += ",";
                    }
                    json += "{\"allocations\":" + std::to_string(sites[i].allocations_total);
                    json += ",\"live_allocations\":" + std::to_string(sites[i].live_allocations);
                    json += ",\"live_bytes\":" + std::to_string(sites[i].live_bytes);
                    json += ",\"call_stack\":" + json_string(sites[i].call_stack);
                    json += "}";
                }
            }
            json += "]}";
            return json;
        }

        std::string command_cvar_list()
        {
            std::string json = "{\"ok\":true,\"cvars\":[";
            bool first = true;
            for (const auto& [name, cvar] : ConsoleRegistry::Get().GetAll())
            {
                if (!first)
                {
                    json += ",";
                }
                first = false;

                std::optional<std::string> value = ConsoleRegistry::Get().GetValueAsString(name);
                json += "{";
                json += "\"name\":" + json_string(std::string(name));
                json += ",\"type\":" + json_string(cvar_type(*cvar.m_value_ptr));
                json += ",\"hint\":" + json_string(std::string(cvar.m_hint));
                json += ",\"value\":" + json_string(value.value_or(""));
                json += "}";
            }
            json += "],\"resource_cleanup_failures\":[";
            first = true;
            for (const std::string& file : World::GetLastResourceCleanupFailures())
            {
                if (!first)
                {
                    json += ",";
                }
                first = false;
                json += json_string(file);
            }
            json += "]}";
            return json;
        }

        std::string command_cvar_get(const McpRequest& request)
        {
            const std::optional<std::string> name = get_argument(request, "name");
            if (!name)
            {
                return json_error("missing name");
            }

            ConsoleVariable* cvar = ConsoleRegistry::Get().Find(*name);
            if (cvar == nullptr)
            {
                return json_error("cvar not found");
            }

            std::optional<std::string> value = ConsoleRegistry::Get().GetValueAsString(*name);
            if (!value)
            {
                return json_error("cvar value is unsupported");
            }

            const std::vector<std::string>& failures = World::GetLastResourceCleanupFailures();
            std::string json = "{\"ok\":" + json_bool(failures.empty());
            json += ",\"name\":" + json_string(*name);
            json += ",\"type\":" + json_string(cvar_type(*cvar->m_value_ptr));
            json += ",\"hint\":" + json_string(std::string(cvar->m_hint));
            json += ",\"value\":" + json_string(*value);
            json += "}";
            return json;
        }

        std::string command_cvar_set(const McpRequest& request)
        {
            const std::optional<std::string> name  = get_argument(request, "name");
            const std::optional<std::string> value = get_argument(request, "value");
            if (!name || !value)
            {
                return json_error("missing name or value");
            }

            if (is_blocked_cvar(*name))
            {
                return json_error("cvar is blocked by MCP");
            }

            if (ConsoleRegistry::Get().Find(*name) == nullptr)
            {
                return json_error("cvar not found");
            }

            // agent changes are session only unless asked, spartan.xml keeps the user's value
            bool persist = false;
            if (const std::optional<std::string> persist_arg = get_argument(request, "persist"))
            {
                if (!parse_bool(*persist_arg, persist))
                {
                    return json_error("persist must be true or false");
                }
            }
            if (persist)
            {
                Settings::ClearSessionOnly(*name);
            }
            else
            {
                Settings::MarkSessionOnly(*name);
            }

            if (!ConsoleRegistry::Get().SetValueFromString(*name, *value))
            {
                return json_error("failed to set cvar");
            }

            std::string json = command_cvar_get(request);
            json.insert(json.size() - 1, ",\"persisted\":" + json_bool(!Settings::IsSessionOnly(*name)));
            return json;
        }

        std::string shader_stage_name(RHI_Shader_Type stage)
        {
            switch (stage)
            {
                case RHI_Shader_Type::Vertex:  return "vertex";
                case RHI_Shader_Type::Hull:    return "hull";
                case RHI_Shader_Type::Domain:  return "domain";
                case RHI_Shader_Type::Pixel:   return "pixel";
                case RHI_Shader_Type::Compute: return "compute";
                default:                       return "other";
            }
        }

        std::string command_shader_reload(const McpRequest& request)
        {
            const std::string filter = to_lower_copy(get_argument(request, "name").value_or(""));
            bool force = false;
            if (const std::optional<std::string> force_arg = get_argument(request, "force"))
            {
                if (!parse_bool(*force_arg, force))
                {
                    return json_error("force must be true or false");
                }
            }
            if (force && filter.empty())
            {
                return json_error("force needs a name filter, recompiling every shader at once stalls the engine for minutes");
            }

            std::unordered_map<std::string, std::string> disk_sources;
            auto read_disk = [&disk_sources](const std::string& path) -> const std::string&
            {
                auto it = disk_sources.find(path);
                if (it == disk_sources.end())
                {
                    std::ifstream in(path);
                    std::stringstream content;
                    content << in.rdbuf();
                    it = disk_sources.emplace(path, content.str()).first;
                }
                return it->second;
            };

            std::string recompiled = "[";
            std::string failed     = "[";
            uint32_t recompiled_count = 0;
            uint32_t compiling_count  = 0;
            uint32_t failed_count     = 0;
            uint32_t matched_count    = 0;
            for (const std::shared_ptr<RHI_Shader>& shader : Renderer::GetShaders())
            {
                if (!shader || shader->GetFilePath().empty())
                {
                    continue;
                }

                // a first compile is still filling in the include list on a worker
                if (shader->GetCompilationState() == RHI_ShaderCompilationState::Compiling)
                {
                    compiling_count++;
                    continue;
                }

                const std::vector<std::string>& file_paths = shader->GetFilePaths();
                if (!filter.empty())
                {
                    bool matches = false;
                    for (const std::string& file_path : file_paths)
                    {
                        if (to_lower_copy(FileSystem::GetFileNameFromFilePath(file_path)).find(filter) != std::string::npos)
                        {
                            matches = true;
                            break;
                        }
                    }
                    if (!matches)
                    {
                        continue;
                    }
                }
                matched_count++;

                const RHI_ShaderCompilationState state = shader->GetCompilationState();
                if (state == RHI_ShaderCompilationState::Compiling || shader->IsReloading())
                {
                    compiling_count++;
                    continue;
                }

                bool changed = force;
                const std::vector<std::string>& sources = shader->GetSources();
                for (size_t i = 0; !changed && i < file_paths.size() && i < sources.size(); i++)
                {
                    changed = read_disk(file_paths[i]) != sources[i];
                }

                if (!changed)
                {
                    if (state == RHI_ShaderCompilationState::Failed || shader->ReloadFailed())
                    {
                        if (failed_count++ != 0)
                        {
                            failed += ",";
                        }
                        failed += json_string(shader->GetObjectName());
                    }
                    continue;
                }

                shader->Compile(shader->GetShaderStage(), shader->GetFilePath(), true, shader->GetVertexType());
                if (recompiled_count++ != 0)
                {
                    recompiled += ",";
                }
                recompiled += "{\"name\":" + json_string(shader->GetObjectName());
                recompiled += ",\"stage\":" + json_string(shader_stage_name(shader->GetShaderStage())) + "}";
                compiling_count++;
            }
            recompiled += "]";
            failed     += "]";

            std::string json = "{\"ok\":true";
            json += ",\"shader_directory\":" + json_string(ResourceCache::GetResourceDirectory(ResourceDirectory::Shaders));
            json += ",\"matched\":" + std::to_string(matched_count);
            json += ",\"recompiled_count\":" + std::to_string(recompiled_count);
            json += ",\"recompiled\":" + recompiled;
            json += ",\"compiling\":" + std::to_string(compiling_count);
            json += ",\"failed\":" + failed;
            json += ",\"note\":" + json_string(compiling_count != 0 ?
                "compiling in the background, call shader_reload again until compiling is 0, then check failed and console_read for compiler errors" :
                "nothing is compiling");
            json += "}";
            return json;
        }

        std::string command_console_read(const McpRequest& request)
        {
            uint32_t limit = 100;
            if (const std::optional<std::string> limit_arg = get_argument(request, "limit"))
            {
                uint64_t parsed = 0;
                if (!parse_uint64(*limit_arg, parsed) || parsed == 0 || parsed > 500)
                {
                    return json_error("limit must be between 1 and 500");
                }

                limit = static_cast<uint32_t>(parsed);
            }

            LogType minimum_type = LogType::Info;
            if (const std::optional<std::string> minimum_type_arg = get_argument(request, "minimum_type"))
            {
                const std::optional<LogType> parsed = log_type_from_name(*minimum_type_arg);
                if (!parsed)
                {
                    return json_error("minimum_type must be info, warning, or error");
                }

                minimum_type = *parsed;
            }

            std::vector<LogCmd> entries = Log::GetRecentEntries(500);
            std::vector<LogCmd> filtered_entries;
            filtered_entries.reserve(limit);
            for (auto it = entries.rbegin(); it != entries.rend(); ++it)
            {
                if (!log_type_passes_filter(it->type, minimum_type))
                {
                    continue;
                }

                filtered_entries.emplace_back(*it);
                if (filtered_entries.size() >= limit)
                {
                    break;
                }
            }
            std::reverse(filtered_entries.begin(), filtered_entries.end());

            std::string json = "{\"ok\":true,\"entries\":[";
            bool first = true;
            for (const LogCmd& entry : filtered_entries)
            {
                if (!first)
                {
                    json += ",";
                }
                first = false;

                json += "{";
                json += "\"type\":" + json_string(log_type_to_string(entry.type));
                json += ",\"text\":" + json_string(entry.text);
                json += "}";
            }
            json += "]}";
            return json;
        }

        std::string command_renderer_debug_get()
        {
            std::string json = "{\"ok\":true,\"options\":" + renderer_debug_options_json() + ",\"values\":{";
            bool first = true;
            const std::vector<std::string> options =
            {
                "aabb", "volumes", "picking_ray", "grid", "transform_handle", "selection_outline", "entity_icons", "text_3d", "performance_metrics", "physics", "ragdoll", "wireframe", "meshlet_visualize", "cluster_visualize"
            };

            for (const std::string& option : options)
            {
                const std::optional<std::string> cvar = renderer_debug_cvar_from_name(option);
                if (!cvar)
                {
                    continue;
                }
                const std::optional<std::string> value = ConsoleRegistry::Get().GetValueAsString(*cvar);
                if (!value)
                {
                    continue;
                }
                if (!first)
                {
                    json += ",";
                }
                first = false;
                json += json_string(option) + ":" + json_string(*value);
            }

            json += "}}";
            return json;
        }

        std::string command_renderer_debug_set(const McpRequest& request)
        {
            const std::optional<std::string> option_arg = get_argument(request, "option");
            const std::optional<std::string> value_arg = get_argument(request, "value");
            if (!option_arg || !value_arg)
            {
                return json_error("missing option or value");
            }

            const std::optional<std::string> cvar = renderer_debug_cvar_from_name(to_lower_copy(*option_arg));
            if (!cvar)
            {
                return json_error("unknown renderer debug option");
            }

            std::string value = to_lower_copy(*value_arg);
            if (value == "true")
            {
                value = "1";
            }
            else if (value == "false")
            {
                value = "0";
            }

            if (!ConsoleRegistry::Get().SetValueFromString(*cvar, value))
            {
                return json_error("failed to set renderer debug option");
            }

            return command_renderer_debug_get();
        }
    void Register()
    {
        RegisterMcpCommand("profiler_snapshot", command_profiler_snapshot);
        RegisterMcpCommand("profiler_control", command_profiler_control);
        RegisterMcpCommand("memory_allocation_sites", command_memory_allocation_sites);
        RegisterMcpCommand("gpu_memory_snapshot", command_gpu_memory_snapshot);
        RegisterMcpCommand("profiler_record", command_profiler_record);
        RegisterMcpCommand("meshlet_snapshot", command_meshlet_snapshot);
        RegisterMcpCommand("cvar_list", [](const McpRequest&) { return command_cvar_list(); });
        RegisterMcpCommand("cvar_get", command_cvar_get);
        RegisterMcpCommand("cvar_set", command_cvar_set);
        RegisterMcpCommand("shader_reload", command_shader_reload);
        RegisterMcpCommand("console_read", command_console_read);
        RegisterMcpCommand("renderer_debug_get", [](const McpRequest&) { return command_renderer_debug_get(); });
        RegisterMcpCommand("renderer_debug_set", command_renderer_debug_set);
    }
}
