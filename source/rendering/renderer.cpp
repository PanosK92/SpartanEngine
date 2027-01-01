/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================================
#include "pch.h"
#include <mutex>
#include <unordered_set>
#include <unordered_map>
#include <future>
#include <optional>
#include <cmath>
#include "../math/intrinsics.h"
#include "renderer_internal.h"
#include "render_thread.h"
#include "materials/material.h"
#include "materials/ies_profile.h"
#include "passes/ocean_shore.h"
#include "../../data/shaders/shared_lighting.h"
#include "resources/geometry_buffer.h"
#include "resources/virtual_geometry.h"
#include "thread_pool.h"
#include "../profiling/renderdoc.h"
#include "../profiling/profiler.h"
#include "../core/window.h"
#include "../core/timer.h"
#include "../core/engine.h"
#include "../ui/imgui.h"
#include "../file_system/file_system.h"
#include "../input/input.h"
#include "../display/display.h"
#include "../rhi/device.h"
#include "../rhi/texture_streaming.h"
#include "../rhi/swap_chain.h"
#include "../rhi/queue.h"
#include "../rhi/buffer.h"
#include "../rhi/shader.h"
#include "../rhi/command_list.h"
#include "../rhi/compiler.h"
#include "../rhi/pipeline.h"
#include "../rhi/vendor_technology.h"
#include "../rhi/frame_generation.h"
#include "../rhi/acceleration_structure.h"
#include "../world/entity.h"
#include "../world/components/light.h"
#include "../world/components/camera.h"
#include "../world/components/volume.h"
#include "../world/components/render.h"
#include "../world/components/water.h"
#include "../world/components/terrain.h"
#include "../world/components/spline.h"
#include "../world/environment/weather.h"
#include "../world/world_systems.h"
#include "materials/surface_water.h"
#include "../core/progress_tracker.h"
#include "../math/rectangle.h"
#include "../resource/import/image_importer.h"
#include "../commands/console/console_commands.h"
#include "../error_handling/breadcrumbs.h"
#include "../memory/frame_allocator.h"
#include "../xr/xr.h"
#include "../video/video.h"
//==============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    static void record_video_frame(uint32_t index, RHI_Texture* composited);

    Renderer::State::~State() = default;

    Renderer::State& Renderer::state()
    {
        static Renderer::State s;
        return s;
    }

    namespace
    {
        struct QueuedTextureUpload
        {
            shared_ptr<RHI_Texture> texture;
            uint32_t x = 0, y = 0, width = 0, height = 0;
            vector<std::byte> data;
        };
        mutex queued_texture_uploads_mutex;

        // Diagnostic lighting for reference renders only. Keep file requests
        // separate from the sky owned by the world and its weather system.
        mutex reference_sky_mutex;
        string reference_sky_path;
        TConsoleVar<string> cvar_reference_sky("r.path_tracing_environment", "",
            "Optional linear equirectangular .hdr panorama. Set to off to use the world sky.",
            [](const CVarVariant& value)
            {
                lock_guard lock(reference_sky_mutex);
                const auto& path = get<string>(value);
                reference_sky_path = path == "off" ? "" : path;
            });
        TConsoleVar<float> cvar_reference_lux("r.path_tracing_environment_lux", 16500.0f,
            "Horizontal illuminance in lux for the reference panorama");

        shared_ptr<RHI_Texture> load_reference_sky(const string& path, float& lux)
        {
            auto texture = make_shared<RHI_Texture>();
            texture->SetFlags(RHI_Texture_Srv | RHI_Texture_DeferUpload);
            if (FileSystem::GetExtensionFromFilePath(path) != ".hdr" || !FileSystem::IsFile(path) ||
                !texture->LoadFromFile(path) || texture->GetFormat() != RHI_Format::R32G32B32A32_Float)
                return nullptr;

            // Integrate the cosine-weighted upper hemisphere. A captured HDR
            // panorama has relative exposure, so its mean pixel value alone
            // cannot set the illumination on a horizontal surface.
            const uint32_t w = texture->GetWidth();
            const uint32_t h = texture->GetHeight();
            const auto* mip = texture->GetMip(0, 0);
            if (!mip || w != 2 * h || !h || mip->bytes.size() != size_t(w) * h * 16)
                return nullptr;
            double sum = 0.0;
            for (uint32_t y = 0; y < h / 2; ++y)
            {
                const double angle = (y + 0.5) * math::pi / h;
                double row = 0.0;
                for (uint32_t x = 0; x < w; ++x)
                {
                    float rgb[3];
                    memcpy(rgb, mip->bytes.data() + (size_t(y) * w + x) * 16, sizeof(rgb));
                    row += 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
                }
                sum += row * sin(angle) * cos(angle);
            }
            lux = static_cast<float>(sum * (2.0 * math::pi * math::pi * lighting::lighting_luminous_efficacy) / (double(w) * h));
            if (!isfinite(lux) || lux <= 0.0f)
                return nullptr;
            texture->PrepareForGpu();
            SP_LOG_INFO("Reference sky loaded: %s (%ux%u, %.2f lux at unit scale)", path.c_str(), w, h, lux);
            return texture;
        }

        namespace pso_prewarm
        {
            constexpr uint32_t recipe_magic   = 0x50534F52u; // 'PSOR'
            constexpr uint32_t recipe_version = 2u;
            constexpr uint8_t  invalid_slot   = 0xFFu;

            struct GraphicsRecipeFileHeader
            {
                uint32_t magic               = recipe_magic;
                uint32_t version             = recipe_version;
                uint32_t recipe_size         = 0;
                uint32_t shader_max          = static_cast<uint32_t>(Renderer_Shader::max);
                uint32_t render_target_max   = static_cast<uint32_t>(Renderer_RenderTarget::max);
                uint32_t count               = 0;
            };

            struct GraphicsPsoRecipe
            {
                uint8_t shaders[static_cast<size_t>(RHI_Shader_Type::Max)] = {};
                uint8_t color_rts[rhi_max_render_target_count]             = {};
                uint8_t depth_rt                                           = invalid_slot;
                uint8_t vrs_rt                                             = invalid_slot;
                uint8_t uses_swapchain                                     = 0;
                uint8_t rasterizer_mode                                    = 0;
                uint8_t blend_mode                                         = 0;
                uint8_t depth_mode                                         = 0;
                uint8_t cull_mode                                          = 0;
                uint8_t primitive_topology                                 = 0;
                uint8_t is_multiview                                       = 0;
                char name[64]                                              = {};
            };

            struct RtRecipe
            {
                const char* name;
                Renderer_Shader raygen;
            };

            constexpr RtRecipe rt_recipes[] =
            {
                { "reflections_trace",  Renderer_Shader::reflections_ray_generation_r },
                { "ray_traced_shadows", Renderer_Shader::shadows_ray_generation_r     },
                { "ray_traced_shadows", Renderer_Shader::shadows_ray_generation_distant_r },
                { "restir_pt",          Renderer_Shader::restir_pt_ray_generation_r   },
            };

            mutex recipe_mutex;
            vector<GraphicsPsoRecipe> graphics_recipes;
            unordered_set<uint64_t> graphics_recipe_keys;
            vector<uint64_t> graphics_last_hash;
            array<uint64_t, static_cast<size_t>(Renderer_Shader::max)> compute_last_hash = {};
            array<uint64_t, sizeof(rt_recipes) / sizeof(rt_recipes[0])> rt_last_hash     = {};
            bool recipes_dirty        = false;
            double last_dirty_time_ms = 0.0;

            string get_recipe_cache_path()
            {
                return FileSystem::GetExecutableDirectory() + "/cache/pso_recipes_v2.bin";
            }

            uint64_t hash_recipe(const GraphicsPsoRecipe& r)
            {
                uint64_t h = 14695981039346656037ULL;
                auto mix = [&](const void* data, size_t size)
                {
                    const uint8_t* bytes = static_cast<const uint8_t*>(data);
                    for (size_t i = 0; i < size; ++i)
                    {
                        h ^= static_cast<uint64_t>(bytes[i]);
                        h *= 1099511628211ULL;
                    }
                };
                mix(r.shaders, sizeof(r.shaders));
                mix(r.color_rts, sizeof(r.color_rts));
                mix(&r.depth_rt, sizeof(r.depth_rt));
                mix(&r.vrs_rt, sizeof(r.vrs_rt));
                mix(&r.uses_swapchain, sizeof(r.uses_swapchain));
                mix(&r.rasterizer_mode, sizeof(r.rasterizer_mode));
                mix(&r.blend_mode, sizeof(r.blend_mode));
                mix(&r.depth_mode, sizeof(r.depth_mode));
                mix(&r.cull_mode, sizeof(r.cull_mode));
                mix(&r.primitive_topology, sizeof(r.primitive_topology));
                mix(&r.is_multiview, sizeof(r.is_multiview));
                return h;
            }

            void save_recipes_locked()
            {
                if (!recipes_dirty)
                {
                    return;
                }

                const string cache_dir = FileSystem::GetExecutableDirectory() + "/cache";
                FileSystem::CreateDirectory_(cache_dir);

                ofstream file(get_recipe_cache_path(), ios::binary | ios::trunc);
                if (!file.is_open())
                {
                    return;
                }

                GraphicsRecipeFileHeader header;
                header.recipe_size = static_cast<uint32_t>(sizeof(GraphicsPsoRecipe));
                header.count       = static_cast<uint32_t>(graphics_recipes.size());
                file.write(reinterpret_cast<const char*>(&header), sizeof(header));
                if (!graphics_recipes.empty())
                {
                    file.write(reinterpret_cast<const char*>(graphics_recipes.data()), static_cast<streamsize>(graphics_recipes.size() * sizeof(GraphicsPsoRecipe)));
                }
                recipes_dirty = false;
            }

            void load_recipes()
            {
                lock_guard<mutex> lock(recipe_mutex);
                graphics_recipes.clear();
                graphics_recipe_keys.clear();
                graphics_last_hash.clear();
                compute_last_hash.fill(0);
                rt_last_hash.fill(0);
                recipes_dirty = false;

                ifstream file(get_recipe_cache_path(), ios::binary);
                if (!file.is_open())
                {
                    return;
                }

                GraphicsRecipeFileHeader header = {};
                file.read(reinterpret_cast<char*>(&header), sizeof(header));
                if (
                    !file                                                                              ||
                    header.magic != recipe_magic                                                       ||
                    header.version != recipe_version                                                   ||
                    header.recipe_size != sizeof(GraphicsPsoRecipe)                                    ||
                    header.shader_max != static_cast<uint32_t>(Renderer_Shader::max)                   ||
                    header.render_target_max != static_cast<uint32_t>(Renderer_RenderTarget::max)      ||
                    header.count > 4096u
                )
                {
                    return;
                }

                vector<GraphicsPsoRecipe> loaded(header.count);
                if (header.count > 0)
                {
                    file.read(reinterpret_cast<char*>(loaded.data()), static_cast<streamsize>(loaded.size() * sizeof(GraphicsPsoRecipe)));
                    if (!file)
                    {
                        return;
                    }
                }

                for (const GraphicsPsoRecipe& recipe : loaded)
                {
                    const uint64_t key = hash_recipe(recipe);
                    if (graphics_recipe_keys.insert(key).second)
                    {
                        graphics_recipes.push_back(recipe);
                    }
                }
                graphics_last_hash.assign(graphics_recipes.size(), 0);
            }

            uint8_t find_shader_slot(const RHI_Shader* shader)
            {
                if (!shader)
                {
                    return invalid_slot;
                }
                const auto& shaders = Renderer::GetShaders();
                for (size_t i = 0; i < shaders.size(); ++i)
                {
                    if (shaders[i].get() == shader)
                    {
                        return static_cast<uint8_t>(i);
                    }
                }
                return invalid_slot;
            }

            uint8_t find_rt_slot(const RHI_Texture* texture)
            {
                if (!texture)
                {
                    return invalid_slot;
                }
                const auto& rts = Renderer::GetRenderTargets();
                for (size_t i = 0; i < rts.size(); ++i)
                {
                    if (rts[i].get() == texture)
                    {
                        return static_cast<uint8_t>(i);
                    }
                }
                return invalid_slot;
            }

            void record_graphics_pso(const RHI_PipelineState& pso)
            {
                if (!pso.IsGraphics() || !pso.name)
                {
                    return;
                }

                // imgui is trivial and has its own custom shaders
                if (strcmp(pso.name, "imgui") == 0)
                {
                    return;
                }

                GraphicsPsoRecipe recipe = {};
                fill(begin(recipe.shaders), end(recipe.shaders), invalid_slot);
                fill(begin(recipe.color_rts), end(recipe.color_rts), invalid_slot);
                recipe.depth_rt = invalid_slot;
                recipe.vrs_rt   = invalid_slot;

                bool has_any_shader = false;
                for (size_t i = 0; i < pso.shaders.size(); ++i)
                {
                    if (pso.shaders[i])
                    {
                        const uint8_t slot = find_shader_slot(pso.shaders[i]);
                        if (slot == invalid_slot)
                        {
                            return; // non-renderer shader (e.g. custom/imgui)
                        }
                        recipe.shaders[i] = slot;
                        has_any_shader    = true;
                    }
                }
                if (!has_any_shader)
                {
                    return;
                }

                recipe.uses_swapchain = pso.render_target_swapchain ? 1 : 0;
                for (size_t i = 0; i < rhi_max_render_target_count; ++i)
                {
                    if (pso.render_target_color_textures[i])
                    {
                        const uint8_t slot = find_rt_slot(pso.render_target_color_textures[i]);
                        if (slot == invalid_slot)
                        {
                            return; // temporary/secondary render target
                        }
                        recipe.color_rts[i] = slot;
                    }
                }
                if (pso.render_target_depth_texture)
                {
                    const uint8_t slot = find_rt_slot(pso.render_target_depth_texture);
                    if (slot == invalid_slot)
                    {
                        return;
                    }
                    recipe.depth_rt = slot;
                }
                if (pso.vrs_input_texture)
                {
                    const uint8_t slot = find_rt_slot(pso.vrs_input_texture);
                    if (slot == invalid_slot)
                    {
                        return;
                    }
                    recipe.vrs_rt = slot;
                }

                recipe.rasterizer_mode           = static_cast<uint8_t>(pso.rasterizer_mode);
                recipe.blend_mode                = static_cast<uint8_t>(pso.blend_mode);
                recipe.depth_mode                = static_cast<uint8_t>(pso.depth_mode);
                recipe.cull_mode                 = static_cast<uint8_t>(pso.cull_mode);
                recipe.primitive_topology        = static_cast<uint8_t>(pso.primitive_topology);
                recipe.is_multiview              = pso.is_multiview ? 1 : 0;
                snprintf(recipe.name, sizeof(recipe.name), "%s", pso.name);

                const uint64_t key = hash_recipe(recipe);
                lock_guard<mutex> lock(recipe_mutex);
                if (graphics_recipe_keys.insert(key).second)
                {
                    graphics_recipes.push_back(recipe);
                    graphics_last_hash.push_back(0);
                    recipes_dirty      = true;
                    last_dirty_time_ms = Timer::GetTimeMs();
                }
            }

            void initialize()
            {
                if (Engine::HasArgument("--bake-shaders") || Engine::IsStartupSmokeTest())
                {
                    return;
                }

                load_recipes();
                RHI_Pipeline::SetCreateCallback(record_graphics_pso);
            }

            void shutdown()
            {
                RHI_Pipeline::SetCreateCallback(nullptr);
                lock_guard<mutex> lock(recipe_mutex);
                save_recipes_locked();
                graphics_recipes.clear();
                graphics_recipe_keys.clear();
                graphics_last_hash.clear();
                compute_last_hash.fill(0);
                rt_last_hash.fill(0);
            }

            void tick()
            {
                if (Engine::HasArgument("--bake-shaders") || Engine::IsStartupSmokeTest())
                {
                    return;
                }

                // persist newly discovered graphics recipes once recording settles
                {
                    lock_guard<mutex> lock(recipe_mutex);
                    if (recipes_dirty && (Timer::GetTimeMs() - last_dirty_time_ms) > 5000.0)
                    {
                        save_recipes_locked();
                    }
                }

                // scale background pipeline submission to the compiler worker pool, feeding aggressively during startup/load
                const bool world_loaded          = World::GetCamera() != nullptr;
                const bool high_throughput       = !world_loaded || ProgressTracker::IsLoading();
                const uint32_t pipeline_workers  = max(1u, RHI_Compiler::Pipelines().GetWorkerCount());
                const uint32_t max_queued_pipelines = high_throughput ? max(32u, pipeline_workers * 4u) : max(16u, pipeline_workers * 2u);
                const uint32_t max_per_frame        = high_throughput ? 64u : max(8u, pipeline_workers * 2u);
                uint32_t submitted_this_frame       = 0;

                auto can_submit = [&]()
                {
                    return submitted_this_frame < max_per_frame && RHI_Compiler::Pipelines().GetPendingCount() < max_queued_pipelines;
                };

                const auto& shaders     = Renderer::GetShaders();
                const auto& rts         = Renderer::GetRenderTargets();

                // Defer the inactive lighting paths until requested. They still
                // use the normal on-demand pipeline lookup on the first active frame.
                const bool prewarm_restir      = cvar_restir_pt.GetValueAs<bool>();
                const bool prewarm_deferred    = !prewarm_restir && !cvar_path_tracing.GetValueAs<bool>();
                const bool prewarm_gi          = prewarm_deferred && cvar_ray_traced_gi.GetValue() == 1.0f;
                const bool prewarm_reflections = prewarm_deferred && cvar_ray_traced_reflections.GetValue() == 1.0f;
                const bool prewarm_split_rc    = Renderer::WantsSplitRc();

                // 1. compute PSOs (100% deterministic from each compute shader)
                for (size_t i = 0; i < shaders.size() && can_submit(); ++i)
                {
                    const auto slot = static_cast<Renderer_Shader>(i);
                    if ((!prewarm_split_rc && slot >= Renderer_Shader::split_rc_reset_c && slot <= Renderer_Shader::split_rc_diagnostic_c) ||
                        (!prewarm_reflections && slot != Renderer_Shader::reflections_apply_c &&
                         slot >= Renderer_Shader::reflections_ray_generation_r && slot < Renderer_Shader::shadows_ray_generation_r) ||
                        (!prewarm_restir && slot >= Renderer_Shader::restir_pt_temporal_c && slot <= Renderer_Shader::restir_pt_repair_c) ||
                        (!prewarm_gi && slot >= Renderer_Shader::rt_gi_probe_place_c && slot <= Renderer_Shader::rt_gi_denoise_c))
                    {
                        continue;
                    }

                    RHI_Shader* shader = shaders[i].get();
                    if (!shader || shader->GetShaderStage() != RHI_Shader_Type::Compute || !shader->IsCompiled() || !shader->GetRhiResource())
                    {
                        continue;
                    }

                    const uint64_t shader_hash = shader->GetHash();
                    if (shader_hash == 0 || compute_last_hash[i] == shader_hash)
                    {
                        continue;
                    }

                    RHI_PipelineState pso;
                    pso.shaders[RHI_Shader_Type::Compute] = shader;
                    pso.name                              = shader->GetObjectName().c_str();
                    pso.background                        = true;
                    pso.Prepare();

                    RHI_Pipeline* pipeline = nullptr;
                    RHI_Device::GetOrCreatePipeline(pso, pipeline);
                    compute_last_hash[i] = shader_hash;
                    ++submitted_this_frame;
                }

                // 2. ray-tracing PSOs
                if (RHI_Device::Caps().ray_tracing)
                {
                    for (size_t i = 0; i < sizeof(rt_recipes) / sizeof(rt_recipes[0]) && can_submit(); ++i)
                    {
                        const RtRecipe& rt = rt_recipes[i];
                        if ((!prewarm_restir && rt.raygen == Renderer_Shader::restir_pt_ray_generation_r) ||
                            (!prewarm_reflections && rt.raygen == Renderer_Shader::reflections_ray_generation_r))
                        {
                            continue;
                        }

                        RHI_Shader* raygen = shaders[static_cast<size_t>(rt.raygen)].get();
                        RHI_Shader* miss   = shaders[static_cast<size_t>(Renderer_Shader::ray_miss_r)].get();
                        RHI_Shader* hit    = shaders[static_cast<size_t>(Renderer_Shader::ray_hit_r)].get();
                        if (!raygen || !miss || !hit || !raygen->IsCompiled() || !miss->IsCompiled() || !hit->IsCompiled())
                        {
                            continue;
                        }
                        if (!raygen->GetRhiResource() || !miss->GetRhiResource() || !hit->GetRhiResource())
                        {
                            continue;
                        }

                        uint64_t combined = 0;
                        combined = rhi_hash_combine(combined, raygen->GetHash());
                        combined = rhi_hash_combine(combined, miss->GetHash());
                        combined = rhi_hash_combine(combined, hit->GetHash());
                        if (combined == 0 || rt_last_hash[i] == combined)
                        {
                            continue;
                        }

                        RHI_PipelineState pso;
                        pso.name                                    = rt.name;
                        pso.shaders[RHI_Shader_Type::RayGeneration] = raygen;
                        pso.shaders[RHI_Shader_Type::RayMiss]       = miss;
                        pso.shaders[RHI_Shader_Type::RayHit]        = hit;
                        pso.background                              = true;
                        pso.Prepare();

                        RHI_Pipeline* pipeline = nullptr;
                        RHI_Device::GetOrCreatePipeline(pso, pipeline);
                        rt_last_hash[i] = combined;
                        ++submitted_this_frame;
                    }
                }

                // 3. cached graphics PSO recipes from previous runs
                lock_guard<mutex> lock(recipe_mutex);
                for (size_t i = 0; i < graphics_recipes.size() && can_submit(); ++i)
                {
                    const GraphicsPsoRecipe& r = graphics_recipes[i];

                    bool ready        = true;
                    bool has_shader   = false;
                    uint64_t combined = 0;
                    for (size_t s = 0; s < size(r.shaders); ++s)
                    {
                        if (r.shaders[s] == invalid_slot)
                        {
                            continue;
                        }
                        if (r.shaders[s] >= shaders.size())
                        {
                            ready = false;
                            break;
                        }
                        RHI_Shader* shader = shaders[r.shaders[s]].get();
                        if (!shader || !shader->IsCompiled() || !shader->GetRhiResource() || static_cast<size_t>(shader->GetShaderStage()) != s)
                        {
                            ready = false;
                            break;
                        }
                        combined       = rhi_hash_combine(combined, shader->GetHash());
                        has_shader     = true;
                    }
                    if (!ready || !has_shader || combined == 0 || graphics_last_hash[i] == combined)
                    {
                        continue;
                    }

                    RHI_PipelineState pso;
                    pso.name               = r.name[0] ? r.name : "prewarm_graphics";
                    pso.rasterizer_mode    = static_cast<RHI_RasterizerMode>(r.rasterizer_mode);
                    pso.blend_mode         = static_cast<RHI_BlendMode>(r.blend_mode);
                    pso.depth_mode         = static_cast<RHI_DepthMode>(r.depth_mode);
                    pso.cull_mode          = static_cast<RHI_CullMode>(r.cull_mode);
                    pso.primitive_topology = static_cast<RHI_PrimitiveTopology>(r.primitive_topology);
                    pso.is_multiview       = r.is_multiview != 0;
                    pso.background         = true;
                    for (size_t s = 0; s < size(r.shaders); ++s)
                    {
                        if (r.shaders[s] != invalid_slot)
                            pso.shaders[s] = shaders[r.shaders[s]].get();
                    }

                    bool has_target = false;
                    if (r.uses_swapchain)
                    {
                        pso.render_target_swapchain = RHI_Device::GetSwapChain();
                        if (!pso.render_target_swapchain || pso.render_target_swapchain->GetWidth() == 0 || pso.render_target_swapchain->GetHeight() == 0)
                        {
                            continue;
                        }
                        has_target = true;
                    }
                    for (size_t c = 0; c < rhi_max_render_target_count; ++c)
                    {
                        if (r.color_rts[c] == invalid_slot)
                        {
                            continue;
                        }
                        if (r.color_rts[c] >= rts.size() || !rts[r.color_rts[c]] || rts[r.color_rts[c]]->GetWidth() == 0 || rts[r.color_rts[c]]->GetHeight() == 0)
                        {
                            ready = false;
                            break;
                        }
                        pso.render_target_color_textures[c] = rts[r.color_rts[c]].get();
                        has_target = true;
                    }
                    if (!ready)
                    {
                        continue;
                    }
                    if (r.depth_rt != invalid_slot)
                    {
                        if (r.depth_rt >= rts.size() || !rts[r.depth_rt] || rts[r.depth_rt]->GetWidth() == 0 || rts[r.depth_rt]->GetHeight() == 0)
                        {
                            continue;
                        }
                        pso.render_target_depth_texture = rts[r.depth_rt].get();
                        has_target = true;
                    }
                    if (r.vrs_rt != invalid_slot)
                    {
                        if (r.vrs_rt >= rts.size() || !rts[r.vrs_rt])
                        {
                            continue;
                        }
                        pso.vrs_input_texture = rts[r.vrs_rt].get();
                    }
                    if (!has_target)
                    {
                        continue;
                    }

                    pso.Prepare();

                    RHI_Pipeline* pipeline = nullptr;
                    RHI_Device::GetOrCreatePipeline(pso, pipeline);
                    graphics_last_hash[i] = combined;
                    ++submitted_this_frame;
                }
            }
        }
        vector<QueuedTextureUpload> queued_texture_uploads;

        // set by TickUploadMaterials, consumed by UpdateAccelerationStructures
        bool materials_uploaded_this_frame = false;
        // the material every slot of the uploaded table went to, and the ones UpdateMaterials is asked to rewrite in place
        array<uint64_t, rhi_max_array_size> material_slot_owners = {};
        vector<Material*> material_values_to_upload;
        // Residency swaps replace SRVs without changing material slots or ray tracing geometry.
        bool bindless_textures_dirty = false;

        vector<Render*> frame_render_candidates;
        vector<Render*> frame_radial_blur_candidates;

        void draw_watermark()
        {
            if (!cvar_watermark.GetValueAs<bool>() || Engine::IsHeadless() || world_systems::GetConfig().watermark_text.empty())
            {
                return;
            }

            shared_ptr<Font>& font = Renderer::GetFont(Renderer_Font::CinematicLabel);
            if (!font)
            {
                return;
            }

            // corners as screen fractions, the top right one is left to the performance overlay while it shows
            static const Vector2 corners[] = { Vector2(0.0f, 0.0f), Vector2(0.0f, 1.0f), Vector2(1.0f, 1.0f), Vector2(1.0f, 0.0f) };
            static uint32_t corner  = 1;
            static float elapsed    = 0.0f;
            static uint32_t seed    = 0x9e3779b9u;

            const float interval = max(cvar_watermark_interval.GetValue(), 2.0f);
            const float fade     = 0.75f;
            elapsed += static_cast<float>(Timer::GetDeltaTimeRealSec());
            if (elapsed >= interval)
            {
                elapsed               = fmod(elapsed, interval);
                const uint32_t count  = cvar_performance_metrics.GetValueAs<bool>() ? 3 : 4;
                seed                  = seed * 1664525u + 1013904223u;
                corner                = (corner + 1 + (seed >> 16) % (count - 1)) % count;
            }
            corner = cvar_performance_metrics.GetValueAs<bool>() && corner == 3 ? 0 : corner;

            const float alpha = clamp(min(elapsed, interval - elapsed) / fade, 0.0f, 1.0f);
            if (alpha <= 0.0f)
            {
                return;
            }

            // sized in 1080p pixels and scaled to the output height
            const char* text       = world_systems::GetConfig().watermark_text.c_str();
            const float width_px   = static_cast<float>(Renderer::GetViewport().width);
            const float height_px  = static_cast<float>(Renderer::GetViewport().height);
            const float unit       = height_px / 1080.0f;
            const float scale      = unit * 22.0f / font->GetPixelSize();
            const float tracking   = 1.5f * unit;
            const float margin     = 32.0f * unit;
            const float text_w     = font->GetTextWidth(text, false, tracking, scale);
            const float text_h     = font->GetLineHeight() * scale;
            const Vector2& anchor  = corners[corner];
            const float x          = margin + (width_px - text_w - margin * 2.0f) * anchor.x;
            const float y          = margin + (height_px - text_h - margin * 2.0f) * anchor.y;
            const float shadow     = 1.5f * unit;

            font->AddText(text, Vector2(x + shadow, y + shadow), Color(0.0f, 0.0f, 0.0f, 0.3f * alpha), false, tracking, scale);
            font->AddText(text, Vector2(x, y), Color(1.0f, 1.0f, 1.0f, 0.55f * alpha), false, tracking, scale);
        }
    }

    namespace
    {
        const uint8_t  swap_chain_buffer_count    = 2;

        // the hdr frame and the sdr tonemap of it, read back on the frame they were rendered, the pair an hdr jpeg is built from
        struct screenshot_hdr_pair
        {
            shared_ptr<RHI_Buffer> frame;
            shared_ptr<RHI_Buffer> sdr;
            uint32_t width            = 0;
            uint32_t height           = 0;
            uint32_t bits_per_channel = 0;
            // the size the frame is saved at, the frame resized to the shape of the viewport it is shown in
            uint32_t save_width       = 0;
            uint32_t save_height      = 0;
        };

        struct screenshot_request
        {
            string file_path;
            string png_path;
            string exr_path;
            string hdr_path;
            // how the frame on screen is encoded
            ImageColorSpace frame_color_space = ImageColorSpace::LinearRec709;
            bool save_exr = false;
            // an hdr gameplay frame uses a jpeg with an embedded sdr rendition
            bool save_hdr = false;
            // luminance the frame on screen puts sdr white at, zero when that frame is sdr
            float hdr_white_nits = 0.0f;
            // screenshot_sdr holds this request's frame tonemapped for sdr
            bool sdr_frame_rendered = false;
            bool restir_radiance = false;
            bool restir_specular = false;
            bool pending  = false;
            bool ready    = false;
            bool secondary_view = false;
            bool ui = false;
            // the editor replayed its ui over the viewport into the ui target, saved cropped to the viewport
            bool viewport_ui = false;
            uint32_t crop_x      = 0;
            uint32_t crop_y      = 0;
            uint32_t crop_width  = 0;
            uint32_t crop_height = 0;
            // the editor took the ui target for a replay over the viewport and has not recorded it yet
            bool viewport_ui_owed = false;
            // frames the editor has tried to replay its ui, a replay drops its draws while its pipeline compiles
            uint32_t ui_replay_attempts = 0;
            uint64_t secondary_generation = 0;
        };

        // a replay that still has not landed after this many frames is given up on, so a pipeline that never compiles cannot hold every later capture
        const uint32_t screenshot_ui_replay_attempts_max = 300;

        // luminance the gran turismo 7 tonemapper puts sdr white at in an hdr frame, gt7_sdr_paper_white in output.hlsl
        const float screenshot_gt7_white_nits = 250.0f;

        mutex screenshot_mutex;
        screenshot_request screenshot;
        // captures of the secondary view queue here, apart from the main view, so an asset preview being
        // written never refuses a viewport screenshot and a viewport screenshot never strands a preview
        screenshot_request secondary_capture;
        shared_ptr<RHI_Texture> screenshot_ui_target;
        shared_ptr<RHI_Texture> screenshot_ui_hdr_target;
        atomic<bool> video_ready = false;

        struct VideoReadback
        {
            shared_ptr<RHI_Buffer> buffer;
            Video::FrameRequest request;
            bool pending = false;
        };

        struct VideoCapture
        {
            array<VideoReadback, renderer_draw_data_buffer_count> slots;
            // The encoder reads these in place and shares ownership until it is done with a frame.
            vector<shared_ptr<RHI_Buffer>> buffers;
            shared_ptr<RHI_Texture> ui;
            shared_ptr<RHI_Texture> nv12;
            RHI_Texture* sdr_frame = nullptr;
            bool requested = false;
        } video;

        // RotateFrameBuffers has already waited for this slot's graphics submission,
        // including the HUD. Only copy the completed frame, never wait on the new one.
        void prepare_video_frame(uint32_t index, bool render_world)
        {
            VideoReadback& slot = video.slots[index];
            if (slot.pending)
            {
                Video::SubmitFrame(shared_ptr<const uint8_t>(slot.buffer, static_cast<const uint8_t*>(slot.buffer->GetMappedData())), slot.request);
                slot.pending = false;
            }
            slot.buffer.reset();
            slot.request = {};

            video.sdr_frame = nullptr;
            video.requested = false;
            if (!Video::IsRecording())
            {
                // The last frames are still being encoded while saving. Release them here, never on the encoder thread.
                if (!Video::IsSaving())
                    video.buffers.clear();
                video.ui.reset();
                video.nv12.reset();
                return;
            }

            RHI_Shader* shader = Renderer::GetShader(Renderer_Shader::video_nv12_c);
            video.requested = render_world && !Xr::IsSessionRunning() && shader && shader->IsCompiled() && Video::RequestFrame(slot.request);
        }
        uint32_t screenshot_index = 0;
        atomic<uint32_t> screenshot_saves_in_flight = 0;
        atomic<uint32_t> screenshot_save_failures   = 0;
        bool clean_capture       = false;
        bool camera_cut_pending  = false;
        Entity* secondary_camera_request = nullptr;
        Entity* secondary_render_root_request = nullptr;
        Entity* secondary_render_root_active = nullptr;
        Renderer_SecondaryViewMode secondary_view_mode_request =
            Renderer_SecondaryViewMode::Solid;
        Renderer_SecondaryViewMode secondary_view_mode_active =
            Renderer_SecondaryViewMode::Solid;
        Renderer_SecondaryViewBackdrop secondary_view_backdrop_request =
            Renderer_SecondaryViewBackdrop::Sky;
        Renderer_SecondaryViewBackdrop secondary_view_backdrop_active =
            Renderer_SecondaryViewBackdrop::Sky;
        uint32_t secondary_view_width_request = 1;
        uint32_t secondary_view_height_request = 1;
        uint64_t secondary_view_request_generation = 0;
        uint64_t secondary_view_active_generation = 0;
        uint64_t secondary_view_ready_generation = 0;
        shared_ptr<RHI_Texture> secondary_view_output;
        shared_ptr<RHI_Texture> frame_reference;
        atomic<bool> reference_pending = false;
        Renderer::ViewState primary_view;
        Renderer::ViewState preview_view;
        Renderer::ViewState* active_view = &primary_view;
        bool secondary_view_ready = false;
        // the temporal frame index of the primary camera, nrd treats any gap in it as a camera cut
        // and throws its history away, so a frame lent to a secondary view must not advance it

        // loading is read once per frame, worker threads flip it at any moment, and a frame that enabled
        // tracing before the flip and then skipped the tlas update after it traced against stale structures
        bool frame_is_loading = false;

        bool is_secondary_view_entity(Entity* entity)
        {
            return
                !secondary_render_root_active ||
                (
                    entity &&
                    (
                        entity == secondary_render_root_active ||
                        entity->IsDescendantOf(
                            secondary_render_root_active
                        )
                    )
                );
        }

        // the nee pool derives radiance from the flat material color, a color texture or terrain
        // layers would make it disagree with what a ray hit sees, those emitters stay on brdf hits
        bool is_pooled_emitter_material(Material* material)
        {
            return
                material &&
                material->GetProperty(MaterialProperty::EmissiveFromAlbedo) > 0.0f &&
                !material->HasTextureOfType(MaterialTextureType::Color) &&
                material->GetProperty(MaterialProperty::IsTerrain) == 0.0f;
        }

        // Match the baked body. Independently rotating wheels use the existing
        // object-space rain shading instead of sampling the chassis atlas.
        bool is_drops_vehicle(Entity* entity)
        {
            const uint64_t body_id = Renderer::GetSurfaceWater().body_id;
            if (!body_id) return false;
            // Membership only needs ancestor IDs, not a locked world lookup for
            // every draw and LOD of every object in the scene.
            for (Entity* ancestor = entity; ancestor; ancestor = ancestor->GetParent())
                if (ancestor->GetObjectId() == body_id) return true;
            return false;
        }

        bool has_part_dirt(const SurfaceWater& water)
        {
            // Never upload a partial packet: the receiver ranges refer to the same array.
            return !secondary_render_root_active && !water.dirt_receivers.empty() && !water.dirt_entries.empty() &&
                water.dirt_receivers.size() <= SurfaceWater::dirt_receivers_max &&
                water.dirt_entries.size() <= SurfaceWater::dirt_entries_max;
        }

        // a secondary view borrows the frame from the primary camera, the entity history
        // belongs to that other camera so reusing it writes bogus velocity, which shows up
        // as motion blur and taa smear on the preview
        const math::Matrix& matrix_previous_for_velocity(Entity* entity)
        {
            return secondary_render_root_active
                ? entity->GetMatrix()
                : entity->GetMatrixPrevious();
        }

        // the subtree of the last secondary view, its materials stay in the shared layout while its targets live
        uint64_t secondary_root_id = 0;
        uint32_t secondary_idle_frames = 0;
        constexpr uint32_t secondary_release_frames = 120;
        vector<Entity*> secondary_entities;
        vector<Entity*> secondary_render_entities;
        vector<Entity*> secondary_light_entities;

        void collect_secondary_entities()
        {
            secondary_entities.clear();
            secondary_render_entities.clear();
            secondary_light_entities.clear();
            Entity* root = secondary_root_id ? World::GetEntityById(secondary_root_id) : nullptr;
            if (!root)
            {
                return;
            }

            secondary_entities.push_back(root);
            root->GetDescendants(&secondary_entities);
            for (Entity* entity : secondary_entities)
            {
                if (entity->GetComponent<Render>())
                {
                    secondary_render_entities.push_back(entity);
                }
                if (entity->GetComponent<Light>())
                {
                    secondary_light_entities.push_back(entity);
                }
            }
        }

        // preview roots are intentionally outside the world's active render list
        const vector<Entity*>& render_entities()
        {
            return secondary_render_root_active
                ? secondary_render_entities
                : World::GetEntitiesWithRender();
        }

        // scene records are pooled but scattered, scans over every render are bound by these misses
        void prefetch_scene_data(const vector<const RenderSceneData*>& entries, size_t index, size_t end)
        {
            if (index < end)
            {
                const char* data = reinterpret_cast<const char*>(entries[index]);
                _mm_prefetch(data, _MM_HINT_T0);
                _mm_prefetch(data + 64, _MM_HINT_T0);
            }
        }

        const vector<const RenderSceneData*>& render_scene_data(bool filter_secondary = true)
        {
            if (!secondary_render_root_active)
            {
                return World::GetRenderSceneData();
            }

            static vector<const RenderSceneData*> preview;
            preview.clear();
            for (Entity* entity : secondary_render_entities)
            {
                if (!filter_secondary || entity->GetActive())
                {
                    preview.push_back(&entity->GetComponent<Render>()->GetSceneData());
                }
            }
            return preview;
        }

        const vector<Entity*>& light_entities()
        {
            return secondary_render_root_active
                ? secondary_light_entities
                : World::GetEntitiesLights();
        }

        vector<Render*> ray_tracing_renders;
        vector<Render*> ray_tracing_build_work;
        vector<Render*> ray_tracing_instanced_renders;
        vector<Render*> distant_shadow_renders;
        double ray_tracing_prepared_at = -1.0;
        bool ray_tracing_pending_blas = false;
        bool ray_tracing_membership_dirty = false;

        TConsoleVar<float> cvar_rt_resident_scenery("r.rt_resident_scenery", 0.0f,
            "Trace resident terrain and roadside meshes in real time. Path tracing always uses full detail.");

        TConsoleVar<float> cvar_rt_detail_range("r.rt_detail_range", 250.0f,
            "Real time rays use full detail geometry within this many times a mesh's simplification error, up to 150 m. Farther meshes trace the resident surface and hold no second copy in VRAM. 0 keeps full detail everywhere.");
        constexpr uint32_t ray_detail_hold_frames = 240; // keeps a mesh from switching back and forth at the edge of the range

        // Several objects can share a mesh, the nearest one decides.
        void request_ray_detail(const Render* render, const BoundingBox& bounds, const Vector3& camera_position)
        {
            const Mesh* mesh        = render->GetMesh();
            const uint32_t sub_mesh = render->GetSubMeshIndex();
            if (!mesh || sub_mesh >= mesh->GetSubMeshCount()) return;
            const SubMesh& sub = mesh->GetSubMesh(sub_mesh);
            if (!sub.has_refinements) return;
            const float range = clamp(sub.max_refinement_error * cvar_rt_detail_range.GetValue(), 8.0f, 150.0f);
            if (Vector3::DistanceSquared(camera_position, bounds.GetClosestPoint(camera_position)) <= range * range)
                atomic_ref<uint32_t>(sub.ray_detail_frame).store(max(1u, static_cast<uint32_t>(Renderer::GetFrameNumber())), memory_order_relaxed);
        }

        bool wants_ray_detail(const Render* render)
        {
            if (cvar_rt_detail_range.GetValue() <= 0.0f) return true;
            const Mesh* mesh        = render->GetMesh();
            const uint32_t sub_mesh = render->GetSubMeshIndex();
            if (!mesh || sub_mesh >= mesh->GetSubMeshCount()) return true;
            const uint32_t last = atomic_ref<uint32_t>(mesh->GetSubMesh(sub_mesh).ray_detail_frame).load(memory_order_relaxed);
            return last != 0 && static_cast<uint32_t>(Renderer::GetFrameNumber()) - last < ray_detail_hold_frames;
        }

        bool needs_finest_blas(bool reference, const Render* render)
        {
            // A detailed raster receiver inside its coarse ray proxy shadows itself.
            // ReSTIR PT and screen-probe RT GI trace bounces and visibility from the detailed raster G-buffer,
            // so clustered opaque meshes (e.g. concave arches/vaults) need their finest BLAS too.
            if (reference || cvar_restir_pt.GetValueAs<bool>() || render->HasFlag(RenderFlags::ClusteredRayTracing)) return true;
            // Far away the raster draws a coarse level as well, so both agree without full detail.
            if (!wants_ray_detail(render)) return false;
            return (Renderer::WantsSplitRc() || (cvar_ray_traced_gi.GetValue() == 1.0f)) &&
                !(render->HasFlag(RenderFlags::ResidentRayProxy) && cvar_rt_resident_scenery.GetValueAs<bool>());
        }

        void prepare_ray_tracing_renders()
        {
            SP_PROFILE_CPU();
            ray_tracing_prepared_at = Timer::GetTimeMs();
            static vector<Render*> previous_renders;
            previous_renders.swap(ray_tracing_renders);
            ray_tracing_renders.clear();
            ray_tracing_build_work.clear();
            ray_tracing_instanced_renders.clear();
            distant_shadow_renders.clear();
            ray_tracing_pending_blas = false;
            const bool reference = Renderer::IsPathTracingActive();
            const bool full_transport = reference || (cvar_restir_pt.GetValueAs<bool>() && !Renderer::IsStereoView());
            const bool distant_enabled = RHI_Device::Caps().inline_ray_tracing && !full_transport && !Renderer::IsStereoView() && cvar_ray_traced_sun_shadows.GetValueAs<bool>();
            const bool show_text_3d = cvar_text_3d.GetValueAs<bool>();
            const Entity* ocean_entity = Renderer::m_pass_state.ocean ? Renderer::m_pass_state.ocean->GetEntity() : nullptr;
            Camera* camera = Renderer::GetViewCamera();
            const Vector3 camera_position = camera ? camera->GetEntity()->GetPosition() : Vector3::Zero;

            // A single membership change invalidates the incremental TLAS update.
            // Keep the query center stable over short camera movements and expand
            // by the same distance so the original 25 m off-screen margin is covered.
            constexpr float cull_slack = 12.0f;
            static Vector3 cull_center = camera_position;
            if (Vector3::DistanceSquared(camera_position, cull_center) > cull_slack * cull_slack)
                cull_center = camera_position;

            const auto& entries = render_scene_data();
            struct Candidates { vector<Render*> renders, builds, instanced, distant; bool missing = false; };
            static array<Candidates, 32> batches;
            for (auto& batch : batches)
            {
                batch.renders.clear();
                batch.builds.clear();
                batch.instanced.clear();
                batch.distant.clear();
                batch.missing = false;
            }
            const uint32_t jobs = entries.size() >= 256 ? static_cast<uint32_t>(batches.size()) : 1u;
            auto collect = [&](uint32_t first, uint32_t last)
            {
                auto& batch = batches[first];
                const size_t end = entries.size() * last / jobs;
                for (size_t i = entries.size() * first / jobs; i < end; ++i)
                {
                    prefetch_scene_data(entries, i + 8, end);
                    const RenderSceneData& data = *entries[i];
                    const bool active = data.active.load(memory_order_relaxed);
                    // A distant stream is a substitute for the main geometry. Only
                    // the dedicated sun query can see its shadow-casting copy.
                    const bool distant = data.instance_lod_distance < 0.0f;
                    if (distant)
                    {
                        if (!distant_enabled || !(data.flags & RenderFlags::CastsShadows) ||
                            !active || data.instances.empty() || !data.mesh || !data.material) continue;
                    }
                    else if (!full_transport && (data.flags & RenderFlags::ExcludeFromRayTracing)) continue;
                    // Prepare reusable detail BLAS before the first nearby placement.
                    // Empty streams must never add a phantom instance at the origin.
                    if (!active && (!(data.flags & RenderFlags::ClusteredRayTracing) ||
                        !data.render->IsInstanceStream() || !data.mesh || !data.material || !data.entity->GetActive())) continue;
                    if (!show_text_3d && (data.flags & RenderFlags::IsText3D)) continue;
                    // out of range and on its way out of vram, the scene has to be free of it before its memory is
                    if (data.mesh && data.mesh->IsStreamedOut()) continue;
                    Render* render = data.render;
                    // the fft ocean mesh is flat in object space and displaced on the gpu; raster-primary
                    // rt reflections and restir pt expect it absent from the tlas so wave troughs below sea
                    // level do not hit the undisplaced plane
                    if (!reference && ocean_entity && render->GetEntity() == ocean_entity)
                    {
                        continue;
                    }
                    // Empty render components have no BLAS to build and cannot invalidate a static reference.
                    if (reference && (!render->GetMaterial() || render->GetIndexCount() == 0)) continue;
                    // Prepare resident geometry independently of TLAS visibility. Otherwise
                    // travelling across a culling boundary starts another BLAS burst and
                    // temporarily disables ray-traced lighting for the whole frame.
                    if (active && !full_transport) request_ray_detail(render, data.bounding_box, camera_position);
                    const bool finest  = needs_finest_blas(reference, render);
                    const bool missing = !render->HasAccelerationStructure(finest);
                    const bool release = !finest && render->GetMesh() && render->GetMesh()->HasReferenceGeometry(render->GetSubMeshIndex());
                    // a mesh waiting for more detail is still traced with what it has
                    batch.missing |= missing && (reference || !render->HasAccelerationStructure(false));
                    if (missing || release) batch.builds.push_back(render);
                    if (!active) continue;
                    if (distant)
                    {
                        batch.distant.push_back(render);
                        continue;
                    }
                    // Keep the same off-screen shadow/reflection visibility budget.
                    if (camera && data.instances.empty() && !full_transport)
                    {
                        const float distance = max(data.max_distance_render, data.max_distance_shadow);
                        if (distance >= 0.0f && distance < numeric_limits<float>::max() * 0.5f)
                        {
                            const BoundingBox& bounds = data.bounding_box;
                            const float radius = distance + 25.0f + cull_slack;
                            if (Vector3::DistanceSquared(cull_center, bounds.GetClosestPoint(cull_center)) > radius * radius)
                                continue;
                        }
                    }
                    batch.renders.push_back(render);
                    if (!data.instances.empty()) batch.instanced.push_back(render);
                    if (!missing && render->NeedsBlasRefit()) batch.builds.push_back(render);
                }
            };
            SP_PROFILE_CPU_START("rt_collect");
            if (jobs == 1) collect(0, 1);
            else ThreadPool::ParallelLoop(collect, jobs);
            SP_PROFILE_CPU_END();
            // Stable source order preserves the TLAS membership comparison.
            for (const auto& batch : batches)
            {
                ray_tracing_renders.insert(ray_tracing_renders.end(), batch.renders.begin(), batch.renders.end());
                ray_tracing_build_work.insert(ray_tracing_build_work.end(), batch.builds.begin(), batch.builds.end());
                ray_tracing_instanced_renders.insert(ray_tracing_instanced_renders.end(), batch.instanced.begin(), batch.instanced.end());
                distant_shadow_renders.insert(distant_shadow_renders.end(), batch.distant.begin(), batch.distant.end());
                ray_tracing_pending_blas |= batch.missing;
            }
            ray_tracing_membership_dirty |= ray_tracing_renders != previous_renders;
        }

        // the texture the editor samples, it outlives the secondary render targets so a panel never shows a freed image
        bool ensure_secondary_view_output(uint32_t width, uint32_t height)
        {
            RHI_Texture* source = Renderer::GetRenderTarget(Renderer_RenderTarget::frame_output);
            if (!source)
            {
                return false;
            }

            RHI_Texture* output = secondary_view_output.get();
            if (!output || output->GetWidth() != width || output->GetHeight() != height || output->GetFormat() != source->GetFormat())
            {
                const uint32_t flags  = RHI_Texture_Srv | RHI_Texture_Uav | RHI_Texture_Rtv | RHI_Texture_ClearBlit;
                secondary_view_output = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, source->GetFormat(), flags, "secondary_view_output");
                secondary_view_ready  = false;
            }
            return secondary_view_output->GetRhiResource() != nullptr;
        }

        // parks the renderer globals of the active view in its ViewState and loads the other view's, calling it
        // again swaps them back, so the primary's camera history survives every secondary frame untouched
        void swap_view_state(Renderer::ViewState& other)
        {
            using namespace Renderer;
            PassState& pass      = m_pass_state;
            ViewPassHistory& h   = other.history;
            swap(pass.cleared_reflections,     h.cleared_reflections);
            swap(pass.cleared_rt_reflections,  h.cleared_rt_reflections);
            swap(pass.cleared_rt_shadows,      h.cleared_rt_shadows);
            swap(pass.cleared_reactivity,      h.cleared_reactivity);
            swap(pass.depth_history_cleared,   h.depth_history_cleared);
            swap(pass.hiz_history_valid,       h.hiz_history_valid);
            swap(pass.restir,                  h.restir);
            swap(pass.cloud_history,           h.cloud_history);
            swap(pass.ssao_history,            h.ssao_history);
            swap(pass.reactivity_history,      h.reactivity_history);
            swap(pass.rt_gi_history,           h.rt_gi_history);
            swap(pass.fog_history,             h.fog_history);
            swap(pass.fog_source,              h.fog_source);
            swap(pass.fog_water_source,        h.fog_water_source);
            swap(pass.particle_volume_history, h.particle_volume_history);
            swap(pass.vrs_last_cleared_texture, h.vrs_last_cleared_texture);
            swap(m_resolution_render,      other.resolution_render);
            swap(m_resolution_output,      other.resolution_output);
            swap(m_taau_reset_history,     other.taau_reset_history);
            swap(m_is_hiz_suppressed,      other.hiz_suppressed);
            swap(m_shadow_slices,          other.shadow_slices);
            swap(m_count_active_lights,    other.light_count);
            swap(m_volumetric_light_count, other.volumetric_light_count);
        }

        void reset_view_history(Renderer::ViewState& state)
        {
            state.history       = {};
            state.exposure      = {};
            state.temporal_frame = 0;
            state.taau_reset_history = true;
            state.dirty_orthographic_projection = true;
        }

        float sanitize_resolution_scale(float scale)
        {
            return clamp(scale, 0.25f, 1.0f);
        }

        shared_ptr<RHI_Buffer> copy_texture_to_staging(RHI_Texture* texture)
        {
            if (!texture)
            {
                return nullptr;
            }

            auto staging = make_shared<RHI_Buffer>(RHI_Buffer_Type::Readback, texture->GetObjectSize(), 1, nullptr, true, "screenshot_staging");
            if (RHI_CommandList* cmd_list = RHI_CommandList::ImmediateExecutionBegin(RHI_Queue_Type::Graphics))
            {
                RHI_CommandList::CopyTextureToBuffer(texture, staging.get());
                RHI_CommandList::ImmediateExecutionEnd(cmd_list);
            }

            return staging;
        }

        void ensure_screenshot_directory_exists(const string& file_path)
        {
            string directory = FileSystem::GetDirectoryFromFilePath(file_path);
            if (!directory.empty() && !FileSystem::Exists(directory))
            {
                FileSystem::CreateDirectory_(directory);
            }
        }

        // pack the viewport in place, each destination row sits at or before its source
        void crop_screenshot(const screenshot_request& request, void* data, uint32_t width, size_t pixel_size)
        {
            if (request.crop_width == width && request.crop_y == 0)
                return;

            uint8_t* pixels = static_cast<uint8_t*>(data);
            for (uint32_t y = 0; y < request.crop_height; y++)
            {
                const size_t src = (static_cast<size_t>(request.crop_y + y) * width + request.crop_x) * pixel_size;
                const size_t dst = static_cast<size_t>(y) * request.crop_width * pixel_size;
                memmove(pixels + dst, pixels + src, request.crop_width * pixel_size);
            }
        }

        void save_sdr_screenshot_async(
            const screenshot_request& request,
            shared_ptr<RHI_Buffer> sdr_staging,
            uint32_t width,
            uint32_t height,
            uint32_t channel_count,
            uint32_t bits_per_channel
        )
        {
            SP_ASSERT_MSG(sdr_staging && sdr_staging->GetMappedData(), "Staging buffer not mappable");

            screenshot_saves_in_flight++;
            ThreadPool::AddTask([request, sdr_staging, width, height, channel_count, bits_per_channel]() mutable
            {
                struct in_flight_guard
                {
                    ~in_flight_guard() { screenshot_saves_in_flight--; }
                } guard;

                void* sdr_data = sdr_staging->GetMappedData();

                // imgui blending leaves destination alpha at zero under chrome, a window capture is always opaque
                if ((request.ui || request.viewport_ui) && channel_count == 4 && bits_per_channel == 8)
                {
                    uint8_t* pixels = static_cast<uint8_t*>(sdr_data);
                    const size_t count = static_cast<size_t>(width) * height;
                    for (size_t i = 0; i < count; i++)
                    {
                        pixels[i * 4 + 3] = 255;
                    }
                }

                if (request.viewport_ui)
                {
                    crop_screenshot(request, sdr_data, width, channel_count * (bits_per_channel / 8));
                    width  = request.crop_width;
                    height = request.crop_height;
                }

                if (!request.file_path.empty())
                {
                    ensure_screenshot_directory_exists(request.png_path);

                    string temp_file_path = request.png_path + ".tmp";
                    if (FileSystem::Exists(temp_file_path))
                    {
                        FileSystem::Delete(temp_file_path);
                    }

                    SP_LOG_INFO("Saving screenshot to '%s'...", request.png_path.c_str());
                    ImageImporter::SaveSdr(temp_file_path, width, height, channel_count, bits_per_channel, sdr_data);
                    if (FileSystem::Exists(request.png_path))
                    {
                        FileSystem::Delete(request.png_path);
                    }
                    FileSystem::Rename(temp_file_path, request.png_path);
                    if (!FileSystem::Exists(request.png_path))
                    {
                        screenshot_save_failures++;
                        SP_LOG_ERROR("Screenshot '%s' was not written, is the disk full?", request.png_path.c_str());
                        return;
                    }
                    SP_LOG_INFO("Screenshot saved as '%s'", request.png_path.c_str());
                    return;
                }

                SP_LOG_INFO("Saving SDR screenshot to '%s'...", request.png_path.c_str());
                ImageImporter::SaveSdr(request.png_path, width, height, channel_count, bits_per_channel, sdr_data);
                SP_LOG_INFO("SDR screenshot saved as '%s'", request.png_path.c_str());
            });
        }

        bool wants_hdr_pair(const screenshot_request& request)
        {
            return request.save_hdr && request.hdr_white_nits > 0.0f && request.sdr_frame_rendered && !request.ui && !request.secondary_view && !request.restir_radiance && !Xr::IsSessionRunning();
        }

        screenshot_hdr_pair stage_hdr_pair(const screenshot_request& request)
        {
            screenshot_hdr_pair pair;

            // the jpeg lays one over the other pixel for pixel
            RHI_Texture* tex_frame = request.viewport_ui ? screenshot_ui_hdr_target.get() : Renderer::GetRenderTarget(Renderer_RenderTarget::frame_output);
            RHI_Texture* tex_sdr   = request.viewport_ui ? screenshot_ui_target.get() : Renderer::GetRenderTarget(Renderer_RenderTarget::screenshot_sdr);
            if (!tex_frame || !tex_sdr || tex_frame->GetWidth() != tex_sdr->GetWidth() || tex_frame->GetHeight() != tex_sdr->GetHeight())
            {
                return pair;
            }

            if (tex_frame->GetChannelCount() != 4 || tex_sdr->GetChannelCount() != 4 || tex_sdr->GetBitsPerChannel() != 16)
            {
                return pair;
            }

            pair.frame            = copy_texture_to_staging(tex_frame);
            pair.sdr              = copy_texture_to_staging(tex_sdr);
            pair.width            = tex_frame->GetWidth();
            pair.height           = tex_frame->GetHeight();
            pair.bits_per_channel = tex_frame->GetBitsPerChannel();

            // the ui replay already drew the frame at the viewport's aspect ratio
            if (request.viewport_ui)
            {
                pair.save_width  = request.crop_width;
                pair.save_height = request.crop_height;
                return pair;
            }

            // the camera projects for the viewport's shape and the frame fills the output resolution whatever that shape is,
            // one axis keeps its pixels and the other shrinks until the shape is that of the viewport
            const RHI_Viewport& viewport = Renderer::GetViewport();
            const float aspect           = viewport.width > 0.0f && viewport.height > 0.0f ? viewport.width / viewport.height : static_cast<float>(pair.width) / static_cast<float>(pair.height);
            pair.save_width              = pair.width;
            pair.save_height             = static_cast<uint32_t>(round(static_cast<float>(pair.width) / aspect));
            if (pair.save_height > pair.height)
            {
                pair.save_width  = static_cast<uint32_t>(round(static_cast<float>(pair.height) * aspect));
                pair.save_height = pair.height;
            }
            pair.save_width  = clamp(pair.save_width, 1u, pair.width);
            pair.save_height = clamp(pair.save_height, 1u, pair.height);
            return pair;
        }

        void save_hdr_screenshot_async(const screenshot_request& request, const screenshot_hdr_pair& pair)
        {
            if (!pair.frame || !pair.sdr || !pair.frame->GetMappedData() || !pair.sdr->GetMappedData())
            {
                screenshot_save_failures++;
                SP_LOG_ERROR("Could not read back HDR screenshot for %s", request.hdr_path.c_str());
                return;
            }

            screenshot_saves_in_flight++;
            ThreadPool::AddTask([request, pair]()
            {
                struct in_flight_guard
                {
                    ~in_flight_guard() { screenshot_saves_in_flight--; }
                } guard;

                uint32_t width = pair.width, height = pair.height;
                if (request.viewport_ui)
                {
                    crop_screenshot(request, pair.sdr->GetMappedData(), width, 4 * sizeof(uint16_t));
                    crop_screenshot(request, pair.frame->GetMappedData(), width, 4 * (pair.bits_per_channel / 8));
                    width  = request.crop_width;
                    height = request.crop_height;
                }

                const string& path = request.hdr_path;
                SP_LOG_INFO("Saving HDR screenshot to '%s'...", path.c_str());
                if (!ImageImporter::SaveHdrJpeg(path, width, height, pair.save_width, pair.save_height, pair.sdr->GetMappedData(), pair.frame->GetMappedData(), pair.bits_per_channel, request.frame_color_space, request.hdr_white_nits))
                {
                    screenshot_save_failures++;
                    return;
                }
                SP_LOG_INFO("HDR screenshot saved as '%s'", path.c_str());
            });
        }

        screenshot_request make_screenshot_request(
            const string& file_path,
            const bool secondary_view = false
        )
        {
            screenshot_request request;
            request.file_path = file_path;
            request.pending   = true;
            request.secondary_view = secondary_view;
            request.ui             = !secondary_view && cvar_screenshot_ui.GetValueAs<bool>();
            request.secondary_generation =
                secondary_view
                    ? secondary_view_request_generation
                    : 0;

            if (!file_path.empty())
            {
                request.png_path = file_path;
                return request;
            }

            // the numbering restarts with every session, numbers an earlier one used are skipped rather than overwritten
            do
            {
                const string stem = "screenshot_" + to_string(screenshot_index++);
                request.png_path = stem + ".png";
                request.hdr_path = stem + "_hdr.jpg";
                request.exr_path = stem + ".exr";
            }
            while (FileSystem::Exists(request.png_path) || FileSystem::Exists(request.hdr_path) || FileSystem::Exists(request.exr_path));
            request.save_exr = !request.ui && cvar_screenshot_exr.GetValueAs<bool>();
            request.save_hdr = !request.ui;
            return request;
        }

        // pack the render's resolved uv state into any struct that exposes the standard uv fields
        // raster and ray tracing both call this so they always agree on per-render uv overrides
        template<typename T>
        void fill_uv_draw_fields_from_render(T& out, const Render* render)
        {
            if (render)
            {
                out.uv_tiling      = math::Vector2(render->ResolveUvTilingX(), render->ResolveUvTilingY());
                out.uv_offset      = math::Vector2(render->ResolveUvOffsetX(), render->ResolveUvOffsetY());
                out.uv_invert      = math::Vector2(render->ResolveUvInvertX(), render->ResolveUvInvertY());
                out.uv_rotation    = render->ResolveUvRotation();
                out.uv_world_space = render->ResolveUvWorldSpace();
            }
            else
            {
                out.uv_tiling      = math::Vector2(1.0f, 1.0f);
                out.uv_offset      = math::Vector2::Zero;
                out.uv_invert      = math::Vector2::Zero;
                out.uv_rotation    = 0.0f;
                out.uv_world_space = 0.0f;
            }
        }

        void fill_decal_draw_fields(Sb_DrawData& out, const Render* render)
        {
            using namespace Renderer;
            out.decal_offset = out.decal_count = 0;
            if (!render || render->HasInstancing() || render->GetDecals().empty()) return;
            auto cached = m_decal_ranges.find(render);
            if (cached == m_decal_ranges.end())
            {
                const uint32_t first = static_cast<uint32_t>(m_decal_data.size());
                const auto inverse = render->GetEntity()->GetMatrix().Inverted();
                for (const auto& local : render->GetDecals())
                {
                    if (m_decal_data.size() == renderer_max_decals) break;
                    auto decal = local.parameters;
                    decal.world_to_decal    = inverse * local.parameters.world_to_decal;
                    decal.source_material   = local.source_material ? local.source_material->GetIndex() : 0xffffffffu;
                    decal.use_texture_alpha = local.source_material && local.source_material->UsesAlphaMask() ? 1u : 0u;
                    m_decal_data.push_back(decal);
                }
                cached = m_decal_ranges.emplace(render, std::make_pair(
                    m_frame_resource_index * renderer_max_decals + first, static_cast<uint32_t>(m_decal_data.size()) - first)).first;
            }
            out.decal_offset = cached->second.first;
            out.decal_count = cached->second.second;
        }

        TConsoleVar<float> cvar_grass_dryness("r.grass_dryness", 0.0f,
            "Seasonal drying of grass blades and distant meadows, 0 keeps the green palette and 1 turns most patches to straw.");
        TConsoleVar<float> cvar_upscaler_max_input_height("r.upscaler_max_input_height", 0.0f,
            "Target input height for desktop upscaling, rounded up for alignment and at least half output. 0 keeps the selected resolution.");
        optional<Vector2> uncapped_render_resolution;

        void sanitize_vendor_upscaler_resolution()
        {
            // Stereo falls back to TAAU, and XR owns the eye resolution.
            if (Renderer::IsStereoView())
                return;

            const Renderer_AntiAliasing_Upsampling mode =
                cvar_antialiasing_upsampling.GetValueAs<Renderer_AntiAliasing_Upsampling>();
            if (mode != Renderer_AntiAliasing_Upsampling::AA_Dlss_Upscale_Dlss &&
                mode != Renderer_AntiAliasing_Upsampling::AA_Xess_Upscale_Xess &&
                mode != Renderer_AntiAliasing_Upsampling::AA_Fsr_Upscale_Fsr)
            {
                if (uncapped_render_resolution)
                    Renderer::SetResolutionRender(static_cast<uint32_t>(uncapped_render_resolution->x), static_cast<uint32_t>(uncapped_render_resolution->y));
                return;
            }

            const uint32_t out_w = static_cast<uint32_t>(Renderer::GetResolutionOutput().x);
            const uint32_t out_h = static_cast<uint32_t>(Renderer::GetResolutionOutput().y);
            const uint32_t in_w  = static_cast<uint32_t>(Renderer::GetResolutionRenderRequested().x);
            const uint32_t in_h  = static_cast<uint32_t>(Renderer::GetResolutionRenderRequested().y);
            if (out_w < 8 || out_h < 8 || in_w < 8 || in_h < 8)
            {
                return;
            }

            const float out_aspect = static_cast<float>(out_w) / static_cast<float>(out_h);
            const float in_aspect  = static_cast<float>(in_w) / static_cast<float>(in_h);
            const float scale      = static_cast<float>(in_w) / static_cast<float>(out_w);
            // dlss ultra performance minimum is exact 1/3 (ceil), ngx rejects lower sizes and mismatched aspects
            const float min_scale      = 1.0f / 3.0f;
            const float max_scale      = 1.0f;
            const uint32_t min_w       = max((out_w + 2u) / 3u, 64u);
            const uint32_t min_h       = max((out_h + 2u) / 3u, 64u);
            const float aspect_epsilon = 0.01f;
            const bool aspect_bad      = abs(in_aspect / out_aspect - 1.0f) > aspect_epsilon;
            const bool scale_bad       = in_w < min_w || in_h < min_h || in_w > out_w || in_h > out_h;

            uint32_t new_w = in_w;
            uint32_t new_h = in_h;
            if (aspect_bad || scale_bad)
            {
                const float fitted_scale = clamp(scale, min_scale, max_scale);
                new_w = static_cast<uint32_t>(static_cast<float>(out_w) * fitted_scale + 0.5f);
                new_h = static_cast<uint32_t>(static_cast<float>(out_h) * fitted_scale + 0.5f);
                new_w = clamp(new_w, min_w, out_w);
                new_h = clamp(new_h, min_h, out_h);
                // keep even alignment without dropping below min_w/min_h or exceeding output
                if ((new_w & 1u) != 0u)
                {
                    new_w = (new_w + 1u <= out_w) ? (new_w + 1u) : (new_w > min_w ? new_w - 1u : new_w);
                }
                if ((new_h & 1u) != 0u)
                {
                    new_h = (new_h + 1u <= out_h) ? (new_h + 1u) : (new_h > min_h ? new_h - 1u : new_h);
                }
            }

            if (mode == Renderer_AntiAliasing_Upsampling::AA_Dlss_Upscale_Dlss)
            {
                RHI_VendorTechnology::DLSS_SanitizeRenderResolution(new_w, new_h, out_w, out_h);
            }

            // A world may lower the input workload without overwriting the user's
            // selected size. Re-evaluate from that size on resize or world change.
            const Vector2 selected(static_cast<float>(new_w), static_cast<float>(new_h));
            const float limit = cvar_upscaler_max_input_height.GetValue();
            if (limit > 0.0f && limit < new_h)
            {
                const auto align_up = [](float pixels, uint32_t alignment) { return (static_cast<uint32_t>(ceilf(pixels)) + alignment - 1) & ~(alignment - 1); };
                const float target = max(limit, out_h * 0.5f);
                // Keep full eight-pixel rows in half-width ray traced passes too. Rounding
                // up preserves the input detail and avoids a partial group at 1080p.
                const bool half_rt = RHI_Device::Caps().ray_tracing && cvar_rt_half_res.GetValue() > 0.5f;
                const uint32_t w = align_up(target * out_aspect, half_rt ? 16u : 8u);
                const uint32_t h = align_up(half_rt ? max(target, w / out_aspect) : target, 8u);
                if (w < new_w && h < new_h && abs(static_cast<float>(w) / h / out_aspect - 1.0f) <= aspect_epsilon)
                {
                    new_w = w;
                    new_h = h;
                    if (mode == Renderer_AntiAliasing_Upsampling::AA_Dlss_Upscale_Dlss)
                        RHI_VendorTechnology::DLSS_SanitizeRenderResolution(new_w, new_h, out_w, out_h);
                }
            }

            const Vector2& active = Renderer::GetResolutionRender();
            if (active.x != new_w || active.y != new_h)
                Renderer::SetResolutionRender(new_w, new_h);
            if (new_h < selected.y)
                uncapped_render_resolution = selected;
            else
                uncapped_render_resolution.reset();
        }

        void tick_dynamic_resolution_scale()
        {
            // in stereo every scale change rebuilds the eye targets
            if (cvar_dynamic_resolution.GetValue() == 0.0f || Renderer::IsStereoView())
            {
                return;
            }

            const float gpu_time_target   = 16.67f;
            const float adjustment_factor = static_cast<float>(0.05f * Timer::GetDeltaTimeRealSec());
            float       screen_percentage = Renderer::GetResolutionScale();
            const float gpu_time          = Profiler::GetTimeGpuLast();

            if (gpu_time < gpu_time_target)
            {
                screen_percentage += adjustment_factor * (gpu_time_target - gpu_time);
            }
            else
            {
                screen_percentage -= adjustment_factor * (gpu_time - gpu_time_target);
            }

            screen_percentage = sanitize_resolution_scale(screen_percentage);
            ConsoleRegistry::Get().SetValueFromString("r.resolution_scale", to_string(screen_percentage));
        }
    }

    void Renderer::Initialize()
    {
        if (cvar_debug_renderdoc.GetValue())
        {
            RenderDoc::OnPreDeviceCreation();
        }
        RHI_Device::Initialize();
        Engine::LogStartupStep("renderer: device");
        RHI_Device::SetPipelineBoundCallback([](RHI_CommandList* cmd_list)
        {
            RHI_Device::Bind(cmd_list);
            SetStandardResources(cmd_list);
        });
        RHI_Device::SetDefaultPushConstants(&m_pcb_pass_cpu, sizeof(m_pcb_pass_cpu));
        RHI_Device::SetScaleDimensionCallback([](uint32_t dimension, float scale)
        {
            return GetScaledDimension(dimension, scale);
        });

        if (cvar_debug_breadcrumbs.GetValue())
        {
            Breadcrumbs::Initialize();
        }

        ConsoleRegistry::Get().SetValueFromString("r.gamma",       to_string(Display::GetGamma()));
        ConsoleRegistry::Get().SetValueFromString("r.tonemapping", to_string(static_cast<float>(Renderer_Tonemapping::GranTurismo7)));

        {
            uint32_t width  = Window::GetWidthInPixels();
            uint32_t height = Window::GetHeightInPixels();
            SetResolutionOutput(width, height, false);
            uint32_t render_width  = 0;
            uint32_t render_height = 0;
            Window::GetDefaultRenderSize(render_width, render_height);
            SetResolutionRender(render_width, render_height, false);
            SetViewport(static_cast<float>(width), static_cast<float>(height));
        }

        // must init before swapchain so breadcrumbs are available for the swapchain command lists
        RHI_VendorTechnology::Initialize();
        Engine::LogStartupStep("renderer: vendor sdks");

        // start shader compilation first so dirty shaders compile in parallel with swapchain and standard assets
        pso_prewarm::initialize();
        auto shaders_future = make_shared<future<void>>(ThreadPool::AddTask([]()
        {
            CreateShaders();
            Engine::LogStartupStep("renderer: shaders queued");
        }));

        const RHI_Present_Mode present = cvar_vsync.GetValueAs<bool>() ? RHI_Present_Mode::Fifo : RHI_Present_Mode::Immediate;
        auto swapchain_future = RHI_VendorTechnology::BeginSwapChainCreation(present, swap_chain_buffer_count);

        ThreadPool::AddTask([shaders_future]()
        {
            m_initialized_resources = false;

            // meshes and textures are independent, overlap them
            future<void> meshes_future = ThreadPool::AddTask([]()
            {
                CreateStandardMeshes();
            });
            CreateStandardTextures();
            meshes_future.get();

            CreateStandardMaterials();
            CreateFonts();
            shaders_future->get();
            m_initialized_resources = true;
            Engine::LogStartupStep("renderer: resources (async)");
        });

        CreateBuffers();
        RHI_Device::SetDummyVertexBuffer(GetBuffer(Renderer_Buffer::DummyInstance));
        CreateRenderTargets(true, true, true);
        CreateSamplers();
        Engine::LogStartupStep("renderer: targets and states");

        // the driver may send messages to the window, which only get handled while this thread pumps them
        while (swapchain_future.wait_for(chrono::milliseconds(1)) != future_status::ready)
        {
            Window::PumpEvents();
        }
        swapchain_future.get();
        ConsoleRegistry::Get().SetValueFromString("r.hdr", RHI_Device::GetSwapChain()->IsHdr() ? "1" : "0");
        if (cvar_frame_generation.GetValueAs<bool>())
        {
            RHI_Device::GetSwapChain()->SetFrameGeneration(true);
        }
        Engine::LogStartupStep("renderer: swapchain");

        // pre-size to fit typical large worlds without a mid-load rebuild
        GeometryBuffer::Reserve(
            4u  * 1024u * 1024u, // vertices, ~128mb at 32b each
            12u * 1024u * 1024u, // indices,  ~48mb
            64u * 1024u,         // meshlet bounds
            4u  * 1024u * 1024u, // meshlet unique verts (~index/3)
            12u * 1024u * 1024u, // meshlet micro indices (~index count)
            512u * 1024u         // instances, lush biome props exceed the old 16k floor
        );

        // a headless run has nobody to dismiss a message box, ci on warp would wait on it forever
        if (RHI_Device::GetPrimaryPhysicalDevice()->IsBelowMinimumRequirements() && Engine::IsHeadless())
        {
            SP_LOG_WARNING("The GPU does not meet the minimum requirements for running the engine");
        }
        else if (RHI_Device::GetPrimaryPhysicalDevice()->IsBelowMinimumRequirements())
        {
            Window::SetSplashScreenVisible(false);
            SP_WARNING_WINDOW("The GPU does not meet the minimum requirements for running the engine. The engine might be missing features and it won't perform as expected.");
            Window::SetSplashScreenVisible(true);
        }

        SP_SUBSCRIBE_TO_EVENT(EventType::WindowFullScreenToggled, SP_EVENT_HANDLER_STATIC(OnFullScreenToggled));
        SP_SUBSCRIBE_TO_EVENT(EventType::WorldUnloading, [](const sp_variant&) {
            ReleaseSplitRc();
            ReleaseRestirCpuResources();
            m_pass_state.ResetWorld();
            primary_view.exposure.Reset();
            reset_view_history(preview_view);
            secondary_root_id = 0;
            secondary_entities.clear();
            secondary_render_entities.clear();
            secondary_light_entities.clear();
            SetSurfaceInteraction({});
            SetSurfaceWater({});
            camera_cut_pending = true;
            m_taau_reset_history = true;
        });

        RenderThread::Initialize();
    }

    void Renderer::Shutdown()
    {
        RenderThread::Shutdown();
        SP_FIRE_EVENT(EventType::RendererOnShutdown);

        pso_prewarm::shutdown();
        RHI_TextureStreaming::Shutdown();
        RHI_Device::QueueWaitAll();

        RHI_CommandList::ImmediateExecutionShutdown();

        {
            m_bindless_textures.fill(nullptr);
            state().bindless_texture_owners.clear();
            ReleaseSplitRc();
            ReleaseRestirCpuResources();
            DestroyResources();
            GeometryBuffer::Shutdown();
            ies::shutdown();
            ocean_shore::shutdown();
            RHI_Device::DestroySwapChain();
            m_tlas                = nullptr;
            state().distant_shadows = {};
            frame_reference.reset();
            secondary_view_output.reset();
            ReleaseSecondaryRenderTargets();
            preview_view = {};
            primary_view = {};
            active_view = &primary_view;
            secondary_root_id = 0;
            screenshot_ui_target.reset();
            screenshot_ui_hdr_target.reset();
            video = {};
            video_ready = false;
            secondary_camera_request = nullptr;
            secondary_render_root_request = nullptr;
            secondary_render_root_active = nullptr;
            secondary_view_ready = false;
            secondary_view_request_generation = 0;
            secondary_view_active_generation = 0;
            secondary_view_ready_generation = 0;
        }

        RHI_VendorTechnology::Shutdown();
        RHI_FrameGeneration::Shutdown();
        RenderDoc::Shutdown();

        // breadcrumbs
        if (cvar_debug_breadcrumbs.GetValue())
        {
            Breadcrumbs::Shutdown();
        }

        // release the gpu compression pool buffers before the device goes away
        RHI_Texture::ShutdownCompressionPool();

        RHI_Device::Destroy();
        m_first_frame_completed = false;
    }

    void Renderer::FlushRenderThread()
    {
        RenderThread::WaitForIdle();
    }

    void Renderer::PrepareFramePacket(const bool can_render, const bool render_world, const bool xr_should_render)
    {
        m_frame_packet = FramePacket{};
        m_frame_packet.valid            = true;
        m_frame_packet.can_render       = can_render;
        m_frame_packet.render_world     = render_world;
        m_frame_packet.xr_should_render = xr_should_render;

        if (!render_world)
        {
            return;
        }

        UpdatePhotoMotion();

        if (Camera* camera = GetViewCamera())
        {
            m_frame_packet.has_camera                        = true;
            m_frame_packet.camera_identity                   = camera;
            m_frame_packet.camera_is_perspective             = camera->GetProjectionType() == Projection_Perspective;
            m_frame_packet.camera_position                   = camera->GetEntity() ? camera->GetEntity()->GetPosition() : Vector3::Zero;
            m_frame_packet.camera_forward                    = camera->GetEntity() ? camera->GetEntity()->GetForward() : Vector3::Forward;
            m_frame_packet.camera_right                      = camera->GetEntity() ? camera->GetEntity()->GetRight() : Vector3::Right;
            m_frame_packet.camera_up                         = camera->GetEntity() ? camera->GetEntity()->GetUp() : Vector3::Up;
            m_frame_packet.camera_aperture                   = camera->GetAperture();
            const bool shot_camera                          = camera->GetEntity() == World::GetActiveCameraOverride();
            m_frame_packet.camera_focus_distance             = shot_camera ? World::GetCameraFocusDistance() : 0.0f;
            m_frame_packet.camera_shutter_speed              = camera->GetShutterSpeed();
            m_frame_packet.camera_iso                        = camera->GetIso();
            m_frame_packet.camera_auto_exposure_enabled      = camera->GetExposureMode() == CameraExposureMode::automatic;
            m_frame_packet.camera_auto_exposure_adaptation   = camera->GetAutoExposureAdaptationSpeed();
            m_frame_packet.camera_auto_exposure_compensation = camera->GetAutoExposureCompensation() + (shot_camera ? World::GetCameraExposureBias() : 0.f);
            m_frame_packet.camera_near                       = camera->GetNearPlane();
            m_frame_packet.camera_far                        = camera->GetFarPlane();
            m_frame_packet.camera_fov_horizontal             = camera->GetFovHorizontalRad();
            m_frame_packet.camera_fov_vertical               = camera->GetFovVerticalRad();
            m_frame_packet.camera_view                       = camera->GetViewMatrix();
            m_frame_packet.camera_projection                 = camera->GetProjectionMatrix();
            m_frame_packet.camera_view_projection            = camera->GetViewProjectionMatrix();
            m_frame_packet.camera_frustum                    = camera->GetFrustum();
        }

        if (Light* sun = World::GetDirectionalLight())
        {
            m_frame_packet.has_directional_light     = true;
            m_frame_packet.sun_direction             = sun->GetEntity() ? sun->GetEntity()->GetForward() : Vector3::Down;
            m_frame_packet.sun_color                 = sun->GetColor();
            m_frame_packet.sun_intensity             = sun->GetIntensityPhotometric(); // lux
            m_frame_packet.sun_intensity_radiometric = sun->GetIntensityRadiometric();
            m_frame_packet.sun_casts_shadows         = sun->GetFlag(LightFlags::Shadows);
        }

        m_frame_packet.wind              = World::GetWind();
        m_frame_packet.cloud_seed_offset = World::GetCloudSeedOffset();

        const auto& lights        = GetViewLightEntities();
        m_frame_packet.has_lights = !lights.empty();
        m_frame_packet.sss_directional_forwards.clear();
        uint32_t sss_slice = 0;
        for (Entity* entity : lights)
        {
            if (Light* light = entity ? entity->GetComponent<Light>() : nullptr)
            {
                if (entity->GetActive() &&
                    light->GetLightType() == LightType::Directional &&
                    light->GetFlag(LightFlags::Shadows) &&
                    light->GetFlag(LightFlags::ShadowsScreenSpace) &&
                    light->GetIntensityRadiometric() != 0.0f)
                {
                    light->SetScreenSpaceShadowsSliceIndex(sss_slice++);
                    m_frame_packet.sss_directional_forwards.push_back(entity->GetForward());
                }
            }
        }
    }

    static void update_display_constants(Cb_Frame& frame)
    {
        // 0 = sdr, 1 = hdr10 pq, 2 = hdr scrgb (fp16 swapchain)
        RHI_SwapChain* swapchain = RHI_Device::GetSwapChain();
        frame.hdr_enabled = 0.0f;
        if (swapchain && swapchain->IsHdr())
            frame.hdr_enabled = swapchain->GetFormat() == RHI_Format::R16G16B16A16_Float ? 2.0f : 1.0f;
        frame.hdr_max_nits       = Display::GetLuminanceMax();
        frame.hdr_sdr_white_nits = Display::GetSdrWhiteNits();
    }

    void Renderer::PrepareFrame(bool& out_can_run_async)
    {
        out_can_run_async = false;

        // process deferred fullscreen toggle at a safe point with no command lists in flight
        if (Window::IsFullScreenTogglePending())
        {
            RHI_Device::QueueWaitAll();
            Window::ProcessFullScreenToggle();
        }

        TickShaderGroups();
        sanitize_vendor_upscaler_resolution();
        tick_dynamic_resolution_scale();
        // Jitter generation and vendor dispatch must use this frame's active render size.
        RHI_VendorTechnology::Tick(&Renderer::view().frame, GetResolutionRender(), GetResolutionOutput(), GetResolutionScale());
        if (cvar_debug_breadcrumbs.GetValue())
        {
            Breadcrumbs::StartFrame();
        }

        TickRecreateOptionalRenderTargetsIfNeeded();

        const uint32_t min_render_dimension = 64;
        const bool resolution_valid         = m_resolution_render.x >= min_render_dimension && m_resolution_render.y >= min_render_dimension;
        const bool can_render               = !Window::IsMinimized() && m_initialized_resources && resolution_valid;
        // Keep presenting the last viewport image and the loading UI, but don't
        // rebuild/draw a half-published world or compete with its bulk uploads.
        const bool render_world             = can_render && (!World::IsLoadingFromFile() || World::IsWarmingUp());

        // the swapchain image is acquired late, right before the back buffer blit, so the cpu doesn't
        // block on scanout before it has even recorded the frame
        if (can_render)
        {
            RotateFrameBuffers();
            prepare_video_frame(m_frame_resource_index, render_world);
        }
        else if (m_frame_num > 0)
        {
            RHI_Device::GetQueue(RHI_Queue_Type::Graphics)->Wait();
        }
        RHI_Device::Tick(m_frame_num);
        SP_PROFILE_CPU_START("texture_streaming");
        if (RHI_TextureStreaming::Tick(m_frame_num, render_world && Engine::IsPlayingUnpaused()))
        {
            bindless_textures_dirty = true;
        }
        SP_PROFILE_CPU_END();
        // Drain preparation batches before opening the frame list. The RHI can
        // then recycle its staging buffers while the next roads and props
        // are generated, instead of retaining the whole island's CPU tail.
        if (World::IsPreparing() && GeometryBuffer::GetPendingUploadBytes() >= 128ull * 1024 * 1024)
            GeometryBuffer::BuildIfDirty();

        RHI_Device::BeginFrame(can_render);
        RHI_Device::Bind(RHI_Frame_List::Graphics);

        // Stream file data as it arrives. World preparation submits vegetation
        // separately in chunks that can reuse the immediate upload pool.
        if (!render_world && World::IsLoadingFromFile() && !World::IsPreparing() && GeometryBuffer::GetPendingUploadBytes() >= 256ull * 1024 * 1024)
        {
            GeometryBuffer::BuildIfDirty();
        }

        m_draw_data_count      = 0;
        // Only scene rendering has a bulk upload later in this frame. During
        // loading, ImGui must upload its projection immediately; otherwise it
        // reads stale transforms from the rotating frame slots and draws can
        // disappear, exposing old swapchain contents.
        m_draw_data_gpu_synced = !render_world;
        if (can_render)
        {
            TickAdvanceFrameConstantBufferRing();
            if (m_bindless_samplers_dirty)
            {
                RHI_Device::UpdateBindlessSamplers(GetSamplers().data(), static_cast<uint32_t>(GetSamplers().size()));
                m_bindless_samplers_dirty = false;
            }
        }

        Entity* secondary_camera_entity = nullptr;
        Entity* secondary_render_root_entity = nullptr;
        bool render_secondary_view = false;
        future<void> indirect_upload;
        future<void> draw_upload;

        if (render_world)
        {
            TickUpdateHiZSuppressionState();

            SP_PROFILE_CPU_START("geometry_stream_upload");
            {
                // An inspected object can be far from the player, its camera counts as a viewer while the panel is open.
                static Vector3 secondary_position;
                static uint32_t secondary_frames = 0;
                if (secondary_camera_request)
                {
                    secondary_position = secondary_camera_request->GetPosition();
                    secondary_frames   = 240;
                }
                Camera* camera = World::GetCamera();
                const array<Vector3, 2> viewers = { camera ? camera->GetEntity()->GetPosition() : secondary_position, secondary_position };
                const size_t viewer_count = secondary_frames ? 2u : camera ? 1u : 0u;
                if (secondary_frames) secondary_frames--;
                Mesh::TickStreaming(span(viewers.data(), viewer_count), IsPathTracingActive() || cvar_restir_pt.GetValueAs<bool>());
            }
            GeometryBuffer::UploadReadyPages();
            GeometryBuffer::BuildIfDirty();
            SP_PROFILE_CPU_END();

            const bool secondary_request_pending =
                secondary_camera_request ||
                secondary_render_root_request;
            const bool secondary_request_consumed =
                secondary_request_pending;
            if (secondary_request_consumed)
            {
                secondary_camera_entity       = secondary_camera_request;
                secondary_camera_request      = nullptr;
                secondary_render_root_entity  = secondary_render_root_request;
                secondary_render_root_request = nullptr;
            }
            const uint32_t secondary_width  = secondary_view_width_request;
            const uint32_t secondary_height = secondary_view_height_request;
            secondary_view_mode_active      = secondary_view_mode_request;
            secondary_view_backdrop_active  = secondary_view_backdrop_request;
            secondary_view_active_generation = secondary_view_request_generation;
            if (
                secondary_camera_entity &&
                secondary_render_root_entity &&
                secondary_camera_entity->GetComponent<Camera>() &&
                ensure_secondary_view_output(secondary_width, secondary_height)
            )
            {
                if (secondary_root_id != secondary_render_root_entity->GetObjectId())
                {
                    secondary_root_id = secondary_render_root_entity->GetObjectId();
                    reset_view_history(preview_view);
                }
                secondary_idle_frames = 0;
                render_secondary_view = true;
            }
            else if (secondary_request_consumed)
            {
                secondary_view_ready = false;
                lock_guard<mutex> lock(screenshot_mutex);
                if (
                    secondary_capture.pending &&
                    secondary_capture.secondary_generation <= secondary_view_active_generation
                )
                {
                    secondary_capture = {};
                }
            }

            if (!render_secondary_view && HasSecondaryRenderTargets() && ++secondary_idle_frames >= secondary_release_frames)
            {
                ReleaseSecondaryRenderTargets();
                secondary_root_id = 0;
                reset_view_history(preview_view);
            }

            // one material layout serves both views, so neither invalidates the other's indices
            collect_secondary_entities();
            TickUploadMaterials();

            if (render_secondary_view)
            {
                RenderSecondaryView(secondary_camera_entity, secondary_render_root_entity, secondary_width, secondary_height);
            }

            ray_tracing_prepared_at = -1.0;
            future<void> rt_candidates;
            const bool collect_rt = m_tlas && !Xr::IsSessionRunning() && !secondary_render_root_active && !IsPathTracingActive();
            UpdateDrawCalls(collect_rt ? &rt_candidates : nullptr);

            // This slot has retired and UpdateDrawCalls has finished sizing its buffers.
            // Copy only the mapped bytes while the main thread prepares lights and the TLAS.
            const bool overlap_uploads = RenderThread::IsEnabled() && ThreadPool::GetThreadCount() >= 4 &&
                !Xr::IsSessionRunning() && !IsPathTracingActive() && !secondary_render_root_active;
            if (m_indirect_draw_count && overlap_uploads)
            {
                RHI_Buffer* buffer = GetBuffer(Renderer_Buffer::IndirectDrawData);
                const uint32_t bytes = buffer->GetStride() * m_indirect_draw_count;
                void* destination = buffer->GetMappedData();
                if (destination && bytes >= 2u * 1024u * 1024u)
                {
                    SP_ASSERT(m_indirect_draw_count <= buffer->GetElementCount());
                    buffer->ResetOffset();
                    indirect_upload = ThreadPool::AddTask([destination, source = m_indirect_draw_data.data(), bytes]()
                    {
                        memcpy(destination, source, bytes);
                    });
                    buffer->MarkDirty(0, bytes);
                }
            }

            // pre-assign screen-space shadow slices before bindless light upload so slot indices match this frame
            {
                uint32_t sss_slice = 0;
                for (Entity* entity : GetViewLightEntities())
                {
                    if (Light* light = entity ? entity->GetComponent<Light>() : nullptr)
                    {
                        if (entity->GetActive() &&
                            light->GetLightType() == LightType::Directional &&
                            light->GetFlag(LightFlags::Shadows) &&
                            light->GetFlag(LightFlags::ShadowsScreenSpace) &&
                            light->GetIntensityRadiometric() != 0.0f)
                        {
                            light->SetScreenSpaceShadowsSliceIndex(sss_slice++);
                        }
                    }
                }
            }
            TickUploadBindlessDependencies(indirect_upload.valid(), overlap_uploads ? &draw_upload : nullptr);

            // Join before frame constants consume the TLAS candidate list.
            if (rt_candidates.valid())
            {
                SP_PROFILE_CPU_START("rt_collect_wait");
                rt_candidates.get();
                SP_PROFILE_CPU_END();
            }
            UpdatePersistentLines();
            AddLinesToBeRendered();
        }

        // xrBeginFrame must precede UpdateFrameConstantBuffer so per eye matrices reflect this frame's predicted pose, paired with xrEndFrame below
        bool xr_should_render = false;
        if (Xr::IsSessionRunning())
        {
            xr_should_render = Xr::BeginFrame();
        }

        if (render_world)
        {
            SP_PROFILE_CPU_START("frame_constants");
            UpdateFrameConstantBuffer();
            SP_PROFILE_CPU_END();
            draw_watermark();
        }
        else if (can_render)
        {
            // Loading frames still need the correct UI color space. The world
            // and its camera may be changing on a worker, so leave them alone.
            Cb_Frame ui_frame = {};
            update_display_constants(ui_frame);
            ui_frame.frame = static_cast<uint32_t>(m_frame_num);
            GetBuffer(Renderer_Buffer::ConstantFrame)->Update(&ui_frame);
        }

        PrepareFramePacket(can_render, render_world, xr_should_render);

        if (render_world)
        {
            PrepareIcons();
            PrepareParticles();
            PrepareFonts();
            m_frame_packet.rt_lines_vertices.swap(m_lines_vertices);
            m_frame_packet.rt_debug_triangles_vertices.swap(m_debug_triangles_vertices);
            m_lines_vertices.clear();
            m_debug_triangles_vertices.clear();
        }
        else
        {
            m_lines_vertices.clear();
            m_debug_triangles_vertices.clear();
            m_icons.clear();
        }

        out_can_run_async =
            RenderThread::IsEnabled() &&
            can_render &&
            render_world &&
            m_first_frame_completed &&
            m_frame_num >= 3 &&
            !Xr::IsSessionRunning() &&
            !IsPathTracingActive() &&
            !secondary_render_root_active &&
            !m_present_in_renderer &&
            (IsRayTracedShadowsActive() || IsRestirActive() || GetViewLightEntities().empty());

        if (out_can_run_async)
        {
            RHI_Device::Bind(RHI_Frame_List::Graphics);
            {
                vector<QueuedTextureUpload> texture_uploads;
                {
                    lock_guard lock(queued_texture_uploads_mutex);
                    texture_uploads.swap(queued_texture_uploads);
                }
                for (const QueuedTextureUpload& upload : texture_uploads)
                {
                    ++m_pass_state.path_tracing.scene_revision;
                    upload.texture->UpdateRegion(upload.x, upload.y, upload.width, upload.height, upload.data.data(), true);
                }
            }

            RHI_SyncPrimitive* uploads_wait_timeline = m_cross_queue_sync.gi_upload_hazard ? m_cross_queue_sync.gi_timeline : nullptr;
            const uint64_t uploads_wait_value        = uploads_wait_timeline ? m_cross_queue_sync.gi_timeline_value : 0;
            m_cross_queue_sync.gi_upload_hazard      = false;
            RHI_Work uploads                         = RHI_Device::Submit(RHI_Frame_List::Graphics, nullptr, false, nullptr, uploads_wait_timeline, uploads_wait_value);
            m_frame_packet.uploads_timeline          = uploads.timeline.get();
            m_frame_packet.uploads_value             = uploads.value;

            // record BLAS/TLAS updates on ComputeA on main thread so World::Tick(N+1) cannot race entity transforms
            if (RHI_Device::IsRecording(RHI_Frame_List::ComputeA))
            {
                RHI_Device::Bind(RHI_Frame_List::ComputeA);
                m_pass_state.skip_rt_trace = false;
                UpdateAccelerationStructures(m_frame_packet.uploads_timeline, m_frame_packet.uploads_value);
                m_frame_packet.tlas_prepared_on_main = true;
                RHI_Device::Bind(RHI_Frame_List::Graphics);
            }
        }

        // The culling passes in ProduceFrame are the first consumers of these
        // mapped frame ranges. Finish both copies before recording culling.
        if (draw_upload.valid())
        {
            SP_PROFILE_CPU_START("draw_upload_wait");
            draw_upload.get();
            SP_PROFILE_CPU_END();
        }
        if (indirect_upload.valid())
        {
            SP_PROFILE_CPU_START("indirect_upload_wait");
            indirect_upload.get();
            SP_PROFILE_CPU_END();
        }

        if (render_world && can_render && !IsSecondaryViewActive())
        {
            // Commit transform history synchronously on the main thread once PrepareFrame has consumed every entity's
            // previous matrix (UpdateDrawCalls, UpdateFrameCb_RadialBlurHubs), before ExecuteFrame runs on the render
            // thread and overlaps with Frame N+1's World::Tick(). Committing inside Pass_GBuffer on the render thread
            // races World::Tick(N+1), leaving moved entities on the prior epoch so GetMatrixPrevious() returns m_matrix
            // (zeroing object velocity in tex_velocity, breaking NRD/TAA reprojection, and dropping wheel motion blur).
            Entity::CommitTransformHistory();
        }
    }

    void Renderer::BeginRenderThreadHandoff()
    {
        RHI_Device::TransferFrameListsOut(m_frame_packet.frame_lists, m_frame_packet.frame_bound);
    }

    void Renderer::SetCleanView(bool enabled)
    {
        if (state().clean_view != enabled)
        {
            RenderThread::WaitForIdle();
            state().clean_view = enabled;
        }
    }

    void Renderer::SetFrameReference(bool capture)
    {
        // Called before building the viewport draw list. The previous UI packet
        // can still be sampling the old reference on the render thread.
        RenderThread::WaitForIdle();
        frame_reference.reset();
        reference_pending = capture;
    }

    RHI_Texture* Renderer::GetFrameReference()
    {
        return reference_pending.load(memory_order_acquire) ? nullptr : frame_reference.get();
    }

    void Renderer::ExecuteFrame(const bool with_ui_snapshot)
    {
        const bool on_render_thread = RenderThread::IsRenderThread();
        if (on_render_thread)
        {
            RHI_Device::TransferFrameListsIn(m_frame_packet.frame_lists, m_frame_packet.frame_bound);
            Profiler::TimeBlockStart("render_thread_frame", TimeBlockType::Cpu);
        }

        const bool can_render       = m_frame_packet.can_render;
        const bool render_world     = m_frame_packet.render_world;
        const bool xr_should_render = m_frame_packet.xr_should_render;

        // The load screen skips ProduceFrame. Feed the pipeline compiler here
        // too, while the CPU is still parsing and preparing the world.
        if (can_render && !render_world)
            pso_prewarm::tick();

        if (render_world)
        {
            ProduceFrame();
            if (reference_pending && m_frame_packet.scene_recorded && !secondary_render_root_active)
            {
                RHI_Texture* frame = GetRenderTarget(Renderer_RenderTarget::frame_output);
                // Use the actual output dimensions after any pending viewport resize.
                frame_reference = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, frame->GetWidth(), frame->GetHeight(), 1, 1,
                    frame->GetFormat(), RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, "editor_frame_reference");
                if (frame_reference->GetRhiResource())
                {
                    RHI_CommandList::Copy(frame, frame_reference.get(), false);
                }
                else
                {
                    frame_reference.reset();
                }
                reference_pending.store(false, memory_order_release);
            }
            // A cold start can clear the output to black until the first scene
            // pipelines finish. Later background compiles need not interrupt a clip.
            if (!video_ready && m_frame_packet.scene_recorded && !m_pass_state.skip_rt_trace && RHI_Device::GetPipelineCompilingCount() == 0)
                video_ready = true;

            // Nothing draws a UI when the renderer presents by itself. Otherwise CaptureUi records the frame.
            if (video.requested && m_present_in_renderer)
                record_video_frame(m_frame_resource_index, nullptr);

            // lighting through post is recorded, hand it to the gpu now, otherwise it waits for the
            // editor ui and the swapchain acquire, the final list only blits, draws the ui and presents
            if (!Xr::IsSessionRunning() && RHI_Device::IsRecording(RHI_Frame_List::Graphics))
            {
                RHI_Device::Submit(
                    RHI_Frame_List::Graphics,
                    nullptr,
                    false,
                    nullptr,
                    m_cross_queue_sync.pending_compute_timeline,
                    m_cross_queue_sync.pending_compute_timeline_value
                );
                // The graphics queue has consumed the compute dependency. Its UI
                // and present submission follows this batch on the same queue.
                m_cross_queue_sync.pending_compute_timeline       = nullptr;
                m_cross_queue_sync.pending_compute_timeline_value = 0;
                RHI_Device::SetFrameWait(nullptr, 0);
                RHI_Device::Bind(RHI_Frame_List::Graphics);
            }
        }

        if (xr_should_render && can_render)
        {
            RHI_Texture* stereo_output = GetRenderTarget(Renderer_RenderTarget::frame_output_stereo);
            RHI_CommandList::BeginMarker("blit_to_xr_swapchain");
            RHI_CommandList::BlitToXrSwapchain(stereo_output ? stereo_output : GetRenderTarget(Renderer_RenderTarget::frame_output));
            RHI_CommandList::EndMarker();
        }

        // submit gpu work before xrEndFrame so the compositor does not read a stale swapchain image
        if (m_present_in_renderer)
        {
            RHI_Device::AcquireSwapChainImage();
            if (
                can_render &&
                RHI_Device::GetSwapChain() &&
                RHI_Device::GetSwapChain()->IsImageAcquired()
            )
            {
                RHI_Device::BlitToBackBuffer(GetRenderTarget(Renderer_RenderTarget::frame_output));
            }
            {
                RHI_Work submitted = RHI_Device::EndFrame(
                    m_cross_queue_sync.pending_compute_timeline,
                    m_cross_queue_sync.pending_compute_timeline_value
                );
                FrameResource& frame_resource                     = m_frame_resources[m_frame_resource_index];
                frame_resource.completion_timeline                = submitted.timeline.get();
                frame_resource.completion_value                   = submitted.value;
                m_cross_queue_sync.pending_compute_timeline       = nullptr;
                m_cross_queue_sync.pending_compute_timeline_value = 0;

                if (can_render && CanCompleteFirstFrame())
                {
                    if (submitted.timeline && submitted.value > 0)
                    {
                        submitted.timeline->Wait(UINT64_MAX, submitted.value);
                    }
                    NotifyFirstFrameCompleted();
                }
            }
            FinalizeScreenshotReadback();
            EndXrFrame();
        }
        else if (Xr::IsSessionRunning())
        {
            if (xr_should_render && can_render)
            {
                RHI_Work submitted = RHI_Device::Submit(
                    RHI_Frame_List::Graphics,
                    nullptr,
                    false,
                    nullptr,
                    m_cross_queue_sync.pending_compute_timeline,
                    m_cross_queue_sync.pending_compute_timeline_value
                );

                FrameResource& frame_resource                     = m_frame_resources[m_frame_resource_index];
                frame_resource.completion_timeline                = submitted.timeline.get();
                frame_resource.completion_value                   = submitted.value;
                m_cross_queue_sync.pending_compute_timeline       = frame_resource.completion_timeline;
                m_cross_queue_sync.pending_compute_timeline_value = frame_resource.completion_value;

                EndXrFrame();
            }
            else
            {
                EndXrFrame();
            }
        }
        else if (with_ui_snapshot)
        {
            gui::execute_render_on_render_thread();
        }

        if (can_render)
        {
            m_frame_num++;
            TickLogClusterOverflowRateLimited();
        }

        RenderDoc::Tick();

        if (on_render_thread)
        {
            Profiler::TimeBlockEnd(TimeBlockType::Cpu);
            Profiler::EndRenderThreadFrame();
            RHI_Device::ClearFrameLists();
        }
    }

    void Renderer::Tick()
    {
        bool can_run_async = false;
        PrepareFrame(can_run_async);
        ExecuteFrame(false);
    }

    bool Renderer::HasCompletedFirstFrame()
    {
        return m_first_frame_completed;
    }

    bool Renderer::CanCompleteFirstFrame()
    {
        if (m_first_frame_completed)
            return false;

        // The editor has its own loading view. Let it present immediately and
        // start the render thread before large world uploads and RT builds.
        if (Engine::IsFlagSet(EngineMode::EditorVisible) || Engine::IsHeadless())
            return m_frame_packet.can_render;

        // A standalone game needs the camera pass, not just the UI overlay.
        if (!m_frame_packet.render_world || World::IsPlayBooting())
            return false;
        if (!m_frame_packet.has_camera)
            return true;
        return m_frame_packet.scene_recorded && !m_pass_state.skip_rt_trace;
    }

    void Renderer::NotifyFirstFrameCompleted()
    {
        if (m_first_frame_completed)
        {
            return;
        }
        m_first_frame_completed = true;
        Engine::LogStartupStep("first frame");
        SP_FIRE_EVENT(EventType::RendererOnFirstFrameCompleted);
    }

    void Renderer::RenderSecondaryView(Entity* camera_entity, Entity* root, const uint32_t width, const uint32_t height)
    {
        SP_PROFILE_CPU();

        Camera* camera = camera_entity->GetComponent<Camera>();
        camera->SetAspectRatioOverride(static_cast<float>(width) / static_cast<float>(height));
        camera->Tick();
        root->SetActive(true);
        secondary_render_root_active = root;
        preview_view.camera          = camera;
        active_view                  = &preview_view;

        // the view writes the secondary slot of every per frame buffer, the primary's slot of this frame is left alone
        const uint32_t primary_frame_resource = m_frame_resource_index;
        swap_view_state(preview_view);
        SetViewRenderTargets(true);
        BindFrameResource(primary_frame_resource + renderer_draw_data_buffer_count);
        m_cpu_indirect_draw_arg_count = 0;
        m_resolution_render           = Vector2(static_cast<float>(width), static_cast<float>(height));
        m_resolution_output           = m_resolution_render;
        if (EnsureSecondaryRenderTargets())
        {
            swap_view_state(preview_view);
            reset_view_history(preview_view);
            swap_view_state(preview_view);
        }

        for (Entity* entity : secondary_render_entities)
        {
            Render* render = entity->GetComponent<Render>();
            render->UpdateAabb();
            render->SetVisible(true);
        }
        m_is_hiz_suppressed    = true;
        m_draw_data_count      = 0;
        m_draw_data_gpu_synced = false;

        UpdateDrawCalls();
        TickUploadBindlessDependencies();
        UpdateFrameConstantBuffer();
        // The primary packet is prepared later. Snapshot the preview camera
        // here so its meter and frame constants use the same view.
        PrepareFramePacket(true, true, false);
        ProduceFrame();

        // runs on the display ready frame, after post process, so the backdrop stays flat
        // and the wires stay crisp instead of being blurred by depth of field
        RHI_Texture* frame_output = GetRenderTarget(Renderer_RenderTarget::frame_output);
        Pass_PreviewStudio(frame_output);
        Pass_Blit(frame_output, secondary_view_output.get(), false);

        // the primary's work is queued behind everything this view recorded, on both queues, so the gpu
        // scratch the views share (light clusters, cull counters, blur) is never rewritten under a reader
        RHI_Device::Bind(RHI_Frame_List::Graphics);
        RHI_Device::Submit(RHI_Frame_List::Graphics, nullptr, false, nullptr, m_cross_queue_sync.pending_compute_timeline, m_cross_queue_sync.pending_compute_timeline_value);
        RHI_Device::Bind(RHI_Frame_List::Graphics);
        m_cross_queue_sync.pending_compute_timeline       = nullptr;
        m_cross_queue_sync.pending_compute_timeline_value = 0;
        RHI_Device::SetFrameWait(nullptr, 0);
        RHI_Device::BeginComputeLists();

        swap_view_state(preview_view);
        SetViewRenderTargets(false);
        BindFrameResource(primary_frame_resource);
        m_cpu_indirect_draw_arg_count = 0;
        m_draw_data_count             = 0;
        m_draw_data_gpu_synced        = false;
        active_view                   = &primary_view;
        root->SetActive(false);
        secondary_render_root_active = nullptr;

        secondary_view_ready            = true;
        secondary_view_ready_generation = secondary_view_active_generation;
        lock_guard<mutex> lock(screenshot_mutex);
        // any render at or after the requested generation satisfies the capture, an exact
        // match would strand the request whenever the preview panel refreshed in between
        if (secondary_capture.pending && secondary_capture.secondary_generation <= secondary_view_active_generation)
        {
            secondary_capture.pending = false;
            secondary_capture.ready   = true;
        }
    }

    void Renderer::TickRecreateOptionalRenderTargetsIfNeeded()
    {
        if (!m_initialized_resources)
        {
            return;
        }

        if (!WantsSplitRc() || IsStereoView())
        {
            ReleaseSplitRc();
        }

        static uint32_t options_hash  = 0;
        static float restir_scale_old = -1.0f;

        const uint32_t ssao_half_bits = cvar_ssao_half_res.GetValue() > 0.5f ? 2u : (cvar_ssao_half_res.GetValue() >= -0.5f ? 1u : 0u);
        const uint32_t rt_half_bits   = cvar_rt_half_res.GetValue() > 0.5f ? 2u : (cvar_rt_half_res.GetValue() >= -0.5f ? 1u : 0u);
        const uint32_t options_hash_new =
            (WantsSsao() << 0) |
            ((cvar_ray_traced_reflections.GetValue() == 1.0f) << 1) |
            (cvar_restir_pt.GetValueAs<bool>() << 2) |
            (cvar_restir_pt_async.GetValueAs<bool>() << 3) |
            (ssao_half_bits << 4) |
            (rt_half_bits << 6) |
            ((cvar_ray_traced_gi.GetValue() == 1.0f) << 8) |
            (IsPathTracingActive() << 9) |
            (IsStereoView() << 10) |
            (cvar_reflection_quality.GetValueAs<uint32_t>() << 11) |
            (cvar_shadow_quality.GetValueAs<uint32_t>() << 13) |
            (RHI_VendorTechnology::RayReconstruction_IsActive() << 15);
        const float    restir_scale_new = cvar_restir_pt_scale.GetValue();

        if (options_hash_new != options_hash || restir_scale_new != restir_scale_old)
        {
            RHI_Device::QueueWaitAll(true);
            RHI_Device::DeletionQueueParse();
            UpdateOptionalRenderTargets();
            RHI_Device::DeletionQueueParse();
            options_hash     = options_hash_new;
            restir_scale_old = restir_scale_new;
        }
    }

    void Renderer::TickUpdateHiZSuppressionState()
    {
        // suppress hi-z while loading and for a grace window after, draw calls and acceleration structures stabilize first
        static uint32_t post_load_frames = 0;
        static bool was_loading          = true;
        const bool is_loading            = ProgressTracker::IsLoading();
        frame_is_loading                 = is_loading && !World::IsWarmingUp();

        if (is_loading)
        {
            was_loading = true;
        }
        else if (was_loading)
        {
            was_loading      = false;
            post_load_frames = 30;
        }

        if (post_load_frames > 0)
        {
            post_load_frames--;
        }

        m_is_hiz_suppressed = is_loading || post_load_frames > 0;
    }

    void Renderer::TickAdvanceFrameConstantBufferRing()
    {
        m_frame_cb_ring_slot++;
        if (m_frame_cb_ring_slot == renderer_draw_data_buffer_count)
        {
            m_frame_cb_ring_slot = 0;
            GetBuffer(Renderer_Buffer::ConstantFrame)->ResetOffset();
        }
    }

    bool Renderer::OwnsMaterialSlot(const Material* material)
    {
        const uint32_t index = material->GetIndex();
        return index < rhi_max_array_size && material_slot_owners[index] == material->GetObjectId();
    }

    void Renderer::TickUploadMaterials()
    {
        SP_PROFILE_CPU();
        // Spread demand collection over 32 frames; mip residency does not need
        // a full island traversal every frame. Publish the maximum over the whole
        // sweep so shared materials do not oscillate between their near/far users.
        Camera* streaming_camera = Renderer::GetViewCamera();
        constexpr uint64_t demand_frames = 32;
        struct MaterialDemand
        {
            weak_ptr<Material> material;
            float pixels = 0.0f;
            float full_resolution_pixels = 0.0f;
            uint32_t revision = 0;
            bool foreground = false;
        };
        static unordered_map<uint64_t, MaterialDemand> material_pixels;
        static uint64_t demand_cycle = numeric_limits<uint64_t>::max();
        if (demand_cycle != m_frame_num / demand_frames)
        {
            material_pixels.clear();
            demand_cycle = m_frame_num / demand_frames;
        }
        const Vector3 streaming_position = streaming_camera ? streaming_camera->GetEntity()->GetPosition() : Vector3::Zero;
        const float streaming_focal_length = streaming_camera ? GetViewport().height / (2.0f * tan(streaming_camera->GetFovVerticalRad() * 0.5f)) : 0.0f;
        const auto& streaming_entries = render_scene_data(false);
        SP_PROFILE_CPU_START("material_demand");
        for (size_t i = m_frame_num % demand_frames; i < streaming_entries.size(); i += demand_frames)
        {
            const RenderSceneData& data = *streaming_entries[i];
            Render* render = data.render;
            Material* material = data.material;
            if (!material) continue;
            auto [it, inserted] = material_pixels.try_emplace(material->GetObjectId());
            if (inserted)
            {
                it->second.material = static_pointer_cast<Material>(material->weak_from_this().lock());
            }
            if (inserted || it->second.revision != material->GetRevision())
            {
                it->second.revision = material->GetRevision();
                it->second.full_resolution_pixels = 0.0f;
                // Request() reserves an extra mip: once twice the projected
                // pixels cover every source texture, all requests are mip zero.
                // Further instances cannot increase this material's residency.
                for (RHI_Texture* texture : material->GetTextures())
                    if (texture)
                        it->second.full_resolution_pixels = max(it->second.full_resolution_pixels,
                            0.5f * static_cast<float>(max(texture->GetWidth(), texture->GetHeight())));
            }
            float& demand = it->second.pixels;
            const float full_resolution_pixels = it->second.full_resolution_pixels;
            if (full_resolution_pixels == 0.0f || (demand >= full_resolution_pixels && it->second.foreground)) continue;

            // An instance group's box can span a large part of the landscape.
            // Use it to reject remote groups, then check the actual instances
            // so a distant forest doesn't compete with the trunk at the camera.
            auto within_reach = [&](const BoundingBox& box)
            {
                return (box.GetClosestPoint(streaming_position) - streaming_position).LengthSquared() < 4.0f * 4.0f;
            };
            if (streaming_camera && !it->second.foreground && within_reach(data.bounding_box))
            {
                const auto& groups = render->GetInstanceBoundsGroups();
                if (!render->HasInstancing() || groups.empty())
                    it->second.foreground = !data.bounding_box.IsInfinite();
                else
                {
                    for (const auto& group : groups)
                    {
                        if (!within_reach(group.bounds)) continue;
                        for (uint32_t j = group.offset; j < group.offset + group.count; ++j)
                        {
                            if (within_reach(render->GetInstanceBounds(render->GetGroupedInstanceIndex(j))))
                            {
                                it->second.foreground = true;
                                break;
                            }
                        }
                        if (it->second.foreground) break;
                    }
                }
            }
            if (demand >= full_resolution_pixels) continue;

            const float repeat_x = max(abs(render->ResolveUvTilingX()), 0.001f);
            const float repeat_y = max(abs(render->ResolveUvTilingY()), 0.001f);
            const bool world_space_uv = render->ResolveUvWorldSpace() != 0.0f;
            auto projected_pixels = [&](const BoundingBox& bounds)
            {
                if (!streaming_camera || bounds.IsInfinite()) return numeric_limits<float>::infinity();
                const Vector3& camera_position = streaming_position;
                if (bounds.Contains(camera_position)) return numeric_limits<float>::infinity();
                if (world_space_uv)
                {
                    if (streaming_camera->GetProjectionType() != Projection_Perspective)
                        return numeric_limits<float>::infinity();
                    // World UV tiling is repeats per metre. Use the nearest point on a
                    // bounding sphere for a conservative upper bound on projected density.
                    const float distance = max(streaming_camera->GetNearPlane(),
                        Vector3::Distance(camera_position, bounds.GetCenter()) - bounds.GetExtents().Length());
                    return streaming_focal_length / (max(distance, 0.001f) * min(repeat_x, repeat_y));
                }
                const math::Rectangle rect = streaming_camera->WorldToScreenCoordinates(bounds);
                return max(abs(rect.width) / repeat_x, abs(rect.height) / repeat_y);
            };
            // Cached instance groups bound all their instances without scanning every
            // transform. Off-screen users retain demand for shadows and reflections.
            float pixels = 0.0f;
            if (render->HasInstancing() && !render->GetInstanceBoundsGroups().empty())
            {
                for (const auto& group : render->GetInstanceBoundsGroups())
                {
                    pixels = max(pixels, projected_pixels(group.bounds));
                    if (pixels >= full_resolution_pixels) break;
                }
            }
            else
                pixels = projected_pixels(data.bounding_box);
            demand = max(demand, pixels);
        }
        SP_PROFILE_CPU_END();
        SP_PROFILE_CPU_START("material_requests");
        // Amortize texture-streaming demand submission evenly across demand_frames so the
        // sweep completion frame never spikes by +1 ms.
        static vector<MaterialDemand> pending_material_requests;
        static size_t pending_material_cursor = 0;
        if (m_frame_num == 0)
        {
            pending_material_requests.clear();
            pending_material_cursor = 0;
        }
        if (m_frame_num % demand_frames == demand_frames - 1)
        {
            pending_material_requests.clear();
            pending_material_requests.reserve(material_pixels.size());
            for (const auto& [id, demand] : material_pixels)
            {
                pending_material_requests.push_back(demand);
            }
            pending_material_cursor = 0;
        }
        if (pending_material_cursor < pending_material_requests.size())
        {
            const size_t total = pending_material_requests.size();
            const size_t slice = max<size_t>(1, (total + demand_frames - 1) / demand_frames);
            const size_t end   = min(total, pending_material_cursor + slice);
            for (size_t i = pending_material_cursor; i < end; ++i)
            {
                const MaterialDemand& demand = pending_material_requests[i];
                // The world can change during a sweep. Never retain or dereference a
                // removed material, and never keep GPU resources alive past shutdown.
                if (auto material = demand.material.lock())
                {
                    // A single pane can show one small cell of the room atlas.
                    // The mask is a size lookup whose entries disappear in lower mips.
                    RHI_Texture* rooms = material->GetTexture(MaterialTextureType::Emission, 1);
                    RHI_Texture* panes = material->GetTexture(MaterialTextureType::Emission, 2);
                    for (RHI_Texture* texture : material->GetTextures())
                    {
                        if (!texture)
                        {
                            continue;
                        }
                        const bool interior = rooms && (texture == rooms || texture == panes);
                        RHI_TextureStreaming::Request(texture, demand.pixels, m_frame_num, demand.foreground, interior);
                    }
                }
            }
            pending_material_cursor = end;
        }
        // Terrain layers and scatter materials can exist outside the entity list.
        auto request_full_material = [](Material* material)
        {
            if (!material) return;
            for (RHI_Texture* texture : material->GetTextures())
                RHI_TextureStreaming::Request(texture, numeric_limits<float>::infinity(), m_frame_num, true);
        };
        if (m_pass_state.terrain_enabled)
        {
            request_full_material(m_pass_state.terrain.surface);
            for (Material* layer : m_pass_state.terrain.layer_materials)
                request_full_material(layer);
        }
        for (const PassState::GpuScatterSlot& slot : m_pass_state.gpu_scatter)
            if (slot.enabled) request_full_material(slot.material);
        // the bindless slot a material owns is handed out here and a draw carries that slot as an index,
        // so this has to run before the draw data is written, doing it afterwards leaves the frame
        // sampling whatever material now sits where the index used to point, which reads as the wrong
        // texture and lands on the checkerboard whenever it resolves to the standard material

        // the secondary subtree's materials follow the world's in the layout, the world's change tracking does
        // not see them, so their own signature decides, it also drops them once the subtree is gone
        uint64_t secondary_signature = 0;
        for (Entity* entity : secondary_render_entities)
        {
            Material* material = entity->GetComponent<Render>()->GetMaterial();
            if (!material)
            {
                continue;
            }
            const uint64_t value = material->GetObjectId() ^ (static_cast<uint64_t>(material->GetRevision()) << 32) ^ static_cast<uint64_t>(material->GetResourceState());
            secondary_signature  = (secondary_signature ^ value) * 0x100000001b3ull + 0x9e3779b97f4a7c15ull;
            request_full_material(material);
        }
        static uint64_t uploaded_secondary_signature = 0;
        const bool secondary_changed = secondary_signature != uploaded_secondary_signature;
        SP_PROFILE_CPU_END();

        // Consume renderer-owned scene input changes before deciding whether to upload.
        const bool world_changed =
            HaveMaterialsChangedThisFrame();
        // terrain rules and the grass material are packed into the material buffer without touching
        // a Material, so the material revision cannot see them
        const bool bindless_changed        = m_pass_state.bindless_materials_dirty;
        const bool scene_materials_changed = GetFrameNumber() == 0 || world_changed || bindless_changed;
        const bool update_materials        = scene_materials_changed || secondary_changed;
        if (!update_materials && !bindless_textures_dirty)
        {
            return;
        }

        // Secondary views (Mesh Doctor) and background texture mip residency swaps do not change the primary scene.
        if (scene_materials_changed)
        {
            ++m_pass_state.path_tracing.scene_revision;
        }

        // a secondary view's materials are not part of the primary's scene, so they never cost it its gi history
        // a texture residency swap is the same image at another mip count and leaves gi alone, texture
        // streaming swaps every few frames while the camera moves and clearing on it kept restir at one sample
        // a material edit or a render switching material (a flickering fixture) fades the history out
        // instead of clearing it, the reservoirs re-trace visibility and re-shade on reuse so only the
        // cached emission of what changed goes stale
        static bool restir_invalidation_pending = false;
        static bool restir_fade_pending         = false;
        restir_invalidation_pending |= GetFrameNumber() == 0 || bindless_changed;
        restir_fade_pending         |= world_changed;
        if (restir_invalidation_pending || restir_fade_pending)
        {
            if (restir_invalidation_pending)
            {
                m_pass_state.restir.history_invalid = true;
            }
            else
            {
                m_pass_state.restir.history_fade_frames = restir_history_fade_frames;
            }
            restir_invalidation_pending = false;
            restir_fade_pending         = false;
        }

        // traffic eases its brake lamps most frames, that moves a few numbers in materials that keep their slot and their
        // textures, repacking every material and the texture table for it costs milliseconds, so those go up in place
        material_values_to_upload.clear();
        if (GetFrameNumber() != 0 && !secondary_changed && !bindless_changed && world_changed)
        {
            material_values_to_upload = GetMaterialsWithChangedValues();
            for (Material* material : material_values_to_upload)
            {
                const uint32_t index = material->GetIndex();
                if (index >= rhi_max_array_size || material_slot_owners[index] != material->GetObjectId())
                {
                    // not in the uploaded table as far as it can be told, the full upload sorts it out
                    material_values_to_upload.clear();
                    break;
                }
            }
        }
        const bool values_only = !material_values_to_upload.empty();

        if (update_materials)
        {
            m_pass_state.bindless_materials_dirty = false;
            uploaded_secondary_signature = secondary_signature;
            // The incremental TLAS scan checks material revisions, flags and
            // masks. Animating a brake light keeps its slot and needs no
            // structural rebuild or full geometry table upload.
            if (scene_materials_changed && !values_only)
            {
                materials_uploaded_this_frame = true;
            }
            UpdateMaterials();
            material_values_to_upload.clear();
        }
        // A values-only upload updates the existing parameter buffer in place.
        // Texture slots and image views only need revisiting on a residency change.
        if (values_only && !bindless_textures_dirty)
            return;
        bindless_textures_dirty = false;
        SP_PROFILE_CPU_START("material_bindless");
        // a residency swap only touches the swapped textures, the full table is prepared with the materials
        const vector<shared_ptr<RHI_Texture>> streamed = RHI_TextureStreaming::TakePublished();
        if (update_materials && !values_only)
        {
            RHI_CommandList::PrepareTexturesForSampling(&m_bindless_textures);
        }
        else
        {
            RHI_CommandList::PrepareTexturesForSampling(streamed);
        }
        RHI_Device::UpdateBindlessMaterials(
            &m_bindless_textures,
            update_materials && !values_only ? GetBuffer(Renderer_Buffer::MaterialParameters) : nullptr
        );
        SP_PROFILE_CPU_END();

        // null srvs write the 1m checkerboard, keep retrying until gpu prep finishes
        for (RHI_Texture* texture : m_bindless_textures)
        {
            if (texture && !texture->GetRhiSrv())
            {
                m_pass_state.bindless_materials_dirty = true;
                break;
            }
        }
    }

    void Renderer::TickUploadBindlessDependencies(bool indirect_upload_pending, future<void>* draw_upload)
    {
        SP_PROFILE_CPU();
        // run during loading so newly published entities pick up materials and lights as they arrive
        const bool initialize     = GetFrameNumber() == 0;
        const bool secondary      = secondary_render_root_active != nullptr;

        if (secondary)
        {
            // its lights are inactive while the world ticks, so their matrices are fitted here, to its own camera and atlas
            UpdateLights();
            UpdateShadowAtlas();
            for (Entity* entity : light_entities())
            {
                entity->GetComponent<Light>()->UpdateMatrices();
            }
        }

        // frustum and draw distance membership depend on the camera, rebuild every frame
        SP_PROFILE_CPU_START("bindless_lights");
        UpdateLights();
        bool lights_changed = initialize;
        if (!secondary)
        {
            // the atlas only holds the lights that are indexed and close enough to shadow, a set that follows the camera,
            // packing only when a light was edited left any light that came into view afterwards without a slice
            static uint64_t shadow_set_packed = 0;
            uint64_t shadow_set               = 1469598103934665603ull;
            bool has_shadowed_lights          = false;
            // ray traced shadows empty the atlas and its resolution sizes the slices, either one changing asks for a new packing
            const bool trace_shadows = IsRayTracedShadowsActive() || IsRestirActive() || IsPathTracingActive();
            shadow_set = (shadow_set ^ (trace_shadows ? 1ull : 0ull)) * 1099511628211ull;
            shadow_set = (shadow_set ^ GetRenderTarget(Renderer_RenderTarget::shadow_atlas)->GetWidth()) * 1099511628211ull;
            // The atlas stays empty while tracing. Clear it on transition, but
            // moving lights cannot change the packing or require a second upload.
            if (!trace_shadows)
            {
                for (Entity* entity : light_entities())
                {
                    Light* light = entity->GetComponent<Light>();
                    if (light && light->GetIndex() != numeric_limits<uint32_t>::max() && light->IsShadowEffective())
                    {
                        has_shadowed_lights = true;
                        shadow_set = (shadow_set ^ entity->GetObjectId()) * 1099511628211ull;
                        shadow_set = (shadow_set ^ light->GetSliceCount()) * 1099511628211ull;
                    }
                }
            }

            // only run per-light hash tracking when shadowed lights or path tracing/ReSTIR actually consume it
            const bool need_light_diff = has_shadowed_lights || WantsSplitRc() || IsPathTracingActive() || cvar_restir_pt.GetValueAs<bool>();
            if (need_light_diff)
            {
                lights_changed |= HaveLightsChanged();
            }

            if (shadow_set != shadow_set_packed || (lights_changed && has_shadowed_lights))
            {
                // indices come first, the packing skips lights without one, then the buffer is refilled with the new rectangles
                UpdateShadowAtlas();
                UpdateLights();
                shadow_set_packed = shadow_set;
            }
        }
        if (lights_changed && (WantsSplitRc() || IsPathTracingActive() || cvar_restir_pt.GetValueAs<bool>()) && HavePathTracingLightsChanged())
        {
            ++m_pass_state.path_tracing.scene_revision;
        }
        {
            static RHI_Buffer* last_bindless_lights_buffer = nullptr;
            RHI_Buffer* light_buffer                       = GetBuffer(Renderer_Buffer::LightParameters);
            if (initialize || light_buffer != last_bindless_lights_buffer)
            {
                RHI_Device::UpdateBindlessLights(light_buffer);
                last_bindless_lights_buffer = light_buffer;
            }
        }
        SP_PROFILE_CPU_END();

        // aabbs change every frame with entity transforms
        SP_PROFILE_CPU_START("bindless_aabbs");
        UpdateBoundingBoxes();
        SP_PROFILE_CPU_END();
        SP_PROFILE_CPU_START("bindless_frame_uploads");
        static bool aabbs_descriptor_set = false;
        if (!aabbs_descriptor_set)
        {
            RHI_Device::UpdateBindlessAABBs(GetBuffer(Renderer_Buffer::AABBs));
            aabbs_descriptor_set = true;
        }

        // draw data, single descriptor for all frame slots avoids races where a host visible descriptor swap could overlap a gpu read
        if (m_draw_data_count > 0)
        {
            RHI_Buffer* buffer               = GetBuffer(Renderer_Buffer::DrawData);
            const uint32_t frame_byte_offset = m_frame_resource_index * renderer_max_draw_calls * static_cast<uint32_t>(sizeof(Sb_DrawData));
            const uint32_t upload_size       = static_cast<uint32_t>(sizeof(Sb_DrawData)) * m_draw_data_count;
            if (void* mapped = buffer->GetMappedData())
            {
                // Stream the scene's contiguous records in one copy instead of
                // interleaving thousands of small write-combined GPU writes
                // with pointer chasing and material sorting on the CPU.
                char* destination = static_cast<char*>(mapped) + frame_byte_offset;
                if (draw_upload && upload_size >= 1024u * 1024u)
                {
                    // Only the finalized scene prefix is copied, overlays append
                    // after it. The copy is joined before culling is recorded.
                    *draw_upload = ThreadPool::AddTask([destination, source = m_draw_data_cpu.data(), upload_size]()
                    {
                        memcpy(destination, source, upload_size);
                    });
                }
                else
                {
                    ThreadPool::ParallelCopy(destination, m_draw_data_cpu.data(), upload_size);
                }
                buffer->MarkDirty(frame_byte_offset, upload_size);
            }
            else
            {
                RHI_CommandList::UpdateBuffer(buffer, frame_byte_offset, upload_size, &m_draw_data_cpu[0]);
            }
        }
        if (!m_decal_data.empty())
        {
            RHI_Buffer* buffer = GetBuffer(Renderer_Buffer::Decals);
            const uint32_t offset = m_frame_resource_index * renderer_max_decals * sizeof(DecalParameters);
            const uint32_t size = static_cast<uint32_t>(m_decal_data.size() * sizeof(DecalParameters));
            if (void* mapped = buffer->GetMappedData())
                memcpy(static_cast<char*>(mapped) + offset, m_decal_data.data(), size);
            else
                RHI_CommandList::UpdateBuffer(buffer, offset, size, m_decal_data.data());
        }
        if (Weather::IsShelterActive())
        {
            RHI_Buffer* buffer = GetBuffer(Renderer_Buffer::RainOcclusion);
            const uint32_t size = Weather::occlusion_resolution * Weather::occlusion_resolution * sizeof(float);
            const uint32_t offset = m_frame_resource_index * size;
            if (void* mapped = buffer->GetMappedData())
                memcpy(static_cast<char*>(mapped) + offset, Weather::GetOcclusionHeights(), size);
            else
                RHI_CommandList::UpdateBuffer(buffer, offset, size, Weather::GetOcclusionHeights());
        }
        // Commands for the chassis atlas and marks attached to individual moving parts.
        SurfaceWaterState& water = m_pass_state.surface_water;
        water.frame = Renderer::GetSurfaceWater();
        water.command_count = 0;
        if (water.frame.active && !secondary_render_root_active && !water.frame.dirt_commands.empty())
        {
            RHI_Buffer* buffer = GetBuffer(Renderer_Buffer::CarDirtCommands);
            water.command_count = min(static_cast<uint32_t>(water.frame.dirt_commands.size()), SurfaceWater::dirt_commands_max);
            const uint32_t offset = m_frame_resource_index * SurfaceWater::dirt_commands_max * sizeof(SurfaceDirtCommand);
            const uint32_t size = water.command_count * sizeof(SurfaceDirtCommand);
            if (void* mapped = buffer->GetMappedData())
                memcpy(static_cast<char*>(mapped) + offset, water.frame.dirt_commands.data(), size);
            else
                RHI_CommandList::UpdateBuffer(buffer, offset, size, water.frame.dirt_commands.data());
        }
        if (has_part_dirt(water.frame))
        {
            RHI_Buffer* buffer = GetBuffer(Renderer_Buffer::CarDirtEntries);
            const uint32_t offset = m_frame_resource_index * SurfaceWater::dirt_entries_max * sizeof(Vector4);
            const uint32_t size = static_cast<uint32_t>(water.frame.dirt_entries.size_bytes());
            if (void* mapped = buffer->GetMappedData())
            {
                memcpy(static_cast<char*>(mapped) + offset, water.frame.dirt_entries.data(), size);
                buffer->MarkDirty(offset, size);
            }
            else
                RHI_CommandList::UpdateBuffer(buffer, offset, size, water.frame.dirt_entries.data());
        }
        // mark synced even when empty so later imgui/editor WriteDrawData can stage mid-frame on d3d12
        m_draw_data_gpu_synced = true;

        // geometry buffers, vertex pulling via bindless structured buffers
        // the bindless set is shared by every frame in flight and written in place, a buffer that grew mid session
        // must not be swapped under frames still executing, they would read the new buffer before this frame copies into it
        static uint64_t last_vertex_buffer_id   = 0;
        static uint64_t last_index_buffer_id    = 0;
        static uint64_t last_instance_buffer_id = 0;
        RHI_Buffer* current_vertex   = GeometryBuffer::GetVertexBuffer();
        RHI_Buffer* current_index    = GeometryBuffer::GetIndexBuffer();
        RHI_Buffer* current_instance = GeometryBuffer::GetInstanceBuffer();
        if (!current_instance)
        {
            current_instance = GetBuffer(Renderer_Buffer::DummyInstance);
        }
        const bool vertex_swapped   = current_vertex && current_vertex->GetObjectId() != last_vertex_buffer_id;
        const bool index_swapped    = current_index && current_index->GetObjectId() != last_index_buffer_id;
        const bool instance_swapped = current_instance && current_instance->GetObjectId() != last_instance_buffer_id;
        if ((vertex_swapped && last_vertex_buffer_id != 0) || (index_swapped && last_index_buffer_id != 0) || (instance_swapped && last_instance_buffer_id != 0))
        {
            RHI_Device::QueueWaitAll();
        }
        if (vertex_swapped)
        {
            RHI_Device::UpdateBindlessGeometryVertices(current_vertex);
            last_vertex_buffer_id = current_vertex->GetObjectId();
        }
        if (index_swapped)
        {
            RHI_Device::UpdateBindlessGeometryIndices(current_index);
            last_index_buffer_id = current_index->GetObjectId();
        }

        // global instance buffer for instanced indirect draws, falls back to dummy until the global buffer exists
        if (instance_swapped)
        {
            RHI_Device::UpdateBindlessInstances(current_instance);
            last_instance_buffer_id = current_instance->GetObjectId();
        }

        // indirect draw args, slot 0 opaque slot 1 alpha-tested, slots 2 and 3 their late ranges, layout matches VkDrawIndirectCommand on the first 16 bytes
        // index_count aliases vertex_count and is bumped 3 at a time by the triangle cull, instance_count fixed at 1
        Sb_IndirectDrawArgs draw_args[4] = {};
        for (Sb_IndirectDrawArgs& args : draw_args)
        {
            args.instance_count = 1;
        }
        RHI_Buffer* args_buffer = GetBuffer(Renderer_Buffer::IndirectDrawArgs);
        args_buffer->ResetOffset();
        args_buffer->Update(&draw_args[0], sizeof(draw_args));

        // indirect dispatch args, slot 0 opaque (or full list for vs path), slot 1 alpha for mesh path, slots 2 and 3 their late ranges
        // group_count_x is bumped by the meshlet cull, group_count_y/z fixed at 1, slots 4 to 7 are the mesh grids cull_phase writes,
        // slots 8 to 11 are the batched impostor counts and 16-quad-per-group mesh grids
        Sb_IndirectDispatchArgs dispatch_args[TRIANGLE_DISPATCH_ARGS_COUNT] = {};
        dispatch_args[GEOMETRY_STATS_SLOT] = { 0, 0, 0 };
        RHI_Buffer* dispatch_args_buffer         = GetBuffer(Renderer_Buffer::TriangleDispatchArgs);
        dispatch_args_buffer->ResetOffset();
        dispatch_args_buffer->Update(&dispatch_args[0], sizeof(dispatch_args));

        // single slot indirect dispatch args for the meshlet cull (phase b), group_count_x bumped by the instance cull (phase a)
        Sb_IndirectDispatchArgs instance_dispatch = {};
        instance_dispatch.group_count_y          = 1;
        instance_dispatch.group_count_z          = 1;
        RHI_Buffer* instance_dispatch_buffer     = GetBuffer(Renderer_Buffer::InstanceDispatchArgs);
        instance_dispatch_buffer->ResetOffset();
        instance_dispatch_buffer->Update(&instance_dispatch, sizeof(Sb_IndirectDispatchArgs));

        if (m_indirect_draw_count > 0 && !indirect_upload_pending)
        {
            RHI_Buffer* data_buffer = GetBuffer(Renderer_Buffer::IndirectDrawData);
            data_buffer->ResetOffset();
            data_buffer->Update(&m_indirect_draw_data[0], data_buffer->GetStride() * m_indirect_draw_count);
        }

        if (m_cull_task_count > 0)
        {
            // This frame slot has completed its previous GPU use. Grow its mapped
            // task buffer instead of dropping draws when the island fills the view.
            FrameResource& frame = m_frame_resources[m_frame_resource_index];
            if (frame.cull_tasks->GetElementCount() < m_cull_task_count)
            {
                uint32_t capacity = frame.cull_tasks->GetElementCount();
                while (capacity < m_cull_task_count) capacity *= 2;
                frame.cull_tasks = make_shared<RHI_Buffer>(RHI_Buffer_Type::Instance, sizeof(Sb_CullTask),
                    capacity, nullptr, true, (string("cull_tasks_") + to_string(m_frame_resource_index)).c_str());
                BindFrameResource(m_frame_resource_index);
            }
            RHI_Buffer* tasks_buffer = frame.cull_tasks.get();
            tasks_buffer->ResetOffset();
            tasks_buffer->Update(&m_cull_tasks[0], tasks_buffer->GetStride() * m_cull_task_count);
        }
        SP_PROFILE_CPU_END();
    }

    void Renderer::TickLogClusterOverflowRateLimited()
    {
        // rate limit, a constantly overflowing scene must not spam the log
        static double next_overflow_log_time = 0.0;
        const uint32_t overflow_count        = GetClusterOverflowCount();
        const double now                     = Timer::GetTimeSec();
        if (overflow_count > 0 && now >= next_overflow_log_time)
        {
            SP_LOG_WARNING("Clustered lighting: %u clusters exceeded the %u light cap last frame, lights were dropped", overflow_count, static_cast<uint32_t>(CLUSTER_MAX_LIGHTS));
            next_overflow_log_time = now + 5.0;
        }
    }

    const RHI_Viewport& Renderer::GetViewport()
    {
        return m_viewport;
    }

    void Renderer::SetViewport(float width, float height)
    {
        SP_ASSERT_MSG(width  != 0, "Width can't be zero");
        SP_ASSERT_MSG(height != 0, "Height can't be zero");

        if (m_viewport.width != width || m_viewport.height != height)
        {
            m_viewport.width              = width;
            m_viewport.height             = height;
            primary_view.dirty_orthographic_projection = true;
            preview_view.dirty_orthographic_projection = true;
        }
    }

    bool Renderer::RequestSecondaryView(
        Entity* camera_entity,
        Entity* render_root,
        const uint32_t width,
        const uint32_t height,
        const Renderer_SecondaryViewMode mode,
        const Renderer_SecondaryViewBackdrop backdrop
    )
    {
        if (
            !camera_entity ||
            !render_root ||
            !camera_entity->GetComponent<Camera>() ||
            width == 0 ||
            height == 0
        )
        {
            return false;
        }
        secondary_camera_request = camera_entity;
        secondary_render_root_request = render_root;
        secondary_view_width_request = width;
        secondary_view_height_request = height;
        secondary_view_mode_request = mode;
        secondary_view_backdrop_request = backdrop;
        secondary_view_request_generation++;
        secondary_view_ready = false;
        return true;
    }

    RHI_Texture* Renderer::GetSecondaryViewOutput()
    {
        return secondary_view_output.get();
    }

    bool Renderer::IsSecondaryViewReady()
    {
        return secondary_view_ready;
    }

    bool Renderer::IsSecondaryViewActive()
    {
        return secondary_render_root_active != nullptr;
    }

    bool Renderer::IsRestirActive()
    {
        return (view().frame.options & (1u << 3)) != 0;
    }

    bool Renderer::WantsSsao()
    {
        // Split RC diffuse owns contact visibility. Reflections alone do not.
        return cvar_ssao.GetValueAs<bool>() && !(cvar_ray_traced_gi.GetValue() == 2.0f && WantsSplitRc());
    }

    bool Renderer::IsRayTracedGiActive()
    {
        return (view().frame.options & (1u << 4)) != 0;
    }

    bool Renderer::IsRayTracedReflectionsActive()
    {
        return RHI_Device::Caps().ray_tracing && (view().frame.options & (1u << 0)) != 0;
    }

    bool Renderer::IsRayTracedShadowsActive()
    {
        // Rendering invariant: ray-traced shadows and raster shadow maps are
        // mutually exclusive per view. Do not add a near-cascade, foliage or
        // quality fallback alongside RT. Fix missing RT features in the RT
        // path; a hybrid mode requires explicit user approval.
        // Either group selects the RT path for this view. The uploaded flags select individual casters.
        return (view().frame.options & frame_option::rt_shadows) != 0;
    }

    bool Renderer::IsSecondaryScreenshotPending()
    {
        lock_guard<mutex> lock(screenshot_mutex);
        return secondary_capture.pending || secondary_capture.ready;
    }

    void Renderer::InvalidateSecondaryView()
    {
        secondary_camera_request = nullptr;
        secondary_render_root_request = nullptr;
        secondary_view_ready = false;
        preview_view.exposure = {};
        preview_view.taau_reset_history = true;
        secondary_view_request_generation++;

        lock_guard<mutex> lock(screenshot_mutex);
        // one already read back is being saved from its own staging copy, only a pending one is dropped
        if (secondary_capture.pending)
        {
            secondary_capture = {};
        }
    }

    uint64_t Renderer::GetSecondaryViewGeneration()
    {
        return secondary_view_ready_generation;
    }

    uint64_t Renderer::GetSecondaryViewRequestGeneration()
    {
        return secondary_view_request_generation;
    }

    Renderer_SecondaryViewMode
    Renderer::GetSecondaryViewMode()
    {
        return secondary_render_root_active
            ? secondary_view_mode_active
            : Renderer_SecondaryViewMode::Solid;
    }

    void Renderer::Pass_PreviewStudio(
        RHI_Texture* tex_out
    )
    {
        const bool non_solid =
            secondary_view_mode_active !=
            Renderer_SecondaryViewMode::Solid;
        const bool replace_sky =
            secondary_view_backdrop_active !=
            Renderer_SecondaryViewBackdrop::Sky;
        const bool recolour_wires = non_solid;

        RHI_Shader* shader_c =
            GetShader(Renderer_Shader::preview_studio_c);
        if (
            !tex_out ||
            !shader_c ||
            !shader_c->IsCompiled() ||
            (!replace_sky && !recolour_wires)
        )
        {
            return;
        }

        // display referred values, this runs after tonemapping and gamma
        Vector3 tint = Vector3(0.055f, 0.058f, 0.066f);
        switch (secondary_view_backdrop_active)
        {
            case Renderer_SecondaryViewBackdrop::Slate:
                tint = Vector3(0.22f, 0.23f, 0.25f);
                break;
            case Renderer_SecondaryViewBackdrop::Paper:
                tint = Vector3(0.86f, 0.86f, 0.88f);
                break;
            default:
                break;
        }

        // a bright backdrop needs dark wires, a dark one needs bright wires, the sky counts as
        // bright since it usually is and a dark wire is the safer read against it
        const bool wires_on_light =
            !replace_sky ||
            secondary_view_backdrop_active ==
            Renderer_SecondaryViewBackdrop::Paper;
        const float wire_mode =
            recolour_wires
                ? (wires_on_light ? 2.0f : 1.0f)
                : 0.0f;

        RenderPass pass("preview_studio", shader_c);
        pass.CommonTextures();
        pass.Bind(Renderer_BindingsUav::tex, tex_out);
        pass.Set(pass_preview_studio::backdrop_tint, tint);
        pass.Set(pass_preview_studio::replace_sky, replace_sky);
        pass.Set(pass_preview_studio::wire_mode, wire_mode);
        pass.Dispatch(tex_out);
    }

    const Vector2& Renderer::GetResolutionRender()
    {
        return m_resolution_render;
    }

    const Vector2& Renderer::GetResolutionRenderRequested()
    {
        return uncapped_render_resolution ? *uncapped_render_resolution : m_resolution_render;
    }

    bool Renderer::SetResolution(math::Vector2& current, uint32_t width, uint32_t height, bool recreate_resources,
                                 bool create_render, bool create_output, const char* label)
    {
        if (!RHI_Device::IsValidResolution(width, height))
        {
            SP_LOG_WARNING("%dx%d is an invalid resolution", width, height);
            return false;
        }

        if (current.x == width && current.y == height)
        {
            return false;
        }

        // The previous frame must finish using both the old dimensions and
        // the matching targets before either is changed.
        if (recreate_resources)
        {
            RenderThread::WaitForIdle();
            if (m_frame_num > 0)
                RHI_Device::QueueWaitAll(true);
        }

        current.x = static_cast<float>(width);
        current.y = static_cast<float>(height);

        if (recreate_resources)
        {
            // New textures start with their own initial layouts. Fixed-size
            // LUTs, noise, exposure and any unchanged output targets keep
            // their contents and their tracked GPU layouts across a resize.
            CreateRenderTargets(create_render, create_output, true);
            m_pass_state.ResetResolutionHistory();
            m_taau_reset_history = true;
            RHI_VendorTechnology::ResetHistory();
            CreateSamplers();
        }

        SP_LOG_INFO("%s resolution has been set to %dx%d", label, width, height);
        return true;
    }

    void Renderer::SetResolutionRender(uint32_t width, uint32_t height, bool recreate_resources /*= true*/)
    {
        uncapped_render_resolution.reset();
        SetResolution(m_resolution_render, width, height, recreate_resources, true, false, "Render");
    }

    const Vector2& Renderer::GetResolutionOutput()
    {
        return m_resolution_output;
    }

    void Renderer::SetResolutionOutput(uint32_t width, uint32_t height, bool recreate_resources /*= true*/)
    {
        if (SetResolution(m_resolution_output, width, height, recreate_resources, false, true, "Output"))
        {
            if (!cvar_resolution_output_match_viewport.GetValueAs<bool>())
            {
                Display::RegisterDisplayMode(width, height, Timer::GetFpsLimit(), Display::GetId());
            }
        }
    }

    float Renderer::GetResolutionScale()
    {
        // the secondary targets are created at the size the preview is shown at and upscale linearly
        if (secondary_render_root_active)
        {
            return 1.0f;
        }

        // stereo bakes r.resolution_scale into the eye targets and always resolves with taau, so no subrect
        if (IsStereoView())
        {
            return 1.0f;
        }

        // Simulation may change the scale while this frame is being recorded.
        // Use the same subrect as its frame constants and upscaler dispatch.
        if (RenderThread::IsRenderThread())
        {
            return Renderer::view().frame.resolution_scale;
        }

        // Keep the user's scale but respect the active upscaler's minimum input size.
        const auto method = cvar_antialiasing_upsampling.GetValueAs<Renderer_AntiAliasing_Upsampling>();
        const float scale_min = RHI_VendorTechnology::Upscaler_GetResolutionScaleMin(method, m_resolution_render, m_resolution_output);
        return sanitize_resolution_scale(max(cvar_resolution_scale.GetValue(), scale_min));
    }

    uint32_t Renderer::GetScaledDimension(uint32_t dimension, float scale /*= -1.0f*/)
    {
        scale = scale < 0.0f ? GetResolutionScale() : sanitize_resolution_scale(scale);
        return max(static_cast<uint32_t>(static_cast<float>(dimension) * scale), 1u);
    }

    void Renderer::RecreateRenderTargets()
    {
        if (Renderer::view().frame.frame > 1)
        {
            bool flush = true;
            RHI_Device::QueueWaitAll(flush);
        }

        CreateRenderTargets(true, true, true);
        m_pass_state.ResetResolutionHistory();
        CreateSamplers();
    }

    void Renderer::ResetTaauHistory()
    {
        m_taau_reset_history = true;
    }

    void Renderer::UpdateFrameCb_CameraAndProjectionHistory()
    {
        if (Camera* camera = Renderer::GetViewCamera())
        {
            if (view().near_plane != camera->GetNearPlane() || view().far_plane != camera->GetFarPlane())
            {
                view().near_plane                    = camera->GetNearPlane();
                view().far_plane                     = camera->GetFarPlane();
                view().dirty_orthographic_projection = true;
            }

            Renderer::view().frame.view_previous       = Renderer::view().frame.view;
            Renderer::view().frame.view                = camera->GetViewMatrix();
            Renderer::view().frame.view_inverted       = Matrix::Invert(Renderer::view().frame.view);
            Renderer::view().frame.projection_previous = Renderer::view().frame.projection;
            Renderer::view().frame.projection          = camera->GetProjectionMatrix();
            Renderer::view().frame.projection_inverted = Matrix::Invert(Renderer::view().frame.projection);
        }

        if (view().dirty_orthographic_projection)
        {
            // ortho near is 0 to avoid NaN in the [3,2] element
            Matrix projection_ortho                     = Matrix::CreateOrthographicLH(m_viewport.width, m_viewport.height, 0.0f, view().far_plane);
            Renderer::view().frame.view_projection_orthographic = Matrix::CreateLookAtLH(Vector3(0, 0, -view().near_plane), Vector3::Forward, Vector3::Up) * projection_ortho;
            view().dirty_orthographic_projection               = false;
        }
    }

    void Renderer::UpdateFrameCb_ProjectionJitter()
    {
        const Renderer_AntiAliasing_Upsampling upsampling_mode = cvar_antialiasing_upsampling.GetValueAs<Renderer_AntiAliasing_Upsampling>();

        // stereo overwrites the projection with unjittered per eye matrices, keep the advertised jitter at zero
        // so shaders do not unjitter velocities and uvs with an offset that was never applied
        if (IsStereoView() || IsPathTracingActive())
        {
            Renderer::view().jitter_offset = Vector2::Zero;
            return;
        }

        // a secondary view resolves without a temporal upscaler, a sub pixel offset that
        // nothing resolves away would just shift the preview off centre
        if (secondary_render_root_active)
        {
            Renderer::view().jitter_offset = Vector2::Zero;
            return;
        }

        auto& jitter = Renderer::view().jitter_offset;
        if (upsampling_mode != Renderer_AntiAliasing_Upsampling::AA_Taau_Upscale_Taau && !RHI_VendorTechnology::IsVendorUpscaler(upsampling_mode))
        {
            jitter = Vector2::Zero;
            return;
        }

        if (!RHI_VendorTechnology::Upscaler_GenerateJitterSample(upsampling_mode, jitter))
        {
            // Use Halton-2,3 when the upscaler does not provide its own sequence.
            auto halton = [](uint32_t index, uint32_t base) -> float
            {
                float result = 0.0f;
                float bk     = 1.0f;
                while (index > 0)
                {
                    bk     /= static_cast<float>(base);
                    result += static_cast<float>(index % base) * bk;
                    index  /= base;
                }
                return result;
            };

            static const uint32_t phase_count = 16;
            static uint32_t phase_index       = 0;
            phase_index                       = (phase_index + 1) % phase_count;

            const float jx = halton(phase_index + 1, 2) - 0.5f;
            const float jy = halton(phase_index + 1, 3) - 0.5f;

            // jitter sized to active render area, m_resolution_render * scale, not the full target, sub pixel coverage shrinks otherwise
            const float scale    = GetResolutionScale();
            const float render_w = static_cast<float>(GetScaledDimension(static_cast<uint32_t>(m_resolution_render.x), scale));
            const float render_h = static_cast<float>(GetScaledDimension(static_cast<uint32_t>(m_resolution_render.y), scale));
            jitter.x = 2.0f * jx / render_w;
            jitter.y = -2.0f * jy / render_h;
        }
        Renderer::view().frame.projection *= Matrix::CreateTranslation(Vector3(jitter.x, jitter.y, 0.0f));
    }

    void Renderer::UpdateFrameCb_ViewProjectionAndCameraFields()
    {
        Renderer::view().frame.view_projection_previous = Renderer::view().frame.view_projection;
        Renderer::view().frame.view_projection          = Renderer::view().frame.view * Renderer::view().frame.projection;
        Renderer::view().frame.view_projection_inverted = Matrix::Invert(Renderer::view().frame.projection) * Renderer::view().frame.view_inverted;

        // the camera view translates by -camera_position, so relative to it only the rotation is left
        Matrix view_rotation = Renderer::view().frame.view;
        view_rotation.m30    = 0.0f;
        view_rotation.m31    = 0.0f;
        view_rotation.m32    = 0.0f;
        Renderer::view().frame.view_projection_previous_relative = Renderer::view().frame.view_projection_relative;
        Renderer::view().frame.view_projection_relative          = view_rotation * Renderer::view().frame.projection;

        if (Camera* camera = Renderer::GetViewCamera())
        {
            Renderer::view().frame.view_projection_previous_unjittered = Renderer::view().frame.view_projection_unjittered;
            Renderer::view().frame.view_projection_unjittered          = Renderer::view().frame.view * camera->GetProjectionMatrix();
            Renderer::view().frame.camera_near                         = camera->GetNearPlane();
            Renderer::view().frame.camera_far                          = camera->GetFarPlane();
            Renderer::view().frame.camera_position_previous            = Renderer::view().frame.camera_position;
            Renderer::view().frame.camera_position                     = camera->GetEntity()->GetPosition();
            Renderer::view().frame.camera_forward                      = camera->GetEntity()->GetForward();
            Renderer::view().frame.camera_right                        = camera->GetEntity()->GetRight();
            Renderer::view().frame.camera_fov                          = camera->GetFovHorizontalRad();
            Renderer::view().frame.camera_aperture                     = camera->GetAperture();
            Renderer::view().frame.camera_last_movement_time           = (Renderer::view().frame.camera_position - Renderer::view().frame.camera_position_previous).LengthSquared() != 0.0f
                ? static_cast<float>(Timer::GetTimeSec()) : Renderer::view().frame.camera_last_movement_time;
        }
    }

    void Renderer::UpdateFrameCb_ScalarFields()
    {
        Renderer::view().frame.resolution_output     = m_resolution_output;
        Renderer::view().frame.resolution_render     = m_resolution_render;
        Renderer::view().frame.taa_jitter_previous   = Renderer::view().frame.taa_jitter_current;
        Renderer::view().frame.taa_jitter_current    = Renderer::view().jitter_offset;
        Renderer::view().frame.time                  = static_cast<decltype(Renderer::view().frame.time)>(Timer::GetSimTimeSec());
        Renderer::view().frame.delta_time            = static_cast<float>(Timer::GetDeltaTimeSec());
        Renderer::view().frame.delta_time_real       = static_cast<float>(Timer::GetDeltaTimeRealSec());
        Renderer::view().frame.frame                 = ++view().temporal_frame;
        Renderer::view().frame.resolution_scale_previous = Renderer::view().frame.resolution_scale;
        Renderer::view().frame.resolution_scale      = GetResolutionScale();
        Renderer::view().frame.restir_pt_scale       = cvar_restir_pt_scale.GetValue();
        update_display_constants(Renderer::view().frame);

        // the whole hdr encode hangs off these three, log them once per change so a washed out image can be told
        // apart from a wrong nits level without a gpu capture
        {
            static float logged_mode       = -1.0f;
            static float logged_max_nits   = -1.0f;
            static float logged_white_nits = -1.0f;
            if (Renderer::view().frame.hdr_enabled        != logged_mode      ||
                Renderer::view().frame.hdr_max_nits       != logged_max_nits  ||
                Renderer::view().frame.hdr_sdr_white_nits != logged_white_nits)
            {
                logged_mode       = Renderer::view().frame.hdr_enabled;
                logged_max_nits   = Renderer::view().frame.hdr_max_nits;
                logged_white_nits = Renderer::view().frame.hdr_sdr_white_nits;
                SP_LOG_INFO(
                    "hdr encode: mode %.0f (0 sdr, 1 pq, 2 scrgb), max %.0f nits, sdr white %.0f nits, tonemapper %.0f",
                    logged_mode,
                    logged_max_nits,
                    logged_white_nits,
                    cvar_tonemapping.GetValue()
                );
            }
        }

        Renderer::view().frame.gamma              = cvar_gamma.GetValue();
        Camera* camera                    = Renderer::GetViewCamera();
        Renderer::view().frame.camera_exposure    =
            camera ?
            camera->GetExposure() :
            1.0f;
        bool camera_uses_auto_exposure =
            camera &&
            camera->GetExposureMode() == CameraExposureMode::automatic;
        Renderer::view().frame.camera_exposure_mode =
            camera_uses_auto_exposure ?
            1.0f :
            0.0f;
        Renderer::view().frame.restir_pt_light_count = static_cast<float>(m_count_active_lights);
        Renderer::view().frame.wind                  = World::GetWind();
        Renderer::view().frame.puddliness            = Weather::GetPuddliness();
        Renderer::view().frame.weather               = Vector4(Weather::GetRain(), Weather::GetWetness(), World::GetPuddliness(), Weather::GetRainPuddliness());
        {
            const Vector2 occlusion_min = Weather::GetOcclusionMin();
            const uint32_t slice        = m_frame_resource_index * Weather::occlusion_resolution * Weather::occlusion_resolution;
            Renderer::view().frame.rain_occlusion = Vector4(occlusion_min.x, occlusion_min.y, Weather::occlusion_cell_size, static_cast<float>(slice));

            Renderer::view().frame.rain_vehicle = Vector4(GetSurfaceWater().wetness, 0.0f, 0.0f, 0.0f);
            for (uint32_t plane = 0; plane < 3; plane++)
            {
                Renderer::view().frame.rain_vehicle_axis[plane] = Vector4(GetSurfaceWater().axes[plane], 0.0f);
            }

            Entity* car           = World::GetEntityById(Renderer::GetSurfaceWater().entity_id);
            // The draw may precede the first successful clear during shader compilation.
            const auto& atlas = m_pass_state.surface_water;
            const bool car_water = car && Renderer::GetSurfaceWater().active && !secondary_render_root_active &&
                atlas.initialized && atlas.version == Renderer::GetSurfaceWater().version;
            Renderer::view().frame.rain_car_origin = Vector4(car ? car->GetPosition() : Vector3::Zero, Renderer::GetSurfaceWater().clock);
            Renderer::view().frame.rain_car_box    = Vector4(Renderer::GetSurfaceWater().box_min, Renderer::GetSurfaceWater().texel_size);
            Renderer::view().frame.rain_car_atlas  = Vector4(
                static_cast<float>(Renderer::GetSurfaceWater().width),
                static_cast<float>(Renderer::GetSurfaceWater().height),
                0.0f,
                car_water ? 1.0f : 0.0f
            );
            // Pack the temporary wash film into the spare channels of the car's water and dirt.
            const Vector4& wash = Renderer::GetSurfaceWater().wash_film;
            Renderer::view().frame.rain_car_micro = Vector4(Renderer::GetSurfaceWater().micro_life, Renderer::GetSurfaceWater().residue_mass, wash.z, wash.w);
            for (uint32_t face = 0; face < 6; face++)
            {
                Renderer::view().frame.rain_car_faces[face] = Renderer::GetSurfaceWater().faces[face];
            }
            // the targets are rebuilt in the car rain pass, until then they are placeholders the atlas coordinates would read far outside of
            bool car_dirt = car_water && Renderer::GetSurfaceWater().dirt_active;
            for (Renderer_RenderTarget target : { Renderer_RenderTarget::car_dirt_color, Renderer_RenderTarget::car_dirt_state, Renderer_RenderTarget::car_dirt_wear })
            {
                RHI_Texture* texture = GetRenderTarget(target);
                car_dirt             = car_dirt && texture && texture->GetWidth() == Renderer::GetSurfaceWater().width && texture->GetHeight() == Renderer::GetSurfaceWater().height;
            }
            Renderer::view().frame.car_dirt = Vector4(Renderer::GetSurfaceWater().dirt_clock, car_dirt ? 1.0f : 0.0f, wash.x, wash.y);

            const LensWater& lens   = Renderer::GetLensWater();
            const bool lens_visible = cvar_lens_rain.GetValue() > 0.0f && !secondary_render_root_active && !IsStereoView();
            Renderer::view().frame.lens_rain  = lens_visible ? lens.rain : Vector4::Zero;
            Renderer::view().frame.lens_air   = lens.air;
            Renderer::view().frame.lens_force = lens.force;
            Renderer::view().frame.lens_spawn = lens.spawn;
        }
        Renderer::view().frame.cloud_coverage        = Environment::GetCloudCoverageEffective();
        Renderer::view().frame.cloud_seed_offset     = World::GetCloudSeedOffset();
        {
            // match the directional light's day cycle source so stars lock to the same clock as the sun
            const bool use_real_world_time = World::GetDirectionalLight() && World::GetDirectionalLight()->GetFlag(LightFlags::RealTimeCycle);
            Renderer::view().frame.time_of_day = World::GetTimeOfDay(use_real_world_time);
            const auto& environment = World::GetEnvironment();
            Renderer::view().frame.celestial_moon = Vector4(environment.moon, environment.moon_fraction);
            Renderer::view().frame.celestial_sun = Vector4(environment.sun, environment.moon_radius);
            Renderer::view().frame.equatorial_x = Vector4(environment.equatorial_x, environment.sun_radius);
            Renderer::view().frame.equatorial_y = Vector4(environment.equatorial_y, 0);
            Renderer::view().frame.equatorial_z = Vector4(environment.equatorial_z, 0);
        }

        // fft ocean, geometry samples these to displace and shade the water surface, a preview subtree
        // sits at the origin where the sea would otherwise cut it with a waterline and underwater fog
        const Water* water = secondary_render_root_active ? nullptr : m_pass_state.ocean;
        if (water)
        {
            const float* lengths                    = water->GetCascadeLengths();
            Renderer::view().frame.ocean_cascade_length     = Vector4(lengths[0], lengths[1], lengths[2], lengths[3]);
            Renderer::view().frame.ocean_sea_level          = water->GetSeaLevel();
            Renderer::view().frame.ocean_choppiness         = water->GetChoppiness();
            Renderer::view().frame.ocean_displacement_scale = water->GetDisplacementScale();
            Renderer::view().frame.ocean_normal_strength    = water->GetNormalStrength();
            Renderer::view().frame.ocean_cascade_count      = water->GetCascadeCount();
            Renderer::view().frame.ocean_enabled            = 1.0f;
            Renderer::view().frame.ocean_turbidity          = water->GetTurbidity();
            Renderer::view().frame.ocean_caustics_intensity = water->GetCausticsIntensity();
            Renderer::view().frame.ocean_shore_mapping      = ocean_shore::get_mapping();
            Renderer::view().frame.ocean_shore_wave         = ocean_shore::get_wave();
            Renderer::view().frame.ocean_shore_swell        = ocean_shore::get_swell();
        }
        else
        {
            Renderer::view().frame.ocean_enabled    = 0.0f;
            Renderer::view().frame.ocean_shore_wave = Vector4::Zero;
            // a pool in a world without a sea still gets its waves from the same spectrum
            const float* lengths                            = Water::cascade_length_default;
            Renderer::view().frame.ocean_cascade_length     = Vector4(lengths[0], lengths[1], lengths[2], lengths[3]);
            Renderer::view().frame.ocean_cascade_count      = Water::cascade_max;
        }
        Renderer::view().frame.water_body.z = HasWater() && m_pass_state.ocean_displacement_produced ? 1.0f : 0.0f;

        Renderer::view().frame.terrain_height_mapping = Vector4::Zero;
        Renderer::view().frame.terrain_height_y       = 0.0f;
        Renderer::view().frame.terrain_height_enabled = 0.0f;
        Renderer::view().frame.terrain_maps_enabled   = 0.0f;
        if (m_pass_state.terrain_enabled && m_pass_state.terrain.height_map)
        {
            RHI_Texture* height = m_pass_state.terrain.height_map;
            if (height->GetRhiResource() &&
                height->GetResourceState() == ResourceState::PreparedForGpu)
            {
                Vector4 mapping = m_pass_state.terrain.world_mapping;
                float y         = 0.0f;
                if (Terrain* terrain = Terrain::FindActive())
                {
                    if (Entity* entity = terrain->GetEntity())
                    {
                        const Vector3 translation = entity->GetMatrix().GetTranslation();
                        mapping.x += translation.x;
                        mapping.y += translation.z;
                        y          = translation.y;
                    }
                }

                Renderer::view().frame.terrain_height_mapping = mapping;
                Renderer::view().frame.terrain_height_y       = y;
                Renderer::view().frame.terrain_height_enabled = 1.0f;
            }
        }

        Renderer::view().frame.terrain_detail_subdivisions = IsTerrainDetailReady() ? static_cast<float>(m_pass_state.terrain.detail_subdivisions) : 0.0f;

        // ground blending, the bindless slot is handed out by TickUploadMaterials which runs before
        // this, so the index is the one this frame's draws will sample
        Renderer::view().frame.terrain_blend_height   = 0.0f;
        Renderer::view().frame.terrain_blend_material = 0;
        Renderer::view().frame.terrain_blend_tiling   = 0.0f;
        if (Renderer::view().frame.terrain_height_enabled > 0.5f && m_pass_state.terrain.surface)
        {
            Renderer::view().frame.terrain_blend_height   = m_pass_state.terrain.blend_height;
            Renderer::view().frame.terrain_blend_material = m_pass_state.terrain.surface->GetIndex();
            Renderer::view().frame.terrain_blend_tiling   = m_pass_state.terrain.surface->GetProperty(MaterialProperty::TextureTilingX);
        }

        if (m_pass_state.terrain_enabled &&
            m_pass_state.terrain.map_a &&
            m_pass_state.terrain.map_b &&
            m_pass_state.terrain.map_a->GetResourceState() == ResourceState::PreparedForGpu &&
            m_pass_state.terrain.map_b->GetResourceState() == ResourceState::PreparedForGpu)
        {
            Renderer::view().frame.terrain_maps_enabled = 1.0f;
        }

        // the carpet is only drawn on the terrain surface, so it needs the heightfield mapping as well
        const PassState::GrassFar& grass_far = m_pass_state.grass_far;
        const bool grass_far_ready =
            Renderer::view().frame.terrain_height_enabled > 0.5f &&
            grass_far.prop_mask &&
            grass_far.prop_mask->GetResourceState() == ResourceState::PreparedForGpu;
        Renderer::view().frame.grass_dryness   = clamp(cvar_grass_dryness.GetValue(), 0.0f, 1.0f);
        Renderer::view().frame.grass_far_tint  = grass_far_ready ? grass_far.tint : Vector4::Zero;
        Renderer::view().frame.grass_far_fade  = grass_far.fade;
        Renderer::view().frame.grass_far_gate  = grass_far.gate;
        Renderer::view().frame.grass_far_patch = grass_far.patch;
    }

    void Renderer::UpdateFrameCb_ClusterLighting()
    {
        // log(z) slicing with the camera near/far, near clamped to avoid log(0), z scale collapses when near equals far
        const float cluster_near = std::max(view().near_plane, 1e-3f);
        const float cluster_far  = std::max(view().far_plane, cluster_near + 1e-3f);
        const float log_range    = std::log(cluster_far / cluster_near);
        const float z_scale      = log_range > 1e-6f ? static_cast<float>(CLUSTER_COUNT_Z) / log_range : 0.0f;
        const float z_bias       = -std::log(cluster_near) * z_scale;

        Renderer::view().frame.cluster_count_x        = CLUSTER_COUNT_X;
        Renderer::view().frame.cluster_count_y        = CLUSTER_COUNT_Y;
        Renderer::view().frame.cluster_count_z        = CLUSTER_COUNT_Z;
        Renderer::view().frame.cluster_light_count    = m_count_active_lights;
        Renderer::view().frame.cluster_z_scale        = z_scale;
        Renderer::view().frame.cluster_z_bias         = z_bias;
        Renderer::view().frame.volumetric_light_count = m_volumetric_light_count;
        Renderer::view().frame.geometry_error_pixels  = max(0.1f, geometry_error_pixels.GetValue());
    }

    void Renderer::UpdateFrameCb_ShadowBits()
    {
        // Resolve ownership before collecting raster casters or uploading light masks. Waiting
        // for the rest of the frame constants would use last frame's atlas on a live switch.
        Cb_Frame& frame           = view().frame;
        const uint32_t previous   = frame.options & frame_option::rt_shadows;
        const bool tlas_available = !secondary_render_root_active && RHI_Device::Caps().ray_tracing && GetTopLevelAccelerationStructure();
        const bool restir         = tlas_available && cvar_restir_pt.GetValueAs<bool>() && IsShaderGroupReady(ShaderGroup::Restir) && !IsStereoView() && !IsPathTracingActive();
        const bool deferred       = tlas_available && !restir && !IsPathTracingActive();
        if (!secondary_render_root_active && restir != IsRestirActive())
        {
            m_pass_state.restir.history_invalid = true;
        }

        const bool path_local = (restir || IsPathTracingActive()) && cvar_ray_traced_local_shadows.GetValueAs<bool>();
        if (restir && path_local != ((frame.options & frame_option::path_local_shadows) != 0))
        {
            m_pass_state.restir.history_invalid = true;
        }
        frame.set_bit(path_local, frame_option::path_local_shadows);
        frame.set_bit(restir, 1u << 3);
        frame.set_bit(deferred && cvar_ray_traced_sun_shadows.GetValueAs<bool>(), frame_option::rt_sun_shadows);
        frame.set_bit(deferred && cvar_ray_traced_local_shadows.GetValueAs<bool>(), frame_option::rt_local_shadows);
        if (!secondary_render_root_active && previous != (frame.options & frame_option::rt_shadows))
        {
            frame.radiance_cache_reset_frame = view().temporal_frame + 1;
            m_pass_state.rt_gi_history.Reset();
            m_pass_state.fog_history.Reset();
            m_pass_state.sun_history_id = 0;
        }
    }

    void Renderer::UpdateFrameCb_FeatureBits()
    {
        // bit positions are shader abi, must match common_resources.hlsl
        // a secondary view is absent from the tlas, so every ray traced feature is off for it
        const bool ray_tracing_allowed = !secondary_render_root_active;
        const bool tlas_available      = RHI_Device::Caps().ray_tracing && GetTopLevelAccelerationStructure() != nullptr && ray_tracing_allowed;

        // Initial preparation needs a TLAS before enabling tracing. Once one exists,
        // spawning geometry must not switch lighting modes for the entire scene.
        bool pending_blas = frame_is_loading;
        if (ray_tracing_allowed && RHI_Device::Caps().ray_tracing && (!frame_is_loading || tlas_available))
        {
            if (ray_tracing_prepared_at != Timer::GetTimeMs()) prepare_ray_tracing_renders();
            pending_blas = ray_tracing_pending_blas;
            if (!distant_shadow_renders.empty())
                RequestDistantShadowShaders();
        }

        // Background imports also set ProgressTracker::IsLoading(). Once a TLAS
        // exists, keep lighting ownership while those jobs run: disabling ReSTIR
        // briefly exposes raster/IBL lighting and invalidates all reservoirs on
        // both transitions. Resident AS updates continue without changing the estimator.
        // World teardown destroys the TLAS, so initial/replacement worlds still
        // wait for loading and the first resident BLAS set to finish.
        const bool ray_tracing_ready = ray_tracing_allowed &&
            (tlas_available || (!frame_is_loading && !pending_blas));
        const bool restir        = IsRestirActive();
        const bool ray_traced_gi = !restir && (cvar_ray_traced_gi.GetValue() == 1.0f) && tlas_available && ray_tracing_ready && !IsStereoView() && !IsPathTracingActive() && !secondary_render_root_active;
        if (!secondary_render_root_active && ray_traced_gi != IsRayTracedGiActive())
        {
            m_pass_state.rt_gi_history.Reset();
        }
        // without ray tracing the reflections are screen space only and wait for nothing
        const bool reflections_ready = RHI_Device::Caps().ray_tracing ? ray_tracing_ready : (!secondary_render_root_active && !IsStereoView() && !IsPathTracingActive());
        Renderer::view().frame.set_bit(!restir && (cvar_ray_traced_reflections.GetValue() == 1.0f) && reflections_ready, 1 << 0);
        Renderer::view().frame.set_bit(!restir && WantsSsao() && !IsStereoView(),                                   1 << 1);
        Renderer::view().frame.set_bit(ray_traced_gi, 1 << 4);
        Renderer::view().frame.set_bit(cvar_subsurface_scattering.GetValueAs<bool>(),                       1 << 5);
        Renderer::view().frame.set_bit(cvar_cloud_motion.GetValueAs<bool>(),                                 1 << 6);
        Renderer::view().frame.set_bit(WantsSplitRc() && tlas_available && !IsStereoView(),                   1 << 7);
    }

    void Renderer::UpdateFrameCb_StereoXr()
    {
        const uint32_t multiview_previous = Renderer::view().frame.is_multiview;
        if (IsStereoView())
        {
            Renderer::view().frame.view                     = Xr::GetViewMatrix(0);
            Renderer::view().frame.view_inverted            = Matrix::Invert(Renderer::view().frame.view);
            Renderer::view().frame.projection               = Xr::GetProjectionMatrix(0);
            Renderer::view().frame.projection_inverted      = Matrix::Invert(Renderer::view().frame.projection);
            Renderer::view().frame.view_projection          = Renderer::view().frame.view * Renderer::view().frame.projection;
            Renderer::view().frame.view_projection_inverted = Renderer::view().frame.projection_inverted * Renderer::view().frame.view_inverted;
            Renderer::view().frame.camera_position          = Renderer::view().frame.view_inverted.GetTranslation();

            // vr does not jitter the projection, jittered equals unjittered, replace mono fields so consumers see eye consistent data
            Renderer::view().frame.view_projection_previous_unjittered = Renderer::view().view_projection_previous_unjittered_left;
            Renderer::view().frame.view_projection_unjittered          = Renderer::view().frame.view_projection;

            Renderer::view().frame.view_right                                = Xr::GetViewMatrix(1);
            Renderer::view().frame.view_inverted_right                       = Matrix::Invert(Renderer::view().frame.view_right);
            Renderer::view().frame.projection_right                          = Xr::GetProjectionMatrix(1);
            Renderer::view().frame.projection_inverted_right                 = Matrix::Invert(Renderer::view().frame.projection_right);
            Renderer::view().frame.view_projection_right                     = Renderer::view().frame.view_right * Renderer::view().frame.projection_right;
            Renderer::view().frame.view_projection_inverted_right            = Renderer::view().frame.projection_inverted_right * Renderer::view().frame.view_inverted_right;
            Renderer::view().frame.view_projection_previous_right            = Renderer::view().view_projection_previous_right;
            Renderer::view().frame.view_projection_unjittered_right          = Renderer::view().frame.view_projection_right;
            Renderer::view().frame.view_projection_previous_unjittered_right = Renderer::view().view_projection_previous_right;
            Renderer::view().frame.camera_position_right                     = Renderer::view().frame.view_inverted_right.GetTranslation();
            Renderer::view().frame.is_multiview                              = 1;

            // record per-eye view projection so next frame's right-eye history exists, mono path tracks left eye via shared view_projection
            // eye views are not built around camera_position, fold it in with doubles so the km scale terms cancel exactly
            auto relative_to = [](const Matrix& m, const Vector3& origin) -> Matrix
            {
                Matrix result = m;
                result.m30 = static_cast<float>(static_cast<double>(origin.x) * m.m00 + static_cast<double>(origin.y) * m.m10 + static_cast<double>(origin.z) * m.m20 + m.m30);
                result.m31 = static_cast<float>(static_cast<double>(origin.x) * m.m01 + static_cast<double>(origin.y) * m.m11 + static_cast<double>(origin.z) * m.m21 + m.m31);
                result.m32 = static_cast<float>(static_cast<double>(origin.x) * m.m02 + static_cast<double>(origin.y) * m.m12 + static_cast<double>(origin.z) * m.m22 + m.m32);
                result.m33 = static_cast<float>(static_cast<double>(origin.x) * m.m03 + static_cast<double>(origin.y) * m.m13 + static_cast<double>(origin.z) * m.m23 + m.m33);
                return result;
            };
            Renderer::view().frame.view_projection_relative                = relative_to(Renderer::view().frame.view_projection, Renderer::view().frame.camera_position);
            Renderer::view().frame.view_projection_previous_relative       = relative_to(Renderer::view().frame.view_projection_previous_unjittered, Renderer::view().frame.camera_position_previous);
            Renderer::view().frame.view_projection_relative_right          = relative_to(Renderer::view().frame.view_projection_right, Renderer::view().frame.camera_position);
            Renderer::view().frame.view_projection_previous_relative_right = relative_to(Renderer::view().frame.view_projection_previous_right, Renderer::view().frame.camera_position_previous);

            Renderer::view().view_projection_previous_right           = Renderer::view().frame.view_projection_right;
            Renderer::view().view_projection_previous_unjittered_left = Renderer::view().frame.view_projection;
        }
        else
        {
            Renderer::view().frame.is_multiview                              = 0;
            Renderer::view().frame.view_projection_previous_right            = Matrix::Identity;
            Renderer::view().frame.view_projection_unjittered_right          = Matrix::Identity;
            Renderer::view().frame.view_projection_previous_unjittered_right = Matrix::Identity;
            Renderer::view().view_projection_previous_right                         = Matrix::Identity;
            Renderer::view().view_projection_previous_unjittered_left               = Matrix::Identity;
        }

        // entering or leaving stereo invalidates taau history, projection setup changes
        if (multiview_previous != Renderer::view().frame.is_multiview)
        {
            m_taau_reset_history = true;
        }
    }

    namespace
    {
        // An object known only by its poses: two poses give its turn modulo a full revolution, so the angular
        // speed carried over from the previous frame decides how many whole revolutions went by in between.
        struct PoseSpin
        {
            Vector3 axis          = Vector3::Zero;
            float angular_speed   = 0.0f; // rad/s about axis, signed
            uint64_t frame        = 0;
            uint32_t quiet_frames = 0;
            bool spinning         = false;
        };

        constexpr float spin_start_angle     = 0.1f;   // rad per frame, slower turns are drawn well by the linear blur
        constexpr float spin_stop_angle      = 0.025f; // a spinning object keeps spinning down to this, so it cannot flicker
        constexpr float spin_quiet_angle     = 0.02f;
        constexpr uint32_t spin_quiet_frames = 4;      // this many nearly still frames and the carried revolutions are dropped

        // the shortest rotation from previous to current, as an angle about a unit axis
        bool rotation_between(const Quaternion& previous, const Quaternion& current, Vector3& axis, float& angle)
        {
            const Quaternion delta = current * previous.Inverse();
            if (!delta.IsFinite())
                return false;

            axis = Vector3(delta.x, delta.y, delta.z) * (delta.w < 0.0f ? -1.0f : 1.0f);
            const float sin_half = axis.Length();
            if (sin_half < 1e-6f)
                return false;

            axis  = axis / sin_half;
            angle = 2.0f * atan2f(sin_half, fabsf(delta.w));
            return true;
        }
    }

    void Renderer::UpdateFrameCb_RadialBlurHubs()
    {
        // Split motion into the spin about a pivot and the travel of that pivot.
        struct SpinRecord
        {
            Vector3 pivot;
            Vector3 pivot_previous;
            Vector3 axis;
            float angle      = 0.0f; // radians this frame, whole revolutions included
            float radius     = 0.0f;
            float rim_radius = 0.0f; // inner metallic rim/spoke radius (excludes rubber tire)
            float half_width = 0.0f;
            bool tire        = false;
            uint32_t id      = 0;    // the motion id its pixels carry
            Vector4 bounds   = Vector4(0.0f, 0.0f, 1.0f, 1.0f);
            float coverage   = numeric_limits<float>::max();
        };
        static vector<SpinRecord> records;
        static unordered_map<uint64_t, PoseSpin> pose_spins;
        static unordered_map<uint32_t, uint32_t> record_of_id;
        static uint64_t frame = 0;
        records.clear();
        record_of_id.clear();
        frame++;
        // a photo of the paused game exposes the spin the wheels were paused with, nothing else turns
        const bool photo = GetPhotoMotion().mode >= PhotoMotion::Mode::Wheels && !Engine::IsPlayingUnpaused();
        if (!Engine::IsPlayingUnpaused() && !photo)
        {
            Renderer::view().frame.radial_blur_bounds    = Vector4(1.0f, 1.0f, 0.0f, 0.0f);
            Renderer::view().frame.radial_blur_hub_count = 0.0f;
            return;
        }
        const float dt = photo ? PhotoMotion::frame_time : Renderer::view().frame.delta_time;

        // The cylinder a part sweeps. The face centers of its mesh box lie on its rim and on its axis
        // whatever the spin, unlike the corners or a world box.
        auto is_rubber_part = [](Render* render) -> bool
        {
            auto has_rubber_tag = [](const string& name) -> bool
            {
                string lower = name;
                for (char& c : lower)
                {
                    c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                }
                return lower.find("rubber") != string::npos || lower.find("sidewall") != string::npos || lower.find("tire") != string::npos || lower.find("tyre") != string::npos;
            };
            if (Material* material = render->GetMaterial())
            {
                if (has_rubber_tag(material->GetObjectName()))
                {
                    return true;
                }
            }
            return render->GetEntity() && has_rubber_tag(render->GetEntity()->GetObjectName());
        };
        auto grow_cylinder = [&](Render* render, SpinRecord& record)
        {
            // A bound disc has a known sweep. Mesh bounds can include the column
            // or other geometry behind the rim that should not widen its face.
            const Vector2& disc = render->GetMotionBlurDisc();
            if (!record.tire && disc.x > 0.0f)
            {
                record.radius = disc.x;
                record.half_width = disc.y;
                return;
            }

            const BoundingBox& box = render->GetBoundingBoxMesh();
            if (box.IsInfinite())
                return;

            const Matrix& transform = render->GetEntity()->GetMatrix();
            const Vector3 center    = box.GetCenter();
            const Vector3 extents   = box.GetExtents();
            float part_radius       = 0.0f;
            float part_half_width   = 0.0f;
            for (uint32_t face = 0; face < 6; face++)
            {
                const uint32_t axis    = face / 2;
                const float sign       = (face & 1) ? -1.0f : 1.0f;
                const Vector3 offset   = Vector3(axis == 0 ? extents.x * sign : 0.0f, axis == 1 ? extents.y * sign : 0.0f, axis == 2 ? extents.z * sign : 0.0f);
                const Vector3 to_face  = transform * (center + offset) - record.pivot;
                const float along      = to_face.Dot(record.axis);
                part_radius            = max(part_radius, (to_face - record.axis * along).Length());
                part_half_width        = max(part_half_width, fabsf(along));
            }
            record.radius     = max(record.radius, part_radius);
            record.half_width = max(record.half_width, part_half_width);
            if (!is_rubber_part(render))
            {
                record.rim_radius = max(record.rim_radius, part_radius);
            }
        };

        // the spin of an untagged object this frame, false while it turns too slowly to need it
        auto spin_from_poses = [&](uint64_t id, const Matrix& previous, const Matrix& current, Vector3& axis, float& angle)
        {
            PoseSpin& spin        = pose_spins[id];
            const bool continuous = spin.frame + 1 == frame;
            if (!continuous)
            {
                spin = PoseSpin();
            }
            spin.frame = frame;

            if (!rotation_between(previous.GetRotation(), current.GetRotation(), axis, angle))
            {
                axis  = spin.axis;
                angle = 0.0f;
            }
            // the same turn read about the opposite axis
            if (continuous && axis.Dot(spin.axis) < 0.0f)
            {
                axis  = -axis;
                angle = -angle;
            }

            spin.quiet_frames = fabsf(angle) < spin_quiet_angle ? spin.quiet_frames + 1 : 0;
            if (dt > 0.0f)
            {
                if (continuous && spin.quiet_frames < spin_quiet_frames)
                {
                    angle += math::pi_2 * roundf((spin.angular_speed * dt - angle) / math::pi_2);
                }
                spin.angular_speed = angle / dt;
            }
            spin.axis     = axis;
            spin.spinning = fabsf(angle) >= (spin.spinning ? spin_stop_angle : spin_start_angle);

            if (angle < 0.0f)
            {
                axis  = -axis;
                angle = -angle;
            }
            return spin.spinning && axis.LengthSquared() > 0.5f;
        };

        for (Render* render : frame_radial_blur_candidates)
        {
            const uint32_t id = render->GetMotionBlurId();
            if (!id || render->HasInstancing() || !render->IsVisible())
                continue;
            if (photo && !render->HasMotionBlurAngularVelocity())
                continue;
            Entity* entity = render->GetEntity();
            const uint64_t group = render->GetMotionBlurGroup();

            // Static ungrouped meshes return the same matrix reference for current and previous;
            // skip them in one pointer check before touching the hash table or comparing 16 floats.
            if (!group && &entity->GetMatrix() == &entity->GetMatrixPrevious())
                continue;

            // the parts of a wheel share one id and one record, each widens the cylinder
            if (auto known = record_of_id.find(id); known != record_of_id.end())
            {
                grow_cylinder(render, records[known->second]);
                continue;
            }

            Entity* body = group ? World::GetEntityById(group) : entity;
            if (!body)
                continue;

            const Matrix& current  = body->GetMatrix();
            const Matrix& previous = body->GetMatrixPrevious();
            if ((!photo && (&current == &previous || current == previous)) || !current.IsFinite() || !previous.IsFinite())
                continue;

            SpinRecord record;
            Vector3 pivot_local;
            if (render->HasMotionBlurAngularVelocity())
            {
                // physics wheels know their spin, there are no revolutions to infer
                const Vector3 angular_velocity = render->GetMotionBlurAngularVelocity();
                const float speed              = angular_velocity.Length();
                record.angle                   = speed * dt;
                if (!angular_velocity.IsFinite() || record.angle < 0.0001f)
                    continue;

                record.axis = angular_velocity / speed;
                record.tire = true;
                pivot_local = render->GetMotionBlurPivotLocal();
            }
            else if (group)
            {
                // Measure the hinge turn in the current parent frame. Chassis
                // yaw and pitch already contribute to the motion of the pivot.
                Quaternion prior = previous.GetRotation();
                if (Entity* parent = body->GetParent())
                    prior = parent->GetRotation() * parent->GetMatrixPrevious().GetRotation().Inverse() * prior;

                // A close steering rim moves many pixels even at small angles.
                // Its travel is bounded, so there are no whole turns to infer.
                if (!rotation_between(prior, current.GetRotation(), record.axis, record.angle) || record.angle < 0.0001f)
                    continue;

                pivot_local = Vector3::Zero;
            }
            else
            {
                // Turning a skeleton rotates its root, but its parts deform independently.
                // Keep per-vertex motion unless the material explicitly requests radial blur.
                if (render->GetMesh()->IsSkinned() && !render->GetMaterial()->GetProperty(MaterialProperty::MotionBlurRadial))
                    continue;

                if (!spin_from_poses(body->GetObjectId(), previous, current, record.axis, record.angle))
                    continue;

                // an entity turns about its own origin, so the pivot is the point of that axis nearest the mesh center
                const Vector3 axis_local = current.GetRotation().Inverse() * record.axis;
                pivot_local              = axis_local * render->GetBoundingBoxMesh().GetCenter().Dot(axis_local);
            }

            // one local point seen in both poses: the turn about it is the spin, its displacement the travel
            record.pivot          = current * pivot_local;
            record.pivot_previous = previous * pivot_local;
            record.id             = id;
            grow_cylinder(render, record);
            record_of_id[id] = static_cast<uint32_t>(records.size());
            records.push_back(record);
        }

        if ((frame & 255) == 0)
        {
            erase_if(pose_spins, [](const auto& entry) { return frame - entry.second.frame > 256; });
        }

        // every record costs each pixel near it a test, so only parts that reach into the frame keep one
        Camera* camera                         = Renderer::GetViewCamera();
        const Matrix& view_projection          = Renderer::view().frame.view_projection_unjittered;
        const Matrix& view_projection_previous = Renderer::view().frame.view_projection_previous_unjittered;
        const float scale_x                    = camera ? fabsf(camera->GetProjectionMatrix().m00) : 1.0f;
        const float scale_y                    = camera ? fabsf(camera->GetProjectionMatrix().m11) : 1.0f;
        const float near_z                     = Renderer::view().frame.camera_near;
        // the jittered reprojection and the bilinear footprints reach a few pixels past the projected part
        const float margin_x = 8.0f / max(Renderer::view().frame.resolution_render.x, 1.0f);
        const float margin_y = 8.0f / max(Renderer::view().frame.resolution_render.y, 1.0f);
        erase_if(records, [&](SpinRecord& record)
        {
            const float reach_world = record.radius + record.half_width;
            const Vector4 clip      = Vector4(record.pivot.x, record.pivot.y, record.pivot.z, 1.0f) * view_projection;
            if (!camera || reach_world <= 0.0f)
                return false;

            if (clip.w + reach_world < near_z || clip.w > 35.0f)
                return true; // behind the camera or too distant for spoke blur to resolve

            if (clip.w - reach_world <= near_z)
                return false; // around the camera, it can be anywhere on screen

            // a point within reach of the pivot moves its projection by at most reach * (scale + |ndc|) / (depth - reach)
            const float ndc_x    = clip.x / clip.w;
            const float ndc_y    = clip.y / clip.w;
            const float reach    = reach_world / (clip.w - reach_world);
            const float extent_x = reach * (scale_x + fabsf(ndc_x)) * 0.5f + margin_x;
            const float extent_y = reach * (scale_y + fabsf(ndc_y)) * 0.5f + margin_y;
            const float uv_x     = ndc_x * 0.5f + 0.5f;
            const float uv_y     = ndc_y * -0.5f + 0.5f;
            record.bounds        = Vector4(uv_x - extent_x, uv_y - extent_y, uv_x + extent_x, uv_y + extent_y);
            record.coverage      = reach;
            return record.bounds.x > 1.0f || record.bounds.y > 1.0f || record.bounds.z < 0.0f || record.bounds.w < 0.0f;
        });

        // Keep the whole race grid eligible. Dropping individual wheels when their
        // depth order changes switches them between radial and linear blur.
        const size_t capacity = size(Renderer::view().frame.radial_blur_hubs);
        if (records.size() > capacity)
        {
            partial_sort(records.begin(), records.begin() + capacity, records.end(), [](const SpinRecord& a, const SpinRecord& b) { return a.coverage > b.coverage; });
            records.resize(capacity);
        }

        Vector4 bounds = Vector4(1.0f, 1.0f, 0.0f, 0.0f);
        for (size_t i = 0; i < records.size(); i++)
        {
            const SpinRecord& record = records[i];

            // screen travel of the pivot, previous minus current like the velocity buffer, so camera motion is included
            Vector2 travel        = Vector2::Zero;
            const Vector4 clip    = Vector4(record.pivot.x, record.pivot.y, record.pivot.z, 1.0f) * view_projection;
            const Vector4 clip_previous = Vector4(record.pivot_previous.x, record.pivot_previous.y, record.pivot_previous.z, 1.0f) * view_projection_previous;
            // photo_motion.hlsl moves the whole car over the exposure, wheels included
            if (clip.w > 0.0f && clip_previous.w > 0.0f && !photo)
            {
                travel.x = 0.5f * (clip_previous.x / clip_previous.w - clip.x / clip.w);
                travel.y = -0.5f * (clip_previous.y / clip_previous.w - clip.y / clip.w);
            }

            const float rim_radius = (record.tire && record.rim_radius > 0.0f && record.rim_radius < record.radius * 0.92f)
                ? clamp(record.rim_radius, record.radius * 0.35f, record.radius * 0.88f)
                : (record.tire ? record.radius * 0.78f : 0.0f);

            Renderer::view().frame.radial_blur_hubs[i]    = Vector4(record.pivot.x, record.pivot.y, record.pivot.z, record.angle);
            Renderer::view().frame.radial_blur_axes[i]    = Vector4(record.axis.x, record.axis.y, record.axis.z, static_cast<float>(record.id));
            Renderer::view().frame.radial_blur_extents[i] = Vector4(record.tire ? -record.radius : record.radius, record.half_width, travel.x, travel.y);
            Renderer::view().frame.radial_blur_details[i] = Vector4(rim_radius,
                (record.bounds.x + record.bounds.z) * 0.5f, (record.bounds.y + record.bounds.w) * 0.5f,
                max(record.bounds.z - record.bounds.x, record.bounds.w - record.bounds.y) * 0.5f);
            bounds.x = min(bounds.x, record.bounds.x);
            bounds.y = min(bounds.y, record.bounds.y);
            bounds.z = max(bounds.z, record.bounds.z);
            bounds.w = max(bounds.w, record.bounds.w);
        }
        Renderer::view().frame.radial_blur_bounds    = bounds;
        Renderer::view().frame.radial_blur_hub_count = static_cast<float>(records.size());
    }

    // Hands the render thread the moving bodies and which of them every motion id on screen belongs to.
    void Renderer::UpdatePhotoMotion()
    {
        const PhotoMotion& photo = GetPhotoMotion();
        if (IsSecondaryViewActive() || Engine::IsPlayingUnpaused())
            return;

        m_frame_packet.photo_mode    = photo.mode;
        m_frame_packet.photo_shutter = photo.shutter;
        m_frame_packet.photo_touched = Input::IsAnyKeyHeldUnblocked();
        if (photo.mode != PhotoMotion::Mode::Full || (photo.bodies.empty() && photo.camera_velocity == Vector3::Zero))
            return;

        // positions are relative to the camera and velocities to its travel, slot 0 is everything that stands still,
        // half the size of the box around a body is spread over the last of its rows 1 to 3
        constexpr uint32_t body_words = 16;
        vector<uint32_t>& upload = m_frame_packet.photo_upload;
        upload.assign((PhotoMotion::body_max + 1) * body_words, 0);
        const Vector3 eye = Renderer::view().frame.camera_position;
        auto write = [&](uint32_t slot, uint32_t row, const Vector3& value, float w)
        {
            const float values[4] = { value.x, value.y, value.z, w };
            memcpy(&upload[slot * body_words + row * 4], values, sizeof(values));
        };
        write(0, 0, photo.camera_pivot - eye, 0.0f);
        write(0, 1, -photo.camera_velocity, 0.0f);
        write(0, 2, -photo.camera_angular, 0.0f);
        unordered_map<uint64_t, uint32_t> slots;
        vector<Vector3> linear(photo.bodies.size());
        for (uint32_t i = 0; i < static_cast<uint32_t>(photo.bodies.size()); i++)
        {
            const PhotoMotion::Body& body = photo.bodies[i];
            const Vector3 carried = photo.camera_velocity + Vector3::Cross(photo.camera_angular, body.position - photo.camera_pivot);
            linear[i]             = body.linear - carried;
            // a window shows the glass and what is behind it, whichever of the two moves more is what blurs it
            if ((body.linear - carried).LengthSquared() > photo.camera_velocity.LengthSquared())
                m_frame_packet.photo_glass_slots |= 1ull << (i + 1);
            for (uint64_t root : body.roots)
            {
                if (root)
                    slots[root] = i + 1;
            }
        }

        uint32_t id_count    = 0;
        const size_t ids     = upload.size();
        // measured over what is drawn, the boxes of hidden parts and other levels of detail can be left behind
        vector<BoundingBox> boxes(photo.bodies.size(), BoundingBox(Vector3::Infinity, Vector3::InfinityNeg));
        for (uint32_t i = 0; i < m_draw_call_count && !slots.empty(); i++)
        {
            const Render* render = m_draw_calls[i].render;
            const uint32_t id    = render ? render->GetMotionBlurId() : 0;
            if (!id)
                continue;
            for (Entity* entity = render->GetEntity(); entity; entity = entity->GetParent())
            {
                const auto slot = slots.find(entity->GetObjectId());
                if (slot == slots.end())
                    continue;
                if (id >= id_count)
                {
                    id_count = (id + 4) & ~3u;
                    upload.resize(ids + id_count, 0);
                }
                upload[ids + id] = slot->second;
                if (m_draw_calls[i].camera_visible)
                    boxes[slot->second - 1].Merge(render->GetBoundingBox());
                break;
            }
        }
        for (uint32_t i = 0; i < static_cast<uint32_t>(photo.bodies.size()); i++)
        {
            const Vector3& position = photo.bodies[i].position;
            const bool drawn        = boxes[i].GetMin().x <= boxes[i].GetMax().x;
            const Vector3 extents   = drawn ? boxes[i].GetExtents() : Vector3::Zero;
            write(i + 1, 0, position - eye, extents.Length());
            write(i + 1, 1, linear[i], extents.x);
            write(i + 1, 2, photo.bodies[i].angular - photo.camera_angular, extents.y);
            write(i + 1, 3, (drawn ? boxes[i].GetCenter() : position) - eye, extents.z);
        }
        m_frame_packet.photo_body_count = static_cast<uint32_t>(photo.bodies.size());
        m_frame_packet.photo_id_count   = id_count;
    }

    void Renderer::UpdateFrameConstantBuffer()
    {
        UpdateFrameCb_CameraAndProjectionHistory();
        UpdateFrameCb_ProjectionJitter();
        UpdateFrameCb_ViewProjectionAndCameraFields();
        UpdateFrameCb_ScalarFields();
        UpdateFrameCb_ClusterLighting();
        UpdateFrameCb_FeatureBits();
        UpdateFrameCb_StereoXr();
        UpdateFrameCb_RadialBlurHubs();
        UpdateFrameCb_VegetationInteraction();
        UpdateFrameCb_TerrainDeformation();
        UpdateFrameCb_OceanWake();

        // a secondary view renders a different camera into the primary frame, keeping the
        // primary history here means every pixel reports a huge velocity, which reads as
        // motion blur and taa smear over the whole preview
        const bool camera_cut = camera_cut_pending && !secondary_render_root_active;
        camera_cut_pending    = camera_cut_pending && secondary_render_root_active;
        if (camera_cut)
        {
            RHI_VendorTechnology::FSR_ResetHistory();
            RHI_FrameGeneration::ResetHistory();
            m_taau_reset_history = true;
            m_pass_state.ResetCameraHistory();
        }
        if (secondary_render_root_active || camera_cut)
        {
            Renderer::view().frame.view_previous                       = Renderer::view().frame.view;
            Renderer::view().frame.projection_previous                 = Renderer::view().frame.projection;
            Renderer::view().frame.view_projection_previous            = Renderer::view().frame.view_projection;
            Renderer::view().frame.view_projection_previous_unjittered = Renderer::view().frame.view_projection_unjittered;
            Renderer::view().frame.camera_position_previous            = Renderer::view().frame.camera_position;
            Renderer::view().frame.taa_jitter_previous                 = Renderer::view().frame.taa_jitter_current;
            Renderer::view().frame.view_projection_previous_relative       = Renderer::view().frame.view_projection_relative;
            Renderer::view().frame.view_projection_previous_relative_right = Renderer::view().frame.view_projection_relative_right;
        }

        // emissive triangle nee pool, must precede the cb upload because it writes the count
        // into Renderer::view().frame, the buffer upload itself piggybacks on the same cmd_list
        BuildEmissiveTriangleNeePool();

        // All cache users must see a lighting cut on the frame it happens.
        if (!secondary_render_root_active)
            UpdateSkysphereConvergenceState();

        GetBuffer(Renderer_Buffer::ConstantFrame)->Update(&Renderer::view().frame);
    }

    namespace
    {
        // Reuse scratch space across frames, but retire it with the matching GPU buffers.
        struct RestirEmissivePool
        {
            struct Range
            {
                uint64_t entity_id;
                uint32_t first;
                uint32_t count;
                bool operator==(const Range&) const = default;
            };
            struct Geometry
            {
                vector<Vector3> positions;
                uint64_t rebuild_seen = 0;
            };
            uint64_t signature = 0;
            uint64_t buffer_id = 0;
            uint32_t count = 0;
            uint64_t rebuild_index = 0;
            vector<Range> pool_ranges, history_pool_ranges, ranges;
            unordered_map<uint64_t, Range> current_ranges;
            unordered_map<uint64_t, Geometry> geometry_cache;
            vector<Sb_EmissiveTriangle> tris;
            vector<RHI_Vertex_PosTexNorTan> vertices;
            vector<uint32_t> indices, remap;
        };
        optional<RestirEmissivePool> restir_emitters;

        struct RestirInstanceRemap
        {
            vector<uint64_t> slot_keys, tlas_slot_keys, history_slot_keys, table_keys;
            vector<uint32_t> table_slots, remap;
        };
        RestirInstanceRemap restir_instances;
    }

    void Renderer::ReleaseRestirCpuResources()
    {
        restir_emitters.reset();
        restir_instances = {};
    }

    void Renderer::BuildEmissiveTriangleNeePool()
    {
        // a secondary view does not path trace, and signing its subtree here would read as a scene change
        // to the primary on both the way in and the way out, clearing the primary's reservoirs each time
        if (secondary_render_root_active)
        {
            Renderer::view().frame.restir_pt_emissive_tri_count = 0.0f;
            return;
        }

        RHI_Buffer* emissive_triangles_buffer = GetBuffer(Renderer_Buffer::EmissiveTriangles);
        if (!emissive_triangles_buffer || !cvar_restir_pt.GetValueAs<bool>())
        {
            Renderer::view().frame.restir_pt_emissive_tri_count = 0.0f;
            m_pass_state.restir.history_invalid = true;
            return;
        }

        const uint64_t fnv_basis  = 14695981039346656037ull;
        uint64_t emitter_signature = fnv_basis;
        auto mix = [](uint64_t& signature, uint64_t value) { signature = (signature ^ value) * 1099511628211ull; };
        auto mix_float = [&mix](uint64_t& signature, float value)
        {
            uint32_t bits = 0;
            memcpy(&bits, &value, sizeof(bits));
            mix(signature, bits);
        };

        // authored emitters only, matching the bit 15 flag in UpdateMaterials
        // an emission texture is deliberately not accepted here, the radiance below is derived
        // from the flat material color and cannot see the texture, so an imported asset that
        // merely ships a black emission map would enter as a full brightness emitter, that both
        // injects light from surfaces that emit nothing and floods the pool past its cap, the
        // closest hit shader samples those textures properly so brdf sampling already covers them
        auto emitter_material = [](Entity* entity, Render*& render_out) -> Material*
        {
            if (!is_secondary_view_entity(entity))
            {
                return nullptr;
            }
            render_out = entity->GetComponent<Render>();
            Material* material = render_out ? render_out->GetMaterial() : nullptr;
            return is_pooled_emitter_material(material) ? material : nullptr;
        };

        // This pool represents constant radiance on non-instanced meshes. Textured
        // emitters carry no pooled flag, so ray hits keep their emission and they are
        // simply left out. An instanced mesh shares the pooled flag with every copy the
        // pool cannot enumerate, so one of those leaves all emission to BRDF sampling,
        // otherwise hits on the missing copies would be suppressed.
        bool pool_representable = true;
        for (Entity* entity : render_entities())
        {
            if (!entity || !entity->GetActive() || !is_secondary_view_entity(entity) || !entity->GetComponent<Render>())
            {
                continue;
            }

            Render* render     = nullptr;
            Material* material = emitter_material(entity, render);
            if (!material)
            {
                continue;
            }

            if (render->HasInstancing())
            {
                pool_representable = false;
            }

            mix(emitter_signature, entity->GetObjectId());
            mix(emitter_signature, entity->GetTransformRevision());
            mix(emitter_signature, reinterpret_cast<uintptr_t>(render->GetMesh()));
            mix(emitter_signature, render->GetSubMeshIndex());
            mix_float(emitter_signature, material->GetProperty(MaterialProperty::EmissiveFromAlbedo));
            mix_float(emitter_signature, material->GetProperty(MaterialProperty::ColorR));
            mix_float(emitter_signature, material->GetProperty(MaterialProperty::ColorG));
            mix_float(emitter_signature, material->GetProperty(MaterialProperty::ColorB));
        }
        if (!cvar_restir_pt_emissive_pool.GetValueAs<bool>())
        {
            pool_representable = false;
        }
        mix(emitter_signature, pool_representable ? 1u : 0u);

        // Quantize camera position to a coarse cell so emissive triangle importance
        // sampling prioritizes emitters near the viewer without rebuilding on small motion.
        // GPU BSDF-hit MIS evaluates the identical anchor weight so the pool stays unbiased.
        constexpr float anchor_cell          = 16.0f;
        constexpr float anchor_inv_radius_sq = 0.02f;
        Vector3 cam_pos = Vector3::Zero;
        if (Camera* camera = GetViewCamera())
        {
            if (Entity* cam_entity = camera->GetEntity())
            {
                cam_pos = cam_entity->GetPosition();
            }
        }
        const Vector3 emissive_anchor(
            floorf(cam_pos.x / anchor_cell) * anchor_cell + anchor_cell * 0.5f,
            floorf(cam_pos.y / anchor_cell) * anchor_cell + anchor_cell * 0.5f,
            floorf(cam_pos.z / anchor_cell) * anchor_cell + anchor_cell * 0.5f
        );
        Renderer::view().frame.restir_emissive_anchor = Vector4(emissive_anchor.x, emissive_anchor.y, emissive_anchor.z, anchor_inv_radius_sq);
        mix_float(emitter_signature, emissive_anchor.x);
        mix_float(emitter_signature, emissive_anchor.y);
        mix_float(emitter_signature, emissive_anchor.z);

        // a change in the set of renderables keeps the reservoirs at full confidence, worlds that stream
        // geometry around the camera change the set on most frames while walking, reuse re-traces
        // visibility, the tlas update drops the samples whose reconnection instance is gone and new
        // surfaces have no history of their own, so only suffix radiance past removed geometry lags

        auto& pool = restir_emitters ? *restir_emitters : restir_emitters.emplace();
        if (emitter_signature == pool.signature && emissive_triangles_buffer->GetObjectId() == pool.buffer_id)
        {
            Renderer::view().frame.restir_pt_emissive_tri_count = static_cast<float>(pool.count);
            return;
        }

        // rebuilding changes source pdfs and cached emission, the history fades instead of clearing,
        // a flickering fixture or a streamed chunk rebuilds the pool many times a second and a clear
        // on each one left restir with no temporal reuse at all, the samples that end on a pool index
        // follow their triangle through the pool remap when the order changed, see pool_ranges
        m_pass_state.restir.history_fade_frames = restir_history_fade_frames;

        // the triangles each emitter owns, a history sample that ends on the pool stores a triangle index,
        // it stays valid while its emitter keeps its triangle count, a moved or recolored emitter does
        auto& pool_ranges         = pool.pool_ranges;
        auto& history_pool_ranges = pool.history_pool_ranges;
        auto& ranges              = pool.ranges;
        auto& tris                = pool.tris;
        auto& indices             = pool.indices;
        auto& vertices            = pool.vertices;
        ranges.clear();
        tris.clear();

        // flickering fixtures and streaming chunks rebuild the pool many times a second, and cpu
        // geometry is usually evicted, so restoring it per emitter per rebuild dropped frames to
        // single digits, the local space triangles of each mesh are read once and only transformed
        auto& geometry_cache = pool.geometry_cache;
        const uint64_t rebuild_index = ++pool.rebuild_index;

        for (Entity* entity : render_entities())
        {
            if (!pool_representable)
            {
                break;
            }

            if (!entity || !entity->GetActive() || !is_secondary_view_entity(entity))
            {
                continue;
            }

            Render* render     = nullptr;
            Material* material = emitter_material(entity, render);
            if (!material)
            {
                continue;
            }

            Vector3 emission(
                clamp(material->GetProperty(MaterialProperty::ColorR), 0.0f, 1.0f),
                clamp(material->GetProperty(MaterialProperty::ColorG), 0.0f, 1.0f),
                clamp(material->GetProperty(MaterialProperty::ColorB), 0.0f, 1.0f)
            );

            // nits calibration matching light_composition, otherwise emitters glow on screen but bounce no light
            const float luminous_efficacy = lighting::lighting_luminous_efficacy;
            const float nits              = material->GetProperty(MaterialProperty::EmissiveFromAlbedo) * lighting::lighting_emissive_nits_from_albedo;
            emission *= nits / luminous_efficacy;

            float emission_lum = 0.299f * emission.x + 0.587f * emission.y + 0.114f * emission.z;
            if (emission_lum <= 0.0f)
            {
                continue;
            }

            Mesh* mesh = render->GetMesh();
            if (!mesh)
            {
                continue;
            }
            const uint64_t geometry_key = (mesh->GetObjectId() * 1099511628211ull) ^ render->GetSubMeshIndex();
            auto& local = geometry_cache[geometry_key];
            if (local.positions.empty())
            {
                // lod 0 geometry, flattened to three positions per triangle, a mesh still loading
                // comes back empty and is read again on the next rebuild
                indices.clear();
                vertices.clear();
                render->GetGeometry(&indices, &vertices);
                if (!indices.empty() && !vertices.empty() && (indices.size() % 3u) == 0)
                {
                    local.positions.reserve(indices.size());
                    for (size_t i = 0; i + 2 < indices.size(); i += 3)
                    {
                        const uint32_t i0 = indices[i + 0];
                        const uint32_t i1 = indices[i + 1];
                        const uint32_t i2 = indices[i + 2];
                        if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size())
                        {
                            continue;
                        }
                        local.positions.emplace_back(vertices[i0].pos[0], vertices[i0].pos[1], vertices[i0].pos[2]);
                        local.positions.emplace_back(vertices[i1].pos[0], vertices[i1].pos[1], vertices[i1].pos[2]);
                        local.positions.emplace_back(vertices[i2].pos[0], vertices[i2].pos[1], vertices[i2].pos[2]);
                    }
                }
            }
            local.rebuild_seen = rebuild_index;
            if (local.positions.empty())
            {
                continue;
            }

            const Matrix& transform = entity->GetMatrix();

            const size_t tri_count  = local.positions.size() / 3u;
            const size_t pool_first = tris.size();
            for (size_t i = 0; i < tri_count; i++)
            {
                const Vector3 p0 = transform * local.positions[i * 3u + 0u];
                const Vector3 p1 = transform * local.positions[i * 3u + 1u];
                const Vector3 p2 = transform * local.positions[i * 3u + 2u];

                Vector3 e1     = p1 - p0;
                Vector3 e2     = p2 - p0;
                Vector3 cross  = Vector3::Cross(e1, e2);
                float   nx_len = cross.Length();
                if (nx_len <= 1e-12f)
                {
                    continue;
                }

                float   area   = nx_len * 0.5f;
                Vector3 normal = cross / nx_len;

                const Vector3 tri_center = (p0 + p1 + p2) * (1.0f / 3.0f);
                const Vector3 d_anchor   = tri_center - emissive_anchor;
                const float   proximity  = 1.0f / (1.0f + d_anchor.LengthSquared() * anchor_inv_radius_sq);

                Sb_EmissiveTriangle tri = {};
                tri.v0       = p0;
                tri.v1       = p1;
                tri.v2       = p2;
                tri.normal   = normal;
                tri.area     = area;
                tri.emission = emission;
                tri.weight   = area * emission_lum * proximity;
                tri.cdf      = 0.0f;
                tris.push_back(tri);
            }

            if (tris.size() > pool_first)
            {
                ranges.push_back({ entity->GetObjectId(), static_cast<uint32_t>(pool_first), static_cast<uint32_t>(tris.size() - pool_first) });
            }
        }

        if (ranges != pool_ranges)
        {
            // a pending remap means the history is older than the pool being replaced, its ranges stay
            if (m_pass_state.restir.pool_remap_count == 0)
            {
                history_pool_ranges.swap(pool_ranges);
            }
            pool_ranges = ranges;

            const uint32_t history_count = history_pool_ranges.empty() ? 0 : history_pool_ranges.back().first + history_pool_ranges.back().count;
            if (history_count > 0)
            {
                constexpr uint32_t invalid_index = 0xFFFFFFFFu;
                auto& current_ranges = pool.current_ranges;
                auto& remap = pool.remap;
                current_ranges.clear();
                for (const auto& range : pool_ranges)
                {
                    current_ranges[range.entity_id] = range;
                }
                remap.assign(history_count, invalid_index);
                for (const auto& range : history_pool_ranges)
                {
                    const auto it = current_ranges.find(range.entity_id);
                    if (it == current_ranges.end() || it->second.count != range.count)
                    {
                        continue;
                    }
                    for (uint32_t i = 0; i < range.count; i++)
                    {
                        remap[range.first + i] = it->second.first + i;
                    }
                }

                RHI_Buffer* remap_buffer   = EnsureBufferCapacity(Renderer_Buffer::RestirPoolRemap, static_cast<uint32_t>(sizeof(uint32_t)), history_count, "restir_pool_remap");
                const uint64_t remap_size  = static_cast<uint64_t>(history_count) * sizeof(uint32_t);
                if (RHI_Device::IsRecording())
                {
                    RHI_CommandList::UpdateBuffer(remap_buffer, 0, remap_size, remap.data(), false);
                    m_cross_queue_sync.gi_upload_hazard = true;
                }
                else
                {
                    remap_buffer->UploadSubRegion(remap.data(), 0, remap_size);
                }
            }
            m_pass_state.restir.pool_remap_count = history_count;
        }

        for (auto it = geometry_cache.begin(); it != geometry_cache.end();)
        {
            it = it->second.rebuild_seen == rebuild_index ? next(it) : geometry_cache.erase(it);
        }

        // build the prefix sum over picking weight, the last entry's cdf is the total weight
        // and the shader normalizes a uniform xi against it to area sample a triangle
        float total_weight = 0.0f;
        for (auto& t : tris)
        {
            total_weight += t.weight;
            t.cdf         = total_weight;
        }

        pool.count = 0;
        if (pool_representable && !tris.empty() && total_weight > 0.0f)
        {
            EnsureEmissiveTriangleCapacity(static_cast<uint32_t>(tris.size()));
            emissive_triangles_buffer = GetBuffer(Renderer_Buffer::EmissiveTriangles);
            const uint64_t upload_size = static_cast<uint64_t>(tris.size()) * sizeof(Sb_EmissiveTriangle);
            if (RHI_Device::IsRecording())
            {
                RHI_CommandList::UpdateBuffer(emissive_triangles_buffer, 0, upload_size, tris.data(), false);
                m_cross_queue_sync.gi_upload_hazard = true;
            }
            else
            {
                emissive_triangles_buffer->UploadSubRegion(tris.data(), 0, upload_size);
            }
            pool.count = static_cast<uint32_t>(tris.size());
        }
        pool.signature = emitter_signature;
        pool.buffer_id = emissive_triangles_buffer->GetObjectId();
        Renderer::view().frame.restir_pt_emissive_tri_count = static_cast<float>(pool.count);
    }

    void Renderer::EnableGpuScatter(
        uint32_t slot,
        Mesh* mesh,
        Material* material,
        RHI_Texture* terrain_heightmap,
        const GpuScatterParams& params,
        RHI_Texture* terrain_prop_mask
    )
    {
        if (slot >= renderer_max_gpu_scatter_slots)
        {
            return;
        }

        PassState::GpuScatterSlot& state = m_pass_state.gpu_scatter[slot];
        if (mesh) mesh->PinGpuGeometry(); // drawn without a render component, from offsets baked below

        // every required input must be present, otherwise the populate compute will read garbage
        // from a freed heightmap, the indirect args would point past the global geometry buffer, etc
        if (!mesh || !material || !terrain_heightmap)
        {
            state.enabled = false;
            return;
        }

        state.mesh      = mesh;
        state.material  = material;
        state.heightmap = terrain_heightmap;
        state.prop_mask = terrain_prop_mask;
        state.params    = params;
        state.enabled   = true;

        if (!mesh->GetSubMeshCount() || mesh->GetSubMesh(0).root.index_count == 0)
        {
            state.enabled = false;
            return;
        }
        const auto& root = mesh->GetSubMesh(0).root;
        material->SetProperty(MaterialProperty::WorldWidth, root.aabb.GetSize().x);
        material->SetProperty(MaterialProperty::WorldHeight, root.aabb.GetSize().y);
        for (uint32_t i = 0; i < renderer_max_gpu_scatter_lods; ++i)
        {
            auto& args = state.indirect_args_static[i];
            args = {};
            args.index_count = root.index_count;
            args.first_index = mesh->GetGlobalIndexOffset() + root.index_offset;
            args.vertex_offset = static_cast<int32_t>(mesh->GetGlobalVertexOffset() + root.vertex_offset);
            state.vertex_counts[i] = root.vertex_count;
        }
        state.args_baked = false; // commit on the first frame after enable

        // the scatter material belongs to no entity, only the material upload hands it a bindless slot,
        // so it has to be asked for or the instances sample whatever material already sits at that index
        m_pass_state.bindless_materials_dirty = true;
    }

    void Renderer::DisableGpuScatter(uint32_t slot)
    {
        if (slot >= renderer_max_gpu_scatter_slots)
        {
            return;
        }

        m_pass_state.gpu_scatter[slot]        = PassState::GpuScatterSlot();
        m_pass_state.bindless_materials_dirty = true;
    }

    void Renderer::DisableGpuScatter()
    {
        m_pass_state.grass_interaction.valid = false;
        m_pass_state.grass_interaction.wheel_valid.fill(false);
        for (uint32_t slot = 0; slot < renderer_max_gpu_scatter_slots; slot++)
        {
            m_pass_state.gpu_scatter[slot] = PassState::GpuScatterSlot();
        }

        m_pass_state.bindless_materials_dirty = true;
    }

    bool Renderer::IsGpuScatterEnabled()
    {
        for (uint32_t slot = 0; slot < renderer_max_gpu_scatter_slots; slot++)
        {
            if (m_pass_state.gpu_scatter[slot].enabled)
            {
                return true;
            }
        }

        return false;
    }

    void Renderer::QueueTextureRegionUpload(const shared_ptr<RHI_Texture>& texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, const void* data)
    {
        if (!texture || !data || width == 0 || height == 0)
        {
            return;
        }

        QueuedTextureUpload upload;
        upload.texture = texture;
        upload.x       = x;
        upload.y       = y;
        upload.width   = width;
        upload.height  = height;
        const std::byte* bytes = static_cast<const std::byte*>(data);
        upload.data.assign(bytes, bytes + static_cast<size_t>(width) * height * texture->GetBytesPerPixel());

        lock_guard lock(queued_texture_uploads_mutex);
        queued_texture_uploads.push_back(move(upload));
    }

    void Renderer::SetTerrain(const TerrainParams& params)
    {
        if (!params.surface)
        {
            return;
        }

        // only pushed when something actually changed, the terrain never calls this per frame
        m_pass_state.terrain                  = params;
        m_pass_state.terrain_enabled          = true;
        m_pass_state.bindless_materials_dirty = true;
    }

    bool Renderer::IsTerrainDetailReady()
    {
        if (!m_pass_state.terrain_enabled || m_pass_state.terrain.detail_subdivisions == 0)
        {
            return false;
        }

        const RHI_Texture* table = m_pass_state.terrain.detail_table;
        const RHI_Texture* atlas = m_pass_state.terrain.detail_atlas;
        return table && atlas &&
            table->GetResourceState() == ResourceState::PreparedForGpu && table->GetRhiSrv() &&
            atlas->GetResourceState() == ResourceState::PreparedForGpu && atlas->GetRhiSrv();
    }

    void Renderer::ClearTerrain(Material* surface)
    {
        // only the terrain that registered may clear, otherwise a second terrain being destroyed
        // takes the live one's binding with it
        if (surface && m_pass_state.terrain.surface != surface)
        {
            return;
        }

        m_pass_state.terrain                  = TerrainParams();
        m_pass_state.terrain_enabled          = false;
        m_pass_state.bindless_materials_dirty = true;
    }

    void Renderer::EnableOcean(
        Water* water,
        const bool spectrum_dirty
    )
    {
        if (!water)
        {
            return;
        }

        const bool ocean_changed = m_pass_state.ocean != water;
        if (ocean_changed)
        {
            m_pass_state.ocean_displacement_produced = false;
            m_pass_state.ocean_history.Reset();
            ResetOceanHeightReadback();
        }

        m_pass_state.ocean = water;
        if (ocean_changed || spectrum_dirty)
        {
            m_pass_state.ocean_spectrum_dirty = true;
            if (!ocean_changed)
            {
                ResetOceanHeightReadback();
            }
        }
    }

    void Renderer::DisableOcean(Water* water)
    {
        if (m_pass_state.ocean != water)
        {
            return;
        }

        m_pass_state.ocean                       = nullptr;
        m_pass_state.ocean_spectrum_dirty        = true;
        m_pass_state.ocean_displacement_produced = false;
        m_pass_state.ocean_history.Reset();
        ResetOceanHeightReadback();
        ocean_shore::reset();
        OceanWake::Clear();
    }

    void Renderer::SetWaterBody(const WaterBody& body)
    {
        lock_guard<mutex> lock(m_water_bodies_mutex);
        vector<WaterBody>& bodies = m_water_bodies;
        const auto it = find_if(bodies.begin(), bodies.end(), [&](const WaterBody& other) { return other.owner == body.owner; });
        if (it != bodies.end())
        {
            *it = body;
            return;
        }
        bodies.push_back(body);
        m_water_body_count = static_cast<uint32_t>(bodies.size());
    }

    void Renderer::RemoveWaterBody(const Water* owner)
    {
        lock_guard<mutex> lock(m_water_bodies_mutex);
        erase_if(m_water_bodies, [&](const WaterBody& body) { return body.owner == owner; });
        m_water_body_count = static_cast<uint32_t>(m_water_bodies.size());
    }

    bool Renderer::HasWater()
    {
        return m_pass_state.ocean || m_water_body_count.load(memory_order_relaxed) > 0;
    }

    bool Renderer::IsOceanEnabled()
    {
        return m_pass_state.ocean != nullptr;
    }

    void Renderer::OnFullScreenToggled()
    {
        static float    width_previous_viewport  = 0;
        static float    height_previous_viewport = 0;
        static uint32_t width_previous_output    = 0;
        static uint32_t height_previous_output   = 0;

        if (Window::IsFullScreen())
        {
            uint32_t width  = Window::GetWidthInPixels();
            uint32_t height = Window::GetHeightInPixels();

            width_previous_viewport  = m_viewport.width;
            height_previous_viewport = m_viewport.height;
            width_previous_output    = static_cast<uint32_t>(GetResolutionOutput().x);
            height_previous_output   = static_cast<uint32_t>(GetResolutionOutput().y);

            SetViewport(static_cast<float>(width), static_cast<float>(height));
            SetResolutionOutput(width, height);
        }
        else
        {
            SetViewport(width_previous_viewport, height_previous_viewport);
            SetResolutionOutput(width_previous_output, height_previous_output);
        }

        Input::SetMouseCursorVisible(!Window::IsFullScreen());
    }

    void Renderer::DrawString(const char* text, const Vector2& position_screen_percentage)
    {
        if (shared_ptr<Font>& font = GetFont())
        {
            font->AddText(text, position_screen_percentage);
        }
    }

    void Renderer::DrawCinematicText(const char* text, const Vector2& position_screen_percentage, float alpha, bool large, const Vector3& color)
    {
        shared_ptr<Font>& font = GetFont(large ? Renderer_Font::CinematicLarge : Renderer_Font::CinematicSmall);
        if (!font || !text || alpha <= 0.0f)
        {
            return;
        }

        // centered on the position, one line per newline, with a soft drop shadow so it reads over a bright sky
        // sized in 1080p pixels and scaled to the output height
        const float width_px    = static_cast<float>(GetViewport().width);
        const float height_px   = static_cast<float>(GetViewport().height);
        const float unit        = height_px / 1080.0f;
        const float scale       = unit * (large ? 84.0f : 40.0f) / font->GetPixelSize();
        const float line_height = font->GetLineHeight() * scale * 1.15f;
        uint32_t line_count     = 1;
        for (const char* p = text; *p; ++p)
        {
            line_count += *p == '\n' ? 1 : 0;
        }
        float y               = height_px * position_screen_percentage.y - line_height * static_cast<float>(line_count) * 0.5f;
        const float shadow    = (large ? 4.0f : 2.5f) * unit;
        const Color shadow_color(0.0f, 0.0f, 0.0f, clamp(alpha, 0.0f, 1.0f) * 0.55f);
        const Color text_color(color.x, color.y, color.z, clamp(alpha, 0.0f, 1.0f));

        string line;
        const char* cursor = text;
        while (true)
        {
            const char* end = cursor;
            while (*end && *end != '\n')
            {
                ++end;
            }
            line.assign(cursor, end);
            const float x = width_px * position_screen_percentage.x - font->GetTextWidth(line.c_str(), false, 0.0f, scale) * 0.5f;
            font->AddText(line.c_str(), Vector2(x + shadow, y + shadow), shadow_color, false, 0.0f, scale);
            font->AddText(line.c_str(), Vector2(x, y), text_color, false, 0.0f, scale);
            y += line_height;
            if (!*end)
            {
                break;
            }
            cursor = end + 1;
        }
    }

    void Renderer::DrawCinematicTitle(const CinematicTitle& title)
    {
        if (!title.text)
        {
            return;
        }
        if (title.style == CinematicTitleStyle::Plain)
        {
            const float fade  = max(title.fade, 1e-3f);
            const float alpha = title.fade > 0.0f ? min({ 1.0f, title.age / fade, title.remaining / fade }) : 1.0f;
            DrawCinematicText(title.text, title.position, alpha, title.large, title.color);
            return;
        }

        shared_ptr<Font>& font_back     = GetFont(Renderer_Font::CinematicSmall);
        shared_ptr<Font>& font_large    = GetFont(Renderer_Font::CinematicLarge);
        shared_ptr<Font>& font_label    = GetFont(Renderer_Font::CinematicLabel);
        shared_ptr<Font>& font_headline = GetFont(Renderer_Font::CinematicHeadline);
        if (!font_back || !font_large || !font_label || !font_headline)
        {
            return;
        }

        auto saturate     = [](float x) { return clamp(x, 0.0f, 1.0f); };
        auto ease_out     = [](float x) { x = clamp(x, 0.0f, 1.0f); return 1.0f - (1.0f - x) * (1.0f - x) * (1.0f - x); };
        auto smooth       = [](float x) { x = clamp(x, 0.0f, 1.0f); return x * x * (3.0f - 2.0f * x); };
        const float fade  = max(title.fade, 0.05f);
        const float enter = title.age;
        const float life  = saturate(title.age / max(title.age + title.remaining, 1e-3f));
        const float out   = smooth(title.remaining / fade);

        // the first line leads, the rest is the tagline or body
        string headline = title.text;
        string body;
        if (const size_t split = headline.find('\n'); split != string::npos)
        {
            body     = headline.substr(split + 1);
            headline = headline.substr(0, split);
        }
        const string kicker = title.kicker ? title.kicker : "";

        // laid out in 1080p pixels and scaled to the output height
        const float width_px  = static_cast<float>(GetViewport().width);
        const float height_px = static_cast<float>(GetViewport().height);
        const float unit      = height_px / 1080.0f;
        const Color white(title.color.x, title.color.y, title.color.z, 1.0f);
        const Color accent(title.accent.x, title.accent.y, title.accent.z, 1.0f);
        auto with_alpha = [](Color color, float alpha) { color.a = clamp(alpha, 0.0f, 1.0f); return color; };

        if (title.style == CinematicTitleStyle::Trailer)
        {
            // every element arrives a beat after the one before it and they all leave together
            const float in_kicker  = smooth((enter - 0.0f) / fade);
            const float in_main    = smooth((enter - fade * 0.25f) / fade);
            const float in_rule    = ease_out((enter - fade * 0.45f) / (fade * 1.4f));
            const float in_tagline = smooth((enter - fade * 0.8f) / fade);

            Font& large          = *font_large;
            Font& label          = *font_label;
            const float em       = 84.0f * unit;
            const float s_main   = em / large.GetPixelSize();
            const float s_kicker = 22.0f * unit / label.GetPixelSize();
            const float s_tag    = 22.0f * unit / label.GetPixelSize();
            // the headline tracks out over its whole life, a slow push that reads as motion even on a held frame
            const float tracking = em * (0.2f + 0.06f * life + 0.12f * (1.0f - in_main));
            const float main_w   = large.GetTextWidth(headline.c_str(), false, tracking, s_main);
            const float center_x = width_px * title.position.x;
            const float center_y = height_px * title.position.y;
            const float main_h   = large.GetLineHeight() * s_main;
            const float main_top = center_y - main_h * 0.5f + (1.0f - in_main) * 12.0f * unit;

            // a soft band behind the block so it reads over a bright frame without a visible box
            {
                const float band_h = main_h * 3.4f;
                const int strips   = 32;
                for (int i = 0; i < strips; i++)
                {
                    const float f0 = static_cast<float>(i) / strips;
                    const float f1 = static_cast<float>(i + 1) / strips;
                    const float w  = sinf(3.14159265f * (f0 + f1) * 0.5f);
                    font_back->AddRect(Vector2(0.0f, center_y - band_h * 0.5f + band_h * f0), Vector2(width_px, center_y - band_h * 0.5f + band_h * f1), Color(0.0f, 0.0f, 0.0f, 0.3f * w * w * in_main * out));
                }
            }

            if (!kicker.empty())
            {
                const float k_tracking = 22.0f * unit * 0.6f;
                const float k_w        = label.GetTextWidth(kicker.c_str(), false, k_tracking, s_kicker);
                const float k_y        = main_top - label.GetLineHeight() * s_kicker - main_h * 0.1f;
                label.AddText(kicker.c_str(), Vector2(center_x - k_w * 0.5f, k_y), with_alpha(accent, in_kicker * out), false, k_tracking, s_kicker);
            }

            const float shadow = 3.0f * unit;
            large.AddText(headline.c_str(), Vector2(center_x - main_w * 0.5f, main_top + shadow), Color(0.0f, 0.0f, 0.0f, 0.35f * in_main * out), false, tracking, s_main);
            large.AddText(headline.c_str(), Vector2(center_x - main_w * 0.5f, main_top), with_alpha(white, in_main * out), false, tracking, s_main);

            // a hairline grows out from the center under the headline
            const float rule_y = main_top + main_h * 1.06f;
            const float rule_w = max(main_w * 0.3f, 140.0f * unit) * in_rule * (0.6f + 0.4f * out);
            label.AddRect(Vector2(center_x - rule_w * 0.5f, rule_y), Vector2(center_x + rule_w * 0.5f, rule_y + max(2.0f * unit, 1.0f)), with_alpha(accent, 0.9f * out * min(in_rule * 3.0f, 1.0f)));

            if (!body.empty())
            {
                const float b_tracking = 22.0f * unit * 0.45f;
                float y                = rule_y + main_h * 0.3f;
                size_t cursor          = 0;
                while (cursor <= body.size())
                {
                    const size_t end  = min(body.find('\n', cursor), body.size());
                    const string line = body.substr(cursor, end - cursor);
                    const float w     = label.GetTextWidth(line.c_str(), false, b_tracking, s_tag);
                    label.AddText(line.c_str(), Vector2(center_x - w * 0.5f, y), with_alpha(white, 0.85f * in_tagline * out), false, b_tracking, s_tag);
                    y      += label.GetLineHeight() * s_tag * 1.5f;
                    cursor  = end + 1;
                }
            }
            return;
        }

        // legend: the kicker and headline slide in from the left, body lines follow
        Font& label          = *font_label;
        Font& head           = *font_headline;
        const float in_pool  = ease_out(enter / (fade * 0.8f));
        const float in_kick  = ease_out((enter - fade * 0.15f) / fade);
        const float in_head  = ease_out((enter - fade * 0.3f) / fade);
        const float in_body  = ease_out((enter - fade * 0.6f) / fade);
        // Keep the small line legible when a large legend is viewed at phone size.
        const float s_kick   = (title.large ? 27.0f : 20.0f) * unit / label.GetPixelSize();
        const float s_head   = 50.0f * unit / head.GetPixelSize();
        const float s_body   = 25.0f * unit / label.GetPixelSize();
        const float slide    = 46.0f * unit;
        const float drift    = (1.0f - out) * -18.0f * unit; // leaving, everything eases back to the left
        const float left     = width_px * title.position.x;
        const float top      = height_px * title.position.y;
        const float k_track  = (title.large ? 5.0f : 10.0f) * unit;
        const float h_track  = 50.0f * unit * 0.03f;
        const float b_track  = 25.0f * unit * 0.02f;
        const float kick_h   = label.GetLineHeight() * s_kick;
        const float head_h   = head.GetLineHeight() * s_head;
        const float body_h   = label.GetLineHeight() * s_body * 1.3f;

        vector<string> lines;
        for (size_t cursor = 0; !body.empty() && cursor <= body.size();)
        {
            const size_t end = min(body.find('\n', cursor), body.size());
            lines.push_back(body.substr(cursor, end - cursor));
            cursor = end + 1;
        }

        float block_w        = head.GetTextWidth(headline.c_str(), false, h_track, s_head);
        const float kicker_h = kicker.empty() ? 0.0f : kick_h + 12.0f * unit;
        float block_h        = kicker_h + head_h;
        if (!kicker.empty())
        {
            block_w = max(block_w, label.GetTextWidth(kicker.c_str(), false, k_track, s_kick));
        }
        if (!lines.empty())
        {
            block_h += 8.0f * unit;
        }
        for (const string& line : lines)
        {
            block_h += body_h;
            block_w  = max(block_w, label.GetTextWidth(line.c_str(), false, b_track, s_body));
        }

        // a feathered shadow pool behind the text, dark at the text and gone at every edge, never a visible box
        {
            const float x_min  = max(left - 140.0f * unit, 0.0f);
            const float x_max  = left + block_w + 220.0f * unit;
            const float pad    = 70.0f * unit;
            const float y_min  = top - pad;
            const float y_max  = top + block_h + pad;
            const int columns  = 36;
            const int rows     = 14;
            for (int r = 0; r < rows; r++)
            {
                const float v0 = static_cast<float>(r) / rows;
                const float v1 = static_cast<float>(r + 1) / rows;
                const float wv = sinf(3.14159265f * (v0 + v1) * 0.5f);
                for (int c = 0; c < columns; c++)
                {
                    const float u0 = static_cast<float>(c) / columns;
                    const float u1 = static_cast<float>(c + 1) / columns;
                    const float uc = (u0 + u1) * 0.5f;
                    // ramps in quickly from the left, stays flat behind the text, fades out slowly to the right
                    const float wu = smooth(uc / 0.15f) * (1.0f - smooth((uc - 0.55f) / 0.45f));
                    const float a  = 0.32f * wu * wv * wv * in_pool * out;
                    font_back->AddRect(Vector2(x_min + (x_max - x_min) * u0, y_min + (y_max - y_min) * v0), Vector2(x_min + (x_max - x_min) * u1, y_min + (y_max - y_min) * v1), Color(0.0f, 0.0f, 0.0f, a));
                }
            }
        }

        const float text_x = left + drift;
        const float shadow = 2.5f * unit;
        float y            = top;
        if (!kicker.empty())
        {
            const float x = text_x - (1.0f - in_kick) * slide;
            if (title.large)
                label.AddText(kicker.c_str(), Vector2(x + shadow, y + shadow), Color(0.0f, 0.0f, 0.0f, 0.55f * in_kick * out), false, k_track, s_kick);
            label.AddText(kicker.c_str(), Vector2(x, y), with_alpha(accent, in_kick * out), false, k_track, s_kick);
            y += kicker_h;
        }
        head.AddText(headline.c_str(), Vector2(text_x - (1.0f - in_head) * slide + shadow, y + shadow), Color(0.0f, 0.0f, 0.0f, 0.4f * in_head * out), false, h_track, s_head);
        head.AddText(headline.c_str(), Vector2(text_x - (1.0f - in_head) * slide, y), with_alpha(white, in_head * out), false, h_track, s_head);
        y += head_h + 8.0f * unit;
        for (size_t i = 0; i < lines.size(); i++)
        {
            // each body line lands a little after the one above it
            const float in_line = ease_out((enter - fade * (0.6f + 0.12f * static_cast<float>(i))) / fade);
            label.AddText(lines[i].c_str(), Vector2(text_x - (1.0f - in_line) * slide * 0.6f + shadow * 0.6f, y + shadow * 0.6f), Color(0.0f, 0.0f, 0.0f, 0.35f * in_line * in_body * out), false, b_track, s_body);
            label.AddText(lines[i].c_str(), Vector2(text_x - (1.0f - in_line) * slide * 0.6f, y), with_alpha(white, 0.88f * in_line * in_body * out), false, b_track, s_body);
            y += body_h;
        }
    }

    void Renderer::SetPresentInRenderer(const bool enabled)
    {
        m_present_in_renderer = enabled;
    }

    void Renderer::EndXrFrame()
    {
        if (!Xr::IsSessionRunning())
        {
            return;
        }

        Xr::ReleaseSwapchainImage();
        Xr::EndFrame();
    }

    uint64_t Renderer::GetFrameNumber()
    {
        return m_frame_num;
    }

    void Renderer::SetCommonTextures(uint32_t eye_layer /*= rhi_all_mips*/, bool bind_ssao /*= true*/)
    {
        // gbuffer (when eye_layer is specified, bind per-layer 2d views for compute passes)
        RHI_CommandList::SetTexture("tex_albedo",   GetRenderTarget(Renderer_RenderTarget::gbuffer_color),    rhi_all_mips, 0, eye_layer);
        RHI_CommandList::SetTexture("tex_normal",   GetRenderTarget(Renderer_RenderTarget::gbuffer_normal),   rhi_all_mips, 0, eye_layer);
        RHI_CommandList::SetTexture("tex_material", GetRenderTarget(Renderer_RenderTarget::gbuffer_material), rhi_all_mips, 0, eye_layer);
        RHI_CommandList::SetTexture("tex_emissive", GetRenderTarget(Renderer_RenderTarget::gbuffer_emissive), rhi_all_mips, 0, eye_layer);
        RHI_CommandList::SetTexture("tex_velocity", GetRenderTarget(Renderer_RenderTarget::gbuffer_velocity), rhi_all_mips, 0, eye_layer);
        RHI_CommandList::SetTexture("tex_depth",    GetRenderTarget(Renderer_RenderTarget::gbuffer_depth),    rhi_all_mips, 0, eye_layer);

        // ssao is written on async compute, skip binding it during graphics phase 2
        // stereo skips the ssao pass, bind white so left eye occlusion does not hit the right eye
        if (bind_ssao)
        {
            const bool xr_stereo = IsStereoView();
            RHI_Texture* tex_ssao = (!xr_stereo) ? GetRenderTarget(Renderer_RenderTarget::ssao) : nullptr;
            RHI_CommandList::SetTexture("tex_ssao", tex_ssao ? tex_ssao : GetStandardTexture(Renderer_StandardTexture::White));
        }
    }

    namespace
    {
        // stable lsd radix sort by key, bytes that every key shares are skipped, so short keys cost few passes
        void radix_sort_keys(vector<pair<uint64_t, uint32_t>>& keys)
        {
            const size_t count = keys.size();
            if (count < 64)
            {
                stable_sort(keys.begin(), keys.end(), [](const pair<uint64_t, uint32_t>& a, const pair<uint64_t, uint32_t>& b) { return a.first < b.first; });
                return;
            }

            static vector<pair<uint64_t, uint32_t>> scratch;
            scratch.resize(count);
            uint32_t histograms[8][256] = {};
            for (const pair<uint64_t, uint32_t>& key : keys)
            {
                for (uint32_t pass = 0; pass < 8; ++pass)
                {
                    histograms[pass][(key.first >> (pass * 8)) & 0xff]++;
                }
            }

            pair<uint64_t, uint32_t>* source      = keys.data();
            pair<uint64_t, uint32_t>* destination = scratch.data();
            for (uint32_t pass = 0; pass < 8; ++pass)
            {
                uint32_t* histogram = histograms[pass];
                if (histogram[(source[0].first >> (pass * 8)) & 0xff] == count)
                {
                    continue;
                }

                uint32_t offset = 0;
                for (uint32_t bucket = 0; bucket < 256; ++bucket)
                {
                    const uint32_t bucket_count = histogram[bucket];
                    histogram[bucket]           = offset;
                    offset                     += bucket_count;
                }
                for (size_t i = 0; i < count; ++i)
                {
                    destination[histogram[(source[i].first >> (pass * 8)) & 0xff]++] = source[i];
                }
                swap(source, destination);
            }

            if (source != keys.data())
            {
                keys.swap(scratch);
            }
        }

        // Use the whole model in its rest pose. A canopy material can be shared by
        // several tree heights and a clustered draw only knows its own bounds.
        float tree_wind_height(const Render* render)
        {
            if (!render || !render->GetMaterial() || render->GetMaterial()->GetProperty(MaterialProperty::WindAnimation) != 1.0f)
                return 0.0f;

            float height = 0.0f;
            if (const Mesh* mesh = render->GetMesh())
            {
                for (uint32_t i = 0; i < mesh->GetSubMeshCount(); ++i)
                {
                    const SubMesh& part = mesh->GetSubMesh(i);
                    if (part.HasGeometry())
                        height = max(height, part.root.aabb.GetMax().y);
                }
            }
            return height;
        }

        // Reads only once the render's decal range is staged, so scene draws can be filled on worker threads.
        void fill_draw_data(Sb_DrawData& entry, const math::Matrix& transform, const math::Matrix& transform_previous, uint32_t material_index, const Render* render)
        {
            entry.transform          = transform;
            entry.transform_previous = transform_previous;
            entry.motion_blur_id     = render ? render->GetMotionBlurId() | (render->GetMotionBlurGroup() ? 0x80000000u : 0u) : 0;
            entry.material_index     = material_index;
            entry.wind_height        = tree_wind_height(render);
            entry.aabb_index         = 0;
            entry.geometry_first_index    = 0;
            entry.flags              = render && render->ExcludesTerrainBlend() ? (1u << 6) : 0u;
            entry.flags             |= render && is_drops_vehicle(render->GetEntity()) ? (1u << 7) : 0u;
            entry.instance_offset    = 0;
            entry.instance_index     = 0;
            entry.geometry_vertex_offset  = 0;
            entry.previous_vertex_offset = render && render->GetMesh() ? render->GetMesh()->GetRenderPreviousDelta(render->GetVertexOffset()) : 0;
            entry.meshlet_vertex_base = 0;
            entry.meshlet_micro_base = 0;

            fill_uv_draw_fields_from_render(entry, render);
            fill_decal_draw_fields(entry, render);
        }
    }

    uint32_t Renderer::WriteDrawData(const math::Matrix& transform, const math::Matrix& transform_previous, uint32_t material_index, const Render* render, bool is_ui)
    {
        // A full scene must still leave room for the UI projection. Otherwise
        // ImGui clears the back buffer and then drops every draw, presenting black.
        // Apply the scene limit to editor geometry too (grids and selection outlines).
        const uint32_t draw_limit = is_ui ? renderer_max_draw_calls : renderer_max_draw_calls - renderer_reserved_ui_draw_calls;
        if (m_draw_data_count >= draw_limit)
        {
            static bool logged = false;
            if (!logged)
            {
                SP_LOG_WARNING("draw data budget exhausted (%u), dropping further draws this frame (UI capacity is reserved)", draw_limit);
                logged = true;
            }
            return numeric_limits<uint32_t>::max();
        }

        uint32_t index = m_draw_data_count++;

        Sb_DrawData& entry = m_draw_data_cpu[index];
        fill_draw_data(entry, transform, transform_previous, material_index, render);

        // the draw data buffer is a single large allocation partitioned into per-frame regions;
        // each frame writes to its own region so there is no write-after-read race with the gpu
        uint32_t global_index = m_frame_resource_index * renderer_max_draw_calls + index;

        if (!m_draw_data_gpu_synced)
        {
            // Scene records are uploaded together before any geometry pass.
            return global_index;
        }
        RHI_Buffer* buffer = GetBuffer(Renderer_Buffer::DrawData);
        if (void* mapped = buffer->GetMappedData())
        {
            // written after the frame's bulk upload (imgui, editor overlays), so the range is reported
            void* dst = static_cast<char*>(mapped) + global_index * sizeof(Sb_DrawData);
            memcpy(dst, &entry, sizeof(Sb_DrawData));
            buffer->MarkDirty(global_index * sizeof(Sb_DrawData), sizeof(Sb_DrawData));
        }
        else
        {
            // Unmapped tables also need to stage overlays appended after the bulk upload.
            if (RHI_Device::IsRecording())
            {
                RHI_CommandList::UpdateBuffer(buffer, global_index * sizeof(Sb_DrawData), sizeof(Sb_DrawData), &entry);
            }
        }

        return global_index;
    }

    void Renderer::UpdateMaterials()
    {
        SP_PROFILE_CPU();
        static vector<Sb_Material> properties;
        if (properties.empty())
        {
            properties.resize(rhi_max_array_size);
        }
        static uint32_t previous_count = 0;
        static bool capacity_warning_logged = false;
        uint32_t count = 0;
        const uint64_t stamp = Material::NewVisitStamp();
        // Materials and textures have independent indices. Share descriptors for reused
        // textures and reserve slot 0 for absent maps, including textureless grass.
        static unordered_map<RHI_Texture*, uint32_t> texture_indices;
        texture_indices.clear();
        if (texture_indices.bucket_count() < 4096)
        {
            texture_indices.reserve(4096);
        }
        uint32_t texture_count = 1;
        // Keep this order in sync with common_resources_buffers.hlsl.
        static constexpr array gpu_texture_types = {
            MaterialTextureType::Color, MaterialTextureType::Normal,
            MaterialTextureType::Emission, MaterialTextureType::Packed
        };
        static_assert(gpu_texture_types.size() * Material::slots_per_texture == 16);

        auto should_decode_as_srgb = [](RHI_Texture* texture)
        {
            if (!texture)
            {
                return false;
            }

            if (texture->GetFlags() & RHI_Texture_Srgb)
            {
                return true;
            }

            if (texture->IsGrayscale())
            {
                return false;
            }

            const RHI_Format format = texture->GetFormat();
            return format == RHI_Format::R8G8B8A8_Unorm ||
                   format == RHI_Format::B8R8G8A8_Unorm ||
                   format == RHI_Format::BC1_Unorm ||
                   format == RHI_Format::BC3_Unorm ||
                   format == RHI_Format::BC7_Unorm;
        };
    
        // everything an entry takes from the material's own properties, the slot and the texture indices are not touched
        auto write_values = [&should_decode_as_srgb](const uint32_t count, Material* material)
        {
            {
                // uv state (tiling, offset, invert, rotation, world_space_uv) intentionally not uploaded here,
                // it is per-render and lives on Sb_DrawData (see WriteDrawData) and Sb_GeometryInfo for rt
                properties[count].local_width           = material->GetProperty(MaterialProperty::WorldWidth);
                properties[count].local_height          = material->GetProperty(MaterialProperty::WorldHeight);
                properties[count].emissive_strength     = material->GetProperty(MaterialProperty::EmissiveFromAlbedo);
                properties[count].color.x               = material->GetProperty(MaterialProperty::ColorR);
                properties[count].color.y               = material->GetProperty(MaterialProperty::ColorG);
                properties[count].color.z               = material->GetProperty(MaterialProperty::ColorB);
                properties[count].color.w               = material->GetProperty(MaterialProperty::ColorA);
                properties[count].roughness             = material->GetProperty(MaterialProperty::Roughness);
                properties[count].metalness             = material->GetProperty(MaterialProperty::Metalness);
                properties[count].normal                = material->GetProperty(MaterialProperty::Normal);
                properties[count].height                = material->GetProperty(MaterialProperty::Height);
                properties[count].anisotropic           = material->GetProperty(MaterialProperty::Anisotropic);
                properties[count].anisotropic_rotation  = material->GetProperty(MaterialProperty::AnisotropicRotation);
                properties[count].clearcoat             = material->GetProperty(MaterialProperty::Clearcoat);
                properties[count].clearcoat_roughness   = material->GetProperty(MaterialProperty::Clearcoat_Roughness);
                properties[count].flake_strength        = material->GetProperty(MaterialProperty::FlakeStrength);
                properties[count].flake_scale           = material->GetProperty(MaterialProperty::FlakeScale);
                properties[count].pearl_strength        = material->GetProperty(MaterialProperty::PearlStrength);
                properties[count].pearl_color.x         = material->GetProperty(MaterialProperty::PearlColorR);
                properties[count].pearl_color.y         = material->GetProperty(MaterialProperty::PearlColorG);
                properties[count].pearl_color.z         = material->GetProperty(MaterialProperty::PearlColorB);
                properties[count].pearl_color.w         = 1.0f;
                properties[count].coat_tint.x           = material->GetProperty(MaterialProperty::CoatTintR);
                properties[count].coat_tint.y           = material->GetProperty(MaterialProperty::CoatTintG);
                properties[count].coat_tint.z           = material->GetProperty(MaterialProperty::CoatTintB);
                properties[count].coat_tint.w           = material->GetProperty(MaterialProperty::CoatTintStrength);
                properties[count].iridescence           = material->GetProperty(MaterialProperty::Iridescence);
                properties[count].iridescence_thickness = material->GetProperty(MaterialProperty::IridescenceThickness);
                {
                    const float emissive_r       = material->GetProperty(MaterialProperty::EmissiveColorR);
                    const float emissive_g       = material->GetProperty(MaterialProperty::EmissiveColorG);
                    const float emissive_b       = material->GetProperty(MaterialProperty::EmissiveColorB);
                    const float emissive_scale   = std::max(material->GetProperty(MaterialProperty::EmissiveIntensity), 0.0f);
                    const bool has_emissive_tint = std::max(std::max(emissive_r, emissive_g), emissive_b) > 0.0f;
                    properties[count].emissive_color.x = (has_emissive_tint ? emissive_r : 1.0f) * emissive_scale;
                    properties[count].emissive_color.y = (has_emissive_tint ? emissive_g : 1.0f) * emissive_scale;
                    properties[count].emissive_color.z = (has_emissive_tint ? emissive_b : 1.0f) * emissive_scale;
                    properties[count].emissive_color.w = has_emissive_tint && emissive_scale > 0.0f ? 1.0f : 0.0f;
                }
                properties[count].ior                   = material->GetProperty(MaterialProperty::Ior);
                properties[count].absorption            = material->GetProperty(MaterialProperty::Absorption);
                properties[count].thickness             = material->GetProperty(MaterialProperty::Thickness);
                properties[count].sheen                 = material->GetProperty(MaterialProperty::Sheen);
                properties[count].sheen_color.x         = material->GetProperty(MaterialProperty::SheenColorR);
                properties[count].sheen_color.y         = material->GetProperty(MaterialProperty::SheenColorG);
                properties[count].sheen_color.z         = material->GetProperty(MaterialProperty::SheenColorB);
                properties[count].sheen_color.w         = material->GetProperty(MaterialProperty::SheenRoughness);
                properties[count].alpha_cutoff          = material->GetProperty(MaterialProperty::AlphaCutoff);
                properties[count].alpha_blend           = material->GetProperty(MaterialProperty::AlphaBlend);
                properties[count].subsurface_scattering = material->GetProperty(MaterialProperty::SubsurfaceScattering);
                {
                    const float radius = std::max(material->GetProperty(MaterialProperty::SubsurfaceRadius), 0.0f);
                    properties[count].subsurface_radius.x = radius * std::max(material->GetProperty(MaterialProperty::SubsurfaceColorR), 0.0f);
                    properties[count].subsurface_radius.y = radius * std::max(material->GetProperty(MaterialProperty::SubsurfaceColorG), 0.0f);
                    properties[count].subsurface_radius.z = radius * std::max(material->GetProperty(MaterialProperty::SubsurfaceColorB), 0.0f);

                    // Older plant materials only specify scattering strength. Give their single-sided
                    // geometry an optical thickness and RGB diffusion distances in metres at upload.
                    // Keep authored profiles and thicknesses independent, without rewriting assets.
                    const bool blade = material->GetProperty(MaterialProperty::IsGrassBlade) != 0.0f;
                    const bool flower = material->GetProperty(MaterialProperty::IsFlower) != 0.0f;
                    if (properties[count].subsurface_scattering > 0.0f &&
                        (blade || flower || material->GetProperty(MaterialProperty::IsFoliage) != 0.0f))
                    {
                        if (radius == 0.0f)
                        {
                            properties[count].subsurface_radius = blade  ? Vector3(0.00014f, 0.00024f, 0.00009f)
                                                                : flower ? Vector3(0.00018f, 0.00018f, 0.00018f)
                                                                         : Vector3(0.00022f, 0.00040f, 0.00013f);
                        }
                        if (properties[count].thickness <= 0.0f)
                        {
                            properties[count].thickness = blade ? 0.00018f : (flower ? 0.00011f : 0.00032f);
                        }
                    }
                }
                properties[count].terrain_blend         = material->GetProperty(MaterialProperty::TerrainBlend);
                properties[count].terrain_blend_sharpness =
                    material->GetProperty(MaterialProperty::TerrainBlendSharpness);
                properties[count].terrain_coating = material->GetProperty(MaterialProperty::TerrainCoating);
                properties[count].terrain_coating_scale = material->GetProperty(MaterialProperty::TerrainCoatingScale);

                // Water encloses a medium even when a generic material defaults to a thin pane.
                properties[count].surface_flags =
                    material->GetProperty(MaterialProperty::ThinWalled) != 0.0f &&
                    material->GetProperty(MaterialProperty::IsWater) == 0.0f ? 1u : 0u;
                properties[count].surface_flags |= material->GetProperty(MaterialProperty::Gltf) == 1.0f ? 2u : 0u;
                properties[count].surface_flags |= material->GetProperty(MaterialProperty::WindAnimation) == 2.0f ? 4u : 0u;
                properties[count].surface_flags |= material->GetProperty(MaterialProperty::IsWater) == 2.0f ? 8u : 0u;
                // bits 8 to 15 hold the retroreflection in steps of 4 cd/lx/m2
                properties[count].surface_flags |= static_cast<uint32_t>(clamp(material->GetProperty(MaterialProperty::Retroreflection) * 0.25f + 0.5f, 0.0f, 255.0f)) << 8;

                // flags describe slot 0 maps (detail/mask maps in slots 1..3 are indexed explicitly by shaders)
                const bool has_packed_slot0 = material->GetTexture(MaterialTextureType::Packed, 0) != nullptr;
                properties[count].flags  = (has_packed_slot0 && material->GetTexture(MaterialTextureType::Height,    0) != nullptr) ? (1U << 0)  : 0;
                properties[count].flags |= (material->GetTexture(MaterialTextureType::Normal,    0) != nullptr) ? (1U << 1)  : 0;
                properties[count].flags |= (material->GetTexture(MaterialTextureType::Color,     0) != nullptr) ? (1U << 2)  : 0;
                properties[count].flags |= (has_packed_slot0 && material->GetTexture(MaterialTextureType::Roughness, 0) != nullptr) ? (1U << 3)  : 0;
                properties[count].flags |= (has_packed_slot0 && material->GetTexture(MaterialTextureType::Metalness, 0) != nullptr) ? (1U << 4)  : 0;
                properties[count].flags |= (material->GetTexture(MaterialTextureType::AlphaMask, 0) != nullptr) ? (1U << 5)  : 0;
                properties[count].flags |= (material->GetTexture(MaterialTextureType::Emission,  0) != nullptr) ? (1U << 6)  : 0;
                properties[count].flags |= (has_packed_slot0 && material->GetTexture(MaterialTextureType::Occlusion, 0) != nullptr) ? (1U << 7)  : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsTerrain)                  ? (1U << 8)  : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::WindAnimation)              ? (1U << 9)  : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::ColorVariationFromInstance) ? (1U << 10) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsGrassBlade)               ? (1U << 11) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsFlower)                   ? (1U << 12) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsWater)                    ? (1U << 13) : 0;
                properties[count].flags |= material->IsTessellated()                                           ? (1U << 14) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::EmissiveFromAlbedo)         ? (1U << 15) : 0;
                properties[count].flags |= material->IsAlphaTested()                                          ? (1U << 16) : 0;
                properties[count].flags |= should_decode_as_srgb(material->GetTexture(MaterialTextureType::Color))    ? (1U << 17) : 0;
                properties[count].flags |= should_decode_as_srgb(material->GetTexture(MaterialTextureType::Emission)) ? (1U << 18) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::MotionBlurRadial)          ? (1U << 19) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsSkidMark)                ? (1U << 20) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsFoliage)                 ? (1U << 21) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsRoadSurface)             ? (1U << 22) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsRoadPaint)               ? (1U << 23) : 0;
                properties[count].flags |= is_pooled_emitter_material(material)                                ? (1U << 24) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::PaintPreset) > 0.0f        ? (1U << 25) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsHair)                    ? (1U << 26) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsGuardrail)               ? (1U << 27) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsRiver)                   ? (1U << 28) : 0;
                properties[count].flags |= material->GetProperty(MaterialProperty::IsRoadShoulder)            ? (1U << 29) : 0;
                // Recognize the skin microstructure and region maps independently of the
                // weather preset. Face masks are RGBA, hand masks use a BC5 normal slot.
                const bool hair = material->GetProperty(MaterialProperty::IsHair) != 0.0f;
                const bool layered_skin = properties[count].subsurface_scattering > 0.0f && material->GetProperty(MaterialProperty::SubsurfaceRadius) > 0.0f &&
                    !hair && !material->GetProperty(MaterialProperty::IsFoliage) &&
                    material->GetTexture(MaterialTextureType::Normal, 0) && material->GetTexture(MaterialTextureType::Normal, 1) &&
                    (material->GetTexture(MaterialTextureType::Normal, 3) ||
                     (material->GetTexture(MaterialTextureType::Normal, 2) && material->GetTexture(MaterialTextureType::Color, 3)));
                properties[count].flags |= layered_skin ? (1U << 30) : 0;
                // Wet skin and hair already tighten their own lobes through roughness.
                // Adding varnish would also switch off dual-lobe skin shading.
                if (layered_skin || hair)
                    properties[count].clearcoat = 0.0f;
                // keep in sync with Surface struct in common_structs.hlsl
            }
        };

        // the subsurface pass is a full screen dispatch, it only runs while some uploaded material diffuses light
        auto refresh_subsurface_profiles = [](const uint32_t material_count)
        {
            bool present = false;
            for (uint32_t i = 0; i < material_count && !present; i++)
            {
                const Sb_Material& entry = properties[i];
                present = entry.subsurface_scattering > 0.0f && max(max(entry.subsurface_radius.x, entry.subsurface_radius.y), entry.subsurface_radius.z) > 0.0f;
            }
            m_pass_state.subsurface_profiles_present = present;
        };

        // a brake lamp easing or a paint edit moves numbers inside entries that already exist, the slots and the textures
        // stand as the last full upload left them, so only those entries are written, runs of neighbours go up in one copy
        if (!material_values_to_upload.empty())
        {
            static vector<uint32_t> indices;
            indices.clear();
            for (Material* material : material_values_to_upload)
            {
                write_values(material->GetIndex(), material);
                indices.push_back(material->GetIndex());
            }
            sort(indices.begin(), indices.end());

            RHI_Buffer* buffer        = Renderer::GetBuffer(Renderer_Buffer::MaterialParameters);
            const uint64_t stride     = buffer->GetStride();
            constexpr uint32_t bridge = 8;
            for (size_t first = 0; first < indices.size();)
            {
                size_t last = first;
                while (last + 1 < indices.size() && indices[last + 1] - indices[last] <= bridge)
                {
                    last++;
                }
                RHI_CommandList::UpdateBuffer(buffer, indices[first] * stride, (indices[last] - indices[first] + 1) * stride, &properties[indices[first]]);
                first = last + 1;
            }
            refresh_subsurface_profiles(previous_count);
            return;
        }

        auto update_material = [&count, &write_values, &texture_count, stamp](Material* material)
        {
            if (!material->Visit(stamp))
            {
                return;
            }

            if (count >= rhi_max_array_size)
            {
                material->SetIndex(0);
                if (!capacity_warning_logged)
                {
                    SP_LOG_ERROR("material bindless capacity exceeded, overflowing materials will use index 0");
                    capacity_warning_logged = true;
                }
                return;
            }

            write_values(count, material);
    
            // textures
            {
                const auto bindings = material->GetTextureBindings();
                for (uint32_t type = 0; type < gpu_texture_types.size(); type++)
                {
                    const MaterialTextureType texture_type = gpu_texture_types[type];

                    for (uint32_t slot = 0; slot < Material::slots_per_texture; slot++)
                    {
                        const auto& binding = bindings[static_cast<uint32_t>(texture_type) * Material::slots_per_texture + slot];
                        RHI_Texture* texture = binding.get();
                        if (!texture)
                            continue;

                        auto it = texture_indices.find(texture);
                        if (it == texture_indices.end())
                        {
                            if (texture_count >= rhi_max_array_size)
                            {
                                if (!capacity_warning_logged)
                                {
                                    SP_LOG_ERROR("material texture descriptor capacity exceeded");
                                    capacity_warning_logged = true;
                                }
                                continue;
                            }
                            it = texture_indices.emplace(texture, texture_count).first;
                            m_bindless_textures[texture_count++] = texture;
                            state().bindless_texture_owners.push_back(binding);
                        }
                        properties[count].texture_indices[type * Material::slots_per_texture + slot] = it->second;
                    }
                }
            }
    
            material->SetIndex(count);
            material_slot_owners[count] = material->GetObjectId();

            ++count;
        };
    
        // slots past the previous upload were never written since their last reset
        fill(properties.begin(), properties.begin() + previous_count, Sb_Material{});
        m_bindless_textures.fill(nullptr);
        state().bindless_texture_owners.clear();

        // terrain goes first so the enabled layers land as one contiguous block, the surface
        // material then only has to carry the base index and the shader can walk the rest
        // a layer whose folder was missing has a null material and is simply skipped, its weight
        // redistributes across the layers that do exist
        if (m_pass_state.terrain_enabled && m_pass_state.terrain.surface)
        {
            const TerrainParams& terrain = m_pass_state.terrain;

            uint32_t layer_base  = count;
            uint32_t layer_count = 0;
            for (uint32_t i = 0; i < terrain_layer_max; i++)
            {
                Material* layer = terrain.layer_materials[i];
                if (!layer || terrain.layer_rules[i].weight_bias <= 0.0f)
                {
                    continue;
                }

                const uint32_t index_before = count;
                update_material(layer);
                if (count == index_before)
                {
                    // already registered through an entity, which would break contiguity
                    continue;
                }

                const TerrainLayerRule& rule = terrain.layer_rules[i];
                Sb_Material& entry           = properties[index_before];

                entry.terrain_slope_range         = Vector2(rule.slope_min * math::deg_to_rad, rule.slope_max * math::deg_to_rad);
                entry.terrain_height_range        = Vector2(rule.height_min, rule.height_max);
                entry.terrain_curvature_influence = rule.curvature_influence;
                entry.terrain_flow_influence      = rule.flow_influence;
                entry.terrain_occlusion_influence = rule.occlusion_influence;
                entry.terrain_insolation_influence= rule.insolation_influence;
                entry.terrain_wear_influence      = rule.wear_influence;
                entry.terrain_deposition_influence= rule.deposition_influence;
                entry.terrain_talus_influence     = rule.talus_influence;
                entry.terrain_weight_bias         = rule.weight_bias;
                entry.terrain_tiling_scale        = rule.tiling_scale;
                entry.terrain_blend_contrast      = rule.blend_contrast;
                entry.terrain_porosity            = rule.porosity;
                entry.terrain_macro_strength      = rule.macro_strength;
                entry.terrain_flags               = rule.flags & ~static_cast<uint32_t>(TerrainLayerFlags_Pom);
                // on a layer these two are the rule's, height is the relief in metres the parallax march carves
                entry.normal                      = rule.normal_strength;
                entry.height                      = rule.parallax;
                if (rule.parallax > 0.0f)
                    entry.terrain_flags |= TerrainLayerFlags_Pom;
                if (rule.surface_cover)
                    entry.terrain_flags |= TerrainLayerFlags_Cover;
                if (rule.sand)
                    entry.terrain_flags |= TerrainLayerFlags_Sand;
                if (rule.clearing)
                    entry.terrain_flags |= TerrainLayerFlags_Clearing;

                layer_count++;
            }

            // the surface material follows the block, its own entry points back at the base
            const uint32_t surface_index = count;
            update_material(terrain.surface);
            if (count != surface_index)
            {
                Sb_Material& entry = properties[surface_index];

                // the mapping is authored in terrain local xz and the shader samples with world xz,
                // same shift the height mapping and the grass get, or the biomes slide off the ground
                Vector4 world_mapping = terrain.world_mapping;
                if (Terrain* terrain_component = Terrain::FindActive())
                {
                    if (Entity* entity = terrain_component->GetEntity())
                    {
                        const Vector3 translation = entity->GetMatrix().GetTranslation();
                        world_mapping.x += translation.x;
                        world_mapping.y += translation.z;
                    }
                }

                entry.terrain_world_mapping = world_mapping;
                entry.terrain_sea_level     = terrain.sea_level;
                entry.terrain_snow_level    = terrain.snow_level;
                entry.terrain_layer_base    = layer_base;
                entry.terrain_layer_count   = layer_count;
                entry.terrain_layer_stride  = 1;
                entry.terrain_snow_amount   = terrain.snow_amount;
                entry.terrain_wetness       = terrain.wetness;
                entry.terrain_flags         = (terrain.map_a && terrain.map_b) ? TerrainLayerFlags_HasMaps : 0u;

                // quality rides in the bits above the flag range, 1 to 4 layers per pixel, and the
                // debug view sits above that, see terrain_layer_quality in shared_buffers.h
                entry.terrain_flags |= (min(max(terrain.quality, 1u), 4u) << 8);
                entry.terrain_flags |= (min(terrain.debug_view, 15u) << 12);
            }
        }

        // The change scan already gathered these in first-use order from the same render view.
        for (Material* material : GetSceneMaterials())
            update_material(material);
        for (Entity* entity : secondary_render_entities)
        {
            if (Material* material = entity->GetComponent<Render>()->GetMaterial())
            {
                update_material(material);
            }
        }

        // a gpu scatter material is not attached to any entity, register it here so it lands in the
        // bindless table and material_index can be pushed into the scatter raster passes via the push constant
        for (const PassState::GpuScatterSlot& slot : m_pass_state.gpu_scatter)
        {
            if (slot.enabled && slot.material)
            {
                update_material(slot.material);
            }
        }

        previous_count = count;
        refresh_subsurface_profiles(count);
        RHI_Buffer* buffer = Renderer::GetBuffer(Renderer_Buffer::MaterialParameters);
        RHI_CommandList::UpdateBuffer(buffer, 0, buffer->GetStride() * max(count, 1u), &properties[0]);
    }

    void Renderer::UpdateLights()
    {
        static uint32_t prev_light_count = 0;

        m_count_active_lights         = 0;
        uint32_t volumetric_count     = 0;
        Light* first_directional      = nullptr;
        static array<uint32_t, rhi_max_array_size> volumetric_indices;
        const uint32_t shadow_groups = view().frame.options & frame_option::rt_shadows;
        const bool path_traced      = IsRestirActive() || IsPathTracingActive();
        const bool use_shadow_atlas = shadow_groups == 0 && !path_traced;
        const bool path_local       = (view().frame.options & frame_option::path_local_shadows) != 0;
        Camera* camera = Renderer::GetViewCamera();
        const Vector3 camera_pos = camera ? camera->GetEntity()->GetPosition() : Vector3::Zero;
    
        auto fill_light = [&](Light* light_component)
        {
            const uint32_t index = m_count_active_lights++;
            
            light_component->SetIndex(index);
            Sb_Light& light_buffer_entry = m_bindless_lights[index];

            // distance based lod, directional lights are always considered effective
            // a light the atlas ran out of room for has undefined slices, sampling them would read another light's depth
            const uint32_t slice_count  = light_component->GetSliceCount();
            const bool directional      = light_component->GetLightType() == LightType::Directional;
            const uint32_t shadow_group = directional ? frame_option::rt_sun_shadows : frame_option::rt_local_shadows;
            // Keep illumination in both groups. Only the sun in slot zero owns the directional mask.
            const bool trace_light = (shadow_groups & shadow_group) != 0 && (!directional || index == 0);
            // The fog and foliage passes consume these flags even with a path tracer active.
            const bool enabled = path_traced ? (directional || path_local) : (use_shadow_atlas || trace_light);
            bool shadows_effective = light_component->IsShadowEffective() && enabled;
            if (shadows_effective && use_shadow_atlas)
            {
                for (uint32_t i = 0; i < slice_count; i++)
                {
                    if (!light_component->GetAtlasRectangle(i).IsDefined())
                    {
                        shadows_effective = false;
                        break;
                    }
                }
            }
            const bool volumetric_effective = light_component->IsVolumetricEffective();

            const bool has_screen_space_shadows                  = light_component->GetLightType() == LightType::Directional &&
                                                                    shadows_effective &&
                                                                    light_component->GetFlag(LightFlags::ShadowsScreenSpace);

            light_buffer_entry.screen_space_shadow_slice_index   = has_screen_space_shadows ? light_component->GetScreenSpaceShadowsSliceIndex() : 0;
            light_buffer_entry.intensity                         = light_component->GetIntensityRadiometric();
            light_buffer_entry.range                             = light_component->GetRange();
            light_buffer_entry.angle                             = light_component->GetAngle();
            light_buffer_entry.color                             = light_component->GetColorEffective();
            light_buffer_entry.position                          = light_component->GetEntity()->GetPosition();
            light_buffer_entry.direction                         = light_component->GetEntity()->GetForward();
            light_buffer_entry.direction_right                   = light_component->GetEntity()->GetRight();
            light_buffer_entry.area_width                        = light_component->GetAreaWidth();
            light_buffer_entry.area_height                       = light_component->GetAreaHeight();
            if (light_component->GetLightType() == LightType::Area)
            {
                // The frame is constant for every receiver, even for a moving panel.
                light_buffer_entry.direction_right.Normalize();
                light_buffer_entry.area_up = Vector3::Cross(light_buffer_entry.direction, light_buffer_entry.direction_right).Normalized();
                light_buffer_entry.area_radius = 0.5f * Vector2(light_buffer_entry.area_width, light_buffer_entry.area_height).Length();
            }
            if (light_component->GetLightType() == LightType::Spot)
            {
                const float angle = lighting::lighting_spot_half_angle(light_buffer_entry.angle);
                light_buffer_entry.spot_cos_outer = std::cos(angle);
                light_buffer_entry.spot_angle_scale = 1.0f / max(0.000001f, std::cos(angle * 0.9f) - light_buffer_entry.spot_cos_outer);
            }
            const uint64_t light_identity = light_component->GetEntity()->GetObjectId();
            light_buffer_entry.identity_low = static_cast<uint32_t>(light_identity);
            light_buffer_entry.identity_high = static_cast<uint32_t>(light_identity >> 32u);
            light_buffer_entry.flags                             = 0;
            light_buffer_entry.flags                            |= light_component->GetLightType() == LightType::Directional ? (1 << 0) : 0;
            light_buffer_entry.flags                            |= light_component->GetLightType() == LightType::Point       ? (1 << 1) : 0;
            light_buffer_entry.flags                            |= light_component->GetLightType() == LightType::Spot        ? (1 << 2) : 0;
            light_buffer_entry.flags                            |= shadows_effective                                         ? (1 << 3) : 0;
            light_buffer_entry.flags                            |= has_screen_space_shadows                                  ? (1 << 4) : 0;
            light_buffer_entry.flags                            |= volumetric_effective                                      ? (1 << 5) : 0;
            light_buffer_entry.flags                            |= light_component->GetLightType() == LightType::Area        ? (1 << 6) : 0;
            light_buffer_entry.flags                            |= (light_component->GetIesSlot() & 0xFFu) << 16;
            light_buffer_entry.flags                            |= light_component->GetFlag(LightFlags::NoFlare)              ? (1 << 11) : 0;
            // bit 7 is set by the caller for flare-only lights past draw distance

            // compact volumetric index list, slot 0 is skipped because the sun is already evaluated unconditionally
            if (volumetric_effective && index > 0 && volumetric_count < rhi_max_array_size)
            {
                // Bits 24-31 fade only the air scattering over the last fifth of the
                // light's budget. Keep surface lighting and the IES slot untouched.
                const float budget = min(light_component->GetVolumetricDistance(), light_component->GetDrawDistance());
                if (budget > 0.0f && light_component->GetLightType() != LightType::Directional)
                {
                    const float t = clamp((Vector3::Distance(camera_pos, light_buffer_entry.position) / budget - 0.8f) * 5.0f, 0.0f, 1.0f);
                    light_buffer_entry.flags |= static_cast<uint32_t>(255.0f * t * t * (3.0f - 2.0f * t) + 0.5f) << 24;
                }
                volumetric_indices[volumetric_count++] = index;
            }

            // shadow matrices and atlas rectangles are only sampled when shadows_effective is set
            if (shadows_effective)
            {
                for (uint32_t i = 0; i < slice_count; i++)
                {
                    light_buffer_entry.transform[i]         = light_component->GetViewProjectionMatrix(i);
                    light_buffer_entry.atlas_offsets[i]     = light_component->GetAtlasOffset(i);
                    light_buffer_entry.atlas_scales[i]      = light_component->GetAtlasScale(i);
                    const math::Rectangle& rect             = light_component->GetAtlasRectangle(i);
                    light_buffer_entry.atlas_texel_sizes[i] = rect.IsDefined() ? Vector2(1.0f / rect.width, 1.0f / rect.height) : Vector2::Zero;
                }
                for (uint32_t i = slice_count; i < 6; i++)
                {
                    light_buffer_entry.atlas_offsets[i]     = Vector2::Zero;
                    light_buffer_entry.atlas_scales[i]      = Vector2::Zero;
                    light_buffer_entry.atlas_texel_sizes[i] = Vector2::Zero;
                }
            }
        };
    
        // directional light always goes in slot 0
        for (Entity* entity : light_entities())
        {
            if (!is_secondary_view_entity(entity))
            {
                continue;
            }
            if (Light* light_component = entity->GetComponent<Light>())
            {
                if (light_component->GetLightType() == LightType::Directional)
                {
                    first_directional = light_component;
    
                    // slot 0 is always the sun, even if disabled
                    fill_light(light_component);
                    if (!light_component->GetEntity()->GetActive())
                    {
                        m_bindless_lights[0].intensity = 0.0f;
                    }
                    break;
                }
            }
        }

        // shaders and local shadow/cluster passes reserve slot 0 for the directional sun and iterate local lights from slot 1
        if (!first_directional && !light_entities().empty())
        {
            Sb_Light& sun         = m_bindless_lights[0];
            sun                   = Sb_Light();
            sun.direction         = Vector3(0.0f, -1.0f, 0.0f);
            sun.direction_right   = Vector3(1.0f, 0.0f, 0.0f);
            sun.flags             = 1 << 0; // directional, zero intensity
            m_count_active_lights = 1;
        }
    
        // remaining lights
        const float flare_max_distance = 2000.0f; // flare-only lights stay visible this far past the lighting draw distance
        const float flare_max_distance_sq = flare_max_distance * flare_max_distance;
        // Indirect transport can reach lights outside the camera frustum and
        // raster draw distance. Keep their physical range, but not camera culling.
        const bool retain_transport_lights = cvar_restir_pt.GetValueAs<bool>() || IsPathTracingActive();

        // Collect flare-only distant lights separately so active shading lights occupy
        // a contiguous prefix [0, m_count_shading_lights) and RT reflection / transparent
        // passes do not iterate over hundreds of distant 2 km flare-only streetlights.
        static vector<Light*> flare_only_lights;
        flare_only_lights.clear();
        // every bounce ray walks its lights one by one, a street of lamps far away adds nothing to it but time
        const float bounce_light_distance = 150.0f;
        static vector<Light*> far_lights;
        far_lights.clear();

        for (Entity* entity : light_entities())
        {
            if (!is_secondary_view_entity(entity))
            {
                continue;
            }
            if (Light* light_component = entity->GetComponent<Light>())
            {
                if (light_component == first_directional)
                {
                    continue;
                }
    
                light_component->SetIndex(numeric_limits<uint32_t>::max());
    
                if (!light_component->GetEntity()->GetActive())
                {
                    continue;
                }
    
                if (light_component->GetIntensityRadiometric() <= 0.0f)
                {
                    continue;
                }

                if (m_count_active_lights >= rhi_max_array_size)
                {
                    continue;
                }

                const bool within_draw_distance = retain_transport_lights || light_component->IsActiveByDistance();
                if (!within_draw_distance)
                {
                    // past lighting draw distance, keep the light only for distant coronas
                    if (flare_max_distance <= 0.0f || !camera || light_component->GetFlag(LightFlags::NoFlare))
                    {
                        continue;
                    }

                    const float distance_sq = Vector3::DistanceSquared(light_component->GetEntity()->GetPosition(), camera_pos);
                    if (distance_sq > flare_max_distance_sq)
                    {
                        continue;
                    }

                    // point test so a tiny lighting aabb does not frustum-cull a visible distant bulb
                    const Vector3 light_pos = light_component->GetEntity()->GetPosition();
                    const BoundingBox flare_bounds(light_pos - Vector3(1.0f, 1.0f, 1.0f), light_pos + Vector3(1.0f, 1.0f, 1.0f));
                    if (!camera->IsInViewFrustum(flare_bounds))
                    {
                        continue;
                    }

                    flare_only_lights.push_back(light_component);
                    continue;
                }
    
                if (!retain_transport_lights && camera && !camera->IsInViewFrustum(light_component->GetBoundingBox()))
                {
                    continue;
                }
    
                if (camera && !retain_transport_lights)
                {
                    const float reach = bounce_light_distance + light_component->GetRange();
                    if (Vector3::DistanceSquared(light_component->GetEntity()->GetPosition(), camera_pos) > reach * reach)
                    {
                        far_lights.push_back(light_component);
                        continue;
                    }
                }

                fill_light(light_component);
            }
        }

        m_count_bounce_lights = m_count_active_lights;
        for (Light* light_component : far_lights)
        {
            if (m_count_active_lights >= rhi_max_array_size)
            {
                break;
            }
            fill_light(light_component);
        }

        m_count_shading_lights = m_count_active_lights;
        for (Light* light_component : flare_only_lights)
        {
            if (m_count_active_lights >= rhi_max_array_size)
            {
                break;
            }
            fill_light(light_component);
            m_bindless_lights[light_component->GetIndex()].flags |= (1u << 7);
        }

        // nrd sigma has one history per slot, pick the strongest visible nearby local shadowed lights
        if ((shadow_groups & frame_option::rt_local_shadows) != 0)
        {
            Camera* shadow_camera = GetViewCamera();
            const Vector3 shadow_cam_pos = shadow_camera ? shadow_camera->GetEntity()->GetPosition() : Vector3::Zero;
            uint32_t chosen[nrd_local_shadow_max];
            float scores[nrd_local_shadow_max];
            uint32_t chosen_count = 0;
            for (uint32_t i = 1; i < m_count_shading_lights; i++)
            {
                const uint32_t flags = m_bindless_lights[i].flags;
                if ((flags & (1u << 3)) == 0 || (flags & (1u << 0)) != 0)
                {
                    continue;
                }

                const Vector3 pos = m_bindless_lights[i].position;
                const float range = m_bindless_lights[i].range;
                if (shadow_camera && range > 0.0f)
                {
                    const Vector3 ext(range, range, range);
                    if (!shadow_camera->IsInViewFrustum(math::BoundingBox(pos - ext, pos + ext)))
                    {
                        continue;
                    }
                }

                const float dist_sq = Vector3::DistanceSquared(pos, shadow_cam_pos);
                float score = m_bindless_lights[i].intensity / max(dist_sq, 4.0f);
                if (flags & (1u << 6))
                {
                    score *= 100.0f;
                }

                uint32_t insert = chosen_count;
                for (uint32_t s = 0; s < chosen_count; s++)
                {
                    if (score > scores[s])
                    {
                        insert = s;
                        break;
                    }
                }

                if (insert >= nrd_local_shadow_max)
                {
                    continue;
                }

                uint32_t last = min(chosen_count, static_cast<uint32_t>(nrd_local_shadow_max) - 1);
                for (uint32_t s = last; s > insert; s--)
                {
                    chosen[s] = chosen[s - 1];
                    scores[s] = scores[s - 1];
                }
                chosen[insert] = i;
                scores[insert] = score;
                if (chosen_count < nrd_local_shadow_max)
                {
                    chosen_count++;
                }
            }

            for (uint32_t s = 0; s < chosen_count; s++)
            {
                m_bindless_lights[chosen[s]].flags |= (s + 1) << 8;
            }
        }

        // Keep the empty editor usable before a world is loaded. An empty visible-light list
        // in an authored world is legitimate (all lights may be culled, disabled or absent).
        // Adding an unshadowed sun there lights enclosed dark rooms and changes the sky as
        // the camera turns away from the last visible local light.
        if (World::GetFilePath().empty() && light_entities().empty() &&
            !first_directional && m_count_active_lights == 0)
        {
            Sb_Light& sun         = m_bindless_lights[0];
            sun.color             = Color(1.0f, 1.0f, 1.0f, 1.0f);
            sun.intensity         = 85000.0f / lighting::lighting_luminous_efficacy;
            sun.direction         = Vector3(0.35f, -0.82f, -0.45f).Normalized();
            sun.direction_right   = Vector3(0.79f, 0.0f, 0.61f).Normalized();
            sun.flags             = 1 << 0; // directional, deliberately without shadows or volumetrics
            m_count_active_lights  = 1;
            m_count_shading_lights = 1;
            m_count_bounce_lights  = 1;
        }

        // gpu upload
        RHI_Buffer* buffer = GetBuffer(Renderer_Buffer::LightParameters);


        // Slot 0 is also read directly by the sky and primary-light shaders. Clear it on
        // the GPU when the last light disappears instead of leaving the previous sun live.
        if (m_count_active_lights == 0)
        {
            m_bindless_lights[0] = Sb_Light();
            // Atmosphere shaders still use this direction even at zero intensity.
            m_bindless_lights[0].direction       = Vector3(0.0f, -1.0f, 0.0f);
            m_bindless_lights[0].direction_right = Vector3(1.0f, 0.0f, 0.0f);
        }
        // Preserve reservoir confidence fading when the primary light count changes.
        // Secondary views upload studio lights independently of the primary view.
        if (cvar_restir_pt.GetValueAs<bool>() && !secondary_render_root_active)
        {
            static uint32_t previous_light_count = 0;
            const uint32_t count = max(m_count_active_lights, 1u);
            if (previous_light_count != count)
            {
                m_pass_state.restir.history_fade_frames = restir_history_fade_frames;
            }
            previous_light_count = count;
        }
        RHI_CommandList::UpdateBuffer(buffer, 0, buffer->GetStride() * max(m_count_active_lights, 1u), &m_bindless_lights[0]);

        // upload the compact volumetric light index list, count flows through buffer_frame.volumetric_light_count
        m_volumetric_light_count = volumetric_count;
        if (volumetric_count > 0)
        {
            RHI_Buffer* vol_buffer = GetBuffer(Renderer_Buffer::VolumetricLightIndices);
            RHI_CommandList::UpdateBuffer(vol_buffer, 0, vol_buffer->GetStride() * volumetric_count, &volumetric_indices[0]);
        }

        // clear only slots that fell off the end since last frame
        for (uint32_t i = m_count_active_lights; i < prev_light_count; i++)
        {
            m_bindless_lights[i] = Sb_Light();
        }
        prev_light_count = m_count_active_lights;

        UploadDistantLamps();
        UploadDistantCars();
    }

    void Renderer::UpdateBoundingBoxes()
    {
        SP_ASSERT(m_draw_calls_prepass_count + m_indirect_render_count <= renderer_max_aabbs);
        // the slots were written by draw preparation, prepass draws first, then one per indirect render,
        // the indirect slot is the one its draw records carry in aabb_index, so the cull shader reads it

        // upload covers both the prepass region and the trailing indirect region, the indirect aabb slots start at m_draw_calls_prepass_count
        const uint32_t total_aabb_count = m_draw_calls_prepass_count + m_indirect_render_count;
        if (total_aabb_count > 0)
        {
            RHI_Buffer* buffer         = GetBuffer(Renderer_Buffer::AABBs);
            uint32_t frame_byte_offset = m_frame_resource_index * renderer_max_aabbs * static_cast<uint32_t>(sizeof(Sb_Aabb));
            uint32_t upload_size       = static_cast<uint32_t>(sizeof(Sb_Aabb)) * total_aabb_count;
            RHI_CommandList::UpdateBuffer(buffer, frame_byte_offset, upload_size, &m_bindless_aabbs[0]);
        }
    }

    void Renderer::UpdateDrawCalls_ResetCounts()
    {
        m_decal_data.clear();
        m_decal_ranges.clear();
        m_draw_call_count           = 0;
        m_draw_calls_prepass_count  = 0;
        m_draw_data_count           = 0;
        m_draw_data_gpu_synced      = false;
        m_indirect_draw_count           = 0;
        m_indirect_render_count         = 0;
        m_has_alpha_indirect            = false;
        m_has_impostor_indirect         = false;
        m_cull_task_count               = 0;
        m_transparents_present          = false;
        m_water_present                 = false;
        m_non_ocean_water_present       = false;
        m_water_visibility_boxes.clear();
        m_forward_transparents_present  = false;
        m_tessellated_draws.clear();
        m_tessellated_gpu_culled    = false;
    }

    void Renderer::UpdateDrawCalls_CollectAndSort()
    {
        SP_PROFILE_CPU();
        // Ray-traced shadows use the TLAS exclusively. Raster casters are
        // only needed for the shadow-map fallback (including secondary views).
        const bool shadow_maps_required = !IsRayTracedShadowsActive() && !IsRestirActive() && !IsPathTracingActive() && !GetViewLightEntities().empty();
        const Vector3 cull_camera_position = GetViewCamera() ? GetViewCamera()->GetEntity()->GetPosition() : Vector3::Zero;
        auto needs_shadow_caster = [&](const RenderSceneData& data)
        {
            return shadow_maps_required && (data.flags & RenderFlags::CastsShadows) &&
                Vector3::DistanceSquared(cull_camera_position,
                    data.bounding_box.GetClosestPoint(cull_camera_position)) <= data.max_distance_shadow * data.max_distance_shadow;
        };
        // the gpu culls tessellated draws itself, so they are kept off screen too
        const bool tessellation_gpu_driven = cvar_tessellation_gpu_driven.GetValueAs<bool>();
        const bool show_text_3d = cvar_text_3d.GetValueAs<bool>();
        const bool is_secondary_view = IsSecondaryViewActive();
        auto is_gpu_culled_tessellated = [tessellation_gpu_driven](const Material* material)
        {
            return tessellation_gpu_driven && material->IsTessellated() && !material->IsTransparent();
        };

        // Candidates are classified on the workers, so the serial staging below reads one compact list.
        enum : uint8_t
        {
            candidate_drawn       = 1 << 0, // visible, or kept off screen for a shadow cascade or the gpu tessellation cull
            candidate_decals      = 1 << 1, // receiver data is staged even off screen, a reflection may still see it
            candidate_grouped     = 1 << 2, // shares one motion blur stencil value with its group (all wheel parts)
            candidate_radial_blur = 1 << 3, // visible non-instanced grouped or moving render eligible for radial blur hubs
            candidate_ocean_hull  = 1 << 4
        };
        struct Candidate
        {
            Render* render = nullptr;
            uint8_t flags  = 0;
        };
        struct Candidates
        {
            vector<Candidate> renders;
            vector<Render*> non_ocean_waters;
            bool transparent         = false;
            bool water               = false;
            bool forward_transparent = false;
        };
        static array<Candidates, 32> batches;
        for (auto& batch : batches)
        {
            batch.renders.clear();
            batch.non_ocean_waters.clear();
            batch.transparent         = false;
            batch.water               = false;
            batch.forward_transparent = false;
        }
        const auto& entries = render_scene_data();
        const Entity* ocean_entity = m_pass_state.ocean ? m_pass_state.ocean->GetEntity() : nullptr;
        SP_PROFILE_CPU_START("draw_collect");
        const uint32_t jobs = entries.size() >= 256 ? static_cast<uint32_t>(batches.size()) : 1u;
        auto collect = [&](uint32_t first, uint32_t last)
        {
            auto& batch = batches[first];
            const size_t end = entries.size() * last / jobs;
            for (size_t i = entries.size() * first / jobs; i < end; ++i)
            {
                prefetch_scene_data(entries, i + 8, end);
                const RenderSceneData& data = *entries[i];
                if (!data.active.load(memory_order_relaxed) || !data.mesh || !data.material) continue;
                if (!show_text_3d && (data.flags & RenderFlags::IsText3D)) continue;
                const bool hide_primary   = !is_secondary_view && (data.flags & RenderFlags::ExcludeFromPrimaryCamera);
                const bool camera_visible = data.is_visible && !hide_primary;
                const bool drawn = camera_visible || needs_shadow_caster(data) ||
                    (!hide_primary && is_gpu_culled_tessellated(data.material));
                if (!drawn && (!data.has_decals || !data.instances.empty())) continue;
                // Only touch the mesh for surviving draws. Meshes published after
                // this frame's geometry upload remain deferred to the next frame.
                if (!data.mesh->IsGpuResident()) continue;
                Render* render = data.render;
                Material* material = data.material;
                uint8_t flags      = 0;
                if (drawn)
                {
                    flags |= candidate_drawn;
                }
                if (data.instances.empty() && (data.flags & RenderFlags::OceanHull))
                {
                    flags |= candidate_ocean_hull;
                }
                if (data.instances.empty() && data.has_decals)
                {
                    flags |= candidate_decals;
                }
                if (render->GetMotionBlurGroup())
                {
                    flags |= candidate_grouped;
                }
                if (camera_visible && data.instances.empty() &&
                    ((flags & candidate_grouped) || &data.entity->GetMatrix() != &data.entity->GetMatrixPrevious()))
                {
                    flags |= candidate_radial_blur;
                }
                // off screen glass would push the reflection trace behind lighting for nothing
                if (camera_visible && material->IsTransparent() && material->GetProperty(MaterialProperty::IsSkidMark) == 0.0f)
                {
                    const bool is_water = material->GetProperty(MaterialProperty::IsWater) != 0.0f;
                    batch.transparent         = true;
                    batch.water              |= is_water;
                    if (is_water)
                    {
                        if (data.entity != ocean_entity)
                        {
                            batch.non_ocean_waters.push_back(render);
                        }
                    }
                    batch.forward_transparent |= !is_water;
                }
                batch.renders.push_back({ render, flags });
            }
        };
        if (jobs == 1) collect(0, 1);
        else ThreadPool::ParallelLoop(collect, jobs);
        SP_PROFILE_CPU_END();

        SP_PROFILE_CPU_START("draw_stage");
        // Merge in source order so capacity limits choose the same geometry. Only decal
        // receivers and motion groups touch shared staging here.
        // Motion IDs must be assigned before either CPU or indirect draw records are written.
        // Normal finite half-float patterns encode 30719 IDs exactly; overflow stays unclassified.
        // Groups take the first IDs, every other draw takes a unique one after them in the write below.
        constexpr uint32_t motion_id_max     = 30719;
        constexpr uint32_t motion_id_ungrouped = UINT32_MAX;
        uint32_t motion_group_count = 0;
        pmr::unordered_map<uint64_t, uint32_t> motion_groups(FrameAllocator::GetResource());
        auto& accepted = frame_render_candidates;
        static vector<uint32_t> accepted_motion;
        accepted.clear();
        accepted_motion.clear();
        frame_radial_blur_candidates.clear();
        auto& frame = Renderer::view().frame;
        frame.ocean_hull_count = 0;
        Camera* vis_camera = GetViewCamera();
        const Terrain* terrain = m_pass_state.ocean ? Terrain::FindActive() : nullptr;
        auto add_water_box = [&](const BoundingBox& box)
        {
            if (vis_camera && !vis_camera->IsInViewFrustum(box))
                return;

            // If the visibility buffer fills, render water conservatively.
            if (m_water_visibility_boxes.size() >= 2 * renderer_max_water_visibility_boxes)
            {
                m_non_ocean_water_present = true;
                return;
            }
            const Vector3& bmin = box.GetMin();
            const Vector3& bmax = box.GetMax();
            m_water_visibility_boxes.emplace_back(bmin.x, bmin.y, bmin.z, 0.0f);
            m_water_visibility_boxes.emplace_back(bmax.x, bmax.y, bmax.z, 0.0f);
        };
        for (const auto& batch : batches)
        {
            m_transparents_present         |= batch.transparent;
            m_water_present                |= batch.water;
            m_forward_transparents_present |= batch.forward_transparent;
            for (Render* water_render : batch.non_ocean_waters)
            {
                if (m_non_ocean_water_present)
                    break;
                Entity* water_entity = water_render->GetEntity();
                if (terrain && water_entity)
                {
                    const auto bounds = terrain->GetRiverBounds(water_entity->GetObjectId());
                    if (!bounds.empty())
                    {
                        const Matrix& transform = water_entity->GetMatrix();
                        for (const BoundingBox& section : bounds)
                            add_water_box(section * transform);
                        continue;
                    }
                }
                Spline* spline = water_entity ? water_entity->GetComponent<Spline>() : nullptr;
                if (spline)
                {
                    const vector<Vector3> points = spline->GetControlPoints();
                    if (points.size() >= 2)
                    {
                        const float half_w = max(spline->GetRoadWidth(), spline->GetRoadWidthEnd()) * 0.5f + 2.5f;
                        const Vector3 pad(half_w, 2.0f, half_w);
                        for (size_t s = 0; s + 1 < points.size(); ++s)
                        {
                            const Vector3 seg_min = Vector3::Min(points[s], points[s + 1]) - pad;
                            const Vector3 seg_max = Vector3::Max(points[s], points[s + 1]) + pad;
                            add_water_box(BoundingBox(seg_min, seg_max));
                            if (m_non_ocean_water_present)
                                break;
                        }
                        continue;
                    }
                }
                add_water_box(water_render->GetBoundingBox());
            }
            for (const Candidate& candidate : batch.renders)
            {
                Render* render = candidate.render;
                if (candidate.flags & candidate_decals)
                {
                    Sb_DrawData decal_range;
                    fill_decal_draw_fields(decal_range, render);
                }
                if (!(candidate.flags & candidate_drawn))
                {
                    continue;
                }

                // Match the pose used to draw the hull, including roll and pitch.
                // Use the shell bounds alone so the cabin and propeller do not cut water.
                if ((candidate.flags & candidate_ocean_hull) && frame.ocean_hull_count < OCEAN_HULL_COUNT)
                {
                    const BoundingBox& bounds = render->GetBoundingBoxMesh();
                    const Vector3 half = bounds.GetExtents();
                    if (half.x > 0.0f && half.y > 0.0f && half.z > 0.0f)
                    {
                        const Entity* entity = render->GetEntity();
                        const Matrix box = Matrix::CreateScale(half) * Matrix::CreateTranslation(bounds.GetCenter());
                        const uint32_t slot = frame.ocean_hull_count++;
                        frame.ocean_hull[slot] = (box * entity->GetMatrix()).Inverted();
                        frame.ocean_hull_previous[slot] = (box * entity->GetMatrixPrevious()).Inverted();
                    }
                }
                uint32_t motion = motion_id_ungrouped;
                if (candidate.flags & candidate_grouped)
                {
                    uint32_t& group_id = motion_groups.try_emplace(render->GetMotionBlurGroup(), 0).first->second;
                    if (group_id == 0)
                    {
                        group_id = ++motion_group_count;
                    }
                    motion = group_id <= motion_id_max ? group_id : 0;
                }
                accepted.push_back(render);
                accepted_motion.push_back(motion);
                if (candidate.flags & candidate_radial_blur)
                {
                    frame_radial_blur_candidates.push_back(render);
                }
            }
        }
        SP_PROFILE_CPU_END();
        SP_PROFILE_CPU_START("draw_write");

        // A full scene must still leave room for the UI projection.
        const uint32_t draw_data_limit = renderer_max_draw_calls - renderer_reserved_ui_draw_calls;
        const uint32_t draw_call_room  = renderer_max_draw_calls - min(m_draw_call_count, renderer_max_draw_calls);
        const uint32_t draw_data_room  = draw_data_limit - min(m_draw_data_count, draw_data_limit);
        const uint32_t write_count     = min(static_cast<uint32_t>(accepted.size()), min(draw_call_room, draw_data_room));
        if (write_count < accepted.size() && write_count == draw_data_room)
        {
            static bool logged = false;
            if (!logged)
            {
                SP_LOG_WARNING("draw data budget exhausted (%u), dropping further draws this frame (UI capacity is reserved)", draw_data_limit);
                logged = true;
            }
        }

        // opaque before transparent; opaque groups by material then front to back, transparent sorts strictly back to front
        auto draw_sort_key = [](bool transparent, uint32_t material_index, float distance_squared) -> uint64_t
        {
            uint32_t distance_bits = 0;
            memcpy(&distance_bits, &distance_squared, sizeof(distance_bits));
            if (transparent)
            {
                const uint32_t inv_distance = (~distance_bits) & 0x7fffffffu;
                return (static_cast<uint64_t>(1) << 63) | (static_cast<uint64_t>(inv_distance) << 32) | static_cast<uint64_t>(material_index);
            }
            return (static_cast<uint64_t>(material_index & 0x7fffffffu) << 32) | distance_bits;
        };
        static vector<pair<uint64_t, uint32_t>> sort_keys;
        static vector<Renderer_DrawCall> unsorted_draw_calls;

        const uint32_t draw_call_base = m_draw_call_count;
        const uint32_t draw_data_base = m_draw_data_count;
        m_draw_call_count += write_count;
        m_draw_data_count += write_count;
        sort_keys.resize(m_draw_call_count);
        unsorted_draw_calls.resize(m_draw_call_count);
        const uint32_t frame_base = m_frame_resource_index * renderer_max_draw_calls;
        const bool cull_skinned = cvar_meshlet_cull_skinned.GetValueAs<bool>();
        auto classify_geometry = [cull_skinned](Renderer_DrawCall& dc, const Material* material)
        {
            dc.meshlets = 0;
            dc.geometry_flags = 0;
            dc.tessellated = false;
            if (!dc.camera_visible || dc.is_transparent)
                return;
            dc.tessellated = material->IsTessellated();
            if (dc.tessellated) return;

            // GetMeshletCount validates the mesh, submesh and both root counts.
            // Gather flags before sorting scatters the render and material reads.
            const Render* render = dc.render;
            dc.meshlets = render->GetMeshletCount();
            if (!dc.meshlets) return;
            if (render->HasBoundingBoxOverride() || (!cull_skinned && render->GetMesh()->IsSkinned())) dc.geometry_flags |= 1u;
            if (render->HasInstancing()) dc.geometry_flags |= Renderer_DrawCall::instanced;
            if (static_cast<RHI_CullMode>(material->GetProperty(MaterialProperty::CullMode)) != RHI_CullMode::Back) dc.geometry_flags |= 8u;
            if (dc.is_alpha_tested) dc.geometry_flags |= 16u;
            if (dc.recently_moved) dc.geometry_flags |= 32u;
        };
        for (uint32_t i = 0; i < draw_call_base; ++i)
        {
            const Renderer_DrawCall& dc = m_draw_calls[i];
            unsorted_draw_calls[i] = dc;
            classify_geometry(unsorted_draw_calls[i], dc.render->GetMaterial());
            sort_keys[i] = { draw_sort_key(dc.is_transparent, dc.render->GetMaterial()->GetIndex(), dc.distance_squared), i };
        }
        // Build once before the parallel draw fill. The primary ring slot is in bits
        // 30-31, and the 1-based receiver in 16-29 is independent of chassis rain (bit 7).
        pmr::unordered_map<uint64_t, uint32_t> part_dirt(FrameAllocator::GetResource());
        const SurfaceWater& water = GetSurfaceWater();
        if (has_part_dirt(water))
        {
            part_dirt.reserve(water.dirt_receivers.size());
            for (uint32_t i = 0; i < water.dirt_receivers.size(); ++i)
                part_dirt.emplace(water.dirt_receivers[i], (m_frame_resource_index << 30) | ((i + 1u) << 16));
        }
        auto write_draws = [&](uint32_t first, uint32_t last)
        {
            for (uint32_t i = first; i < last; ++i)
            {
                Render* render     = accepted[i];
                Entity* entity     = render->GetEntity();
                Material* material = render->GetMaterial();
                const uint32_t data_index = draw_data_base + i;

                const uint32_t motion = accepted_motion[i] != motion_id_ungrouped ? accepted_motion[i] : motion_group_count + 1 + i;
                render->SetMotionBlurId(motion <= motion_id_max ? motion : 0);

                const Matrix& world = entity->GetMatrix();
                fill_draw_data(m_draw_data_cpu[data_index], world, matrix_previous_for_velocity(entity), material->GetIndex(), render);
                if (!part_dirt.empty())
                {
                    if (auto it = part_dirt.find(entity->GetObjectId()); it != part_dirt.end())
                        m_draw_data_cpu[data_index].flags |= it->second;
                }

                Renderer_DrawCall& draw_call = unsorted_draw_calls[draw_call_base + i];
                draw_call.render             = render;
                draw_call.is_transparent     = material->IsTransparent();
                // A trunk and its leaves must both run the depth pass coverage test during the fade.
                draw_call.is_alpha_tested    = material->IsAlphaTested() || render->GetInstanceLodDistance() != 0.0f;
                // Off-screen casters no longer receive a per-frame visibility tick.
                draw_call.distance_squared   = Vector3::DistanceSquared(cull_camera_position,
                    render->GetBoundingBox().GetClosestPoint(cull_camera_position));
                draw_call.recently_moved     = entity->GetTimeSinceLastTransform() <= 0.1f;
                draw_call.camera_visible     = render->IsVisible() && !(!is_secondary_view && render->HasFlag(RenderFlags::ExcludeFromPrimaryCamera));
                draw_call.instance_index     = 0;
                draw_call.instance_count     = render->GetInstanceCount();
                draw_call.draw_data_index    = frame_base + data_index;
                classify_geometry(draw_call, material);
                sort_keys[draw_call_base + i] = { draw_sort_key(draw_call.is_transparent, material->GetIndex(), draw_call.distance_squared), draw_call_base + i };
            }
        };
        if (write_count >= 512)
        {
            ThreadPool::ParallelLoop(write_draws, write_count);
        }
        else
        {
            write_draws(0, write_count);
        }
        SP_PROFILE_CPU_END();
        SP_PROFILE_CPU_START("draw_sort");

        // sorting packed keys and gathering once is far cheaper than swapping whole draw calls
        radix_sort_keys(sort_keys);
        auto gather = [&](uint32_t first, uint32_t last)
        {
            for (uint32_t i = first; i < last; ++i)
                m_draw_calls[i] = unsorted_draw_calls[sort_keys[i].second];
        };
        if (m_draw_call_count >= 512)
        {
            ThreadPool::ParallelLoop(gather, m_draw_call_count);
        }
        else
        {
            gather(0, m_draw_call_count);
        }
        SP_PROFILE_CPU_END();
    }

    void Renderer::UpdateDrawCalls_BuildPrepass()
    {
        SP_PROFILE_CPU();
        // Only tessellated draws use the CPU visibility fallback. The other
        // opaque draws have their own indirect records and bounds below.
        static vector<pair<uint64_t, uint32_t>> prepass_keys;
        prepass_keys.clear();
        for (uint32_t i = 0; i < m_draw_call_count; ++i)
        {
            const Renderer_DrawCall& dc = m_draw_calls[i];
            if (dc.tessellated)
            {
                uint32_t distance_bits = 0;
                memcpy(&distance_bits, &dc.distance_squared, sizeof(distance_bits));
                prepass_keys.push_back({ (static_cast<uint64_t>(dc.is_alpha_tested) << 32) | distance_bits, i });
            }
        }
        radix_sort_keys(prepass_keys);

        // the prepass aabbs lead the bindless aabb buffer, the slot is the prepass draw index
        m_draw_calls_prepass_count = static_cast<uint32_t>(prepass_keys.size());
        auto gather = [&](uint32_t first, uint32_t last)
        {
            for (uint32_t i = first; i < last; ++i)
            {
                const Renderer_DrawCall& dc = m_draw_calls[prepass_keys[i].second];
                m_draw_calls_prepass[i]     = dc;
                const BoundingBox& aabb     = dc.render->GetBoundingBox();
                m_bindless_aabbs[i].min     = aabb.GetMin();
                m_bindless_aabbs[i].max     = aabb.GetMax();
            }
        };
        if (m_draw_calls_prepass_count >= 512)
        {
            ThreadPool::ParallelLoop(gather, m_draw_calls_prepass_count);
        }
        else if (m_draw_calls_prepass_count > 0)
        {
            gather(0, m_draw_calls_prepass_count);
        }
    }

    void Renderer::UpdateDrawCalls_BuildIndirectAndCullTasks()
    {
        SP_PROFILE_CPU();
        // Reserve a resident root for each render before expanding visible clusters.
        m_indirect_draw_count   = 0;
        m_indirect_render_count = 0;
        m_cull_task_count       = 0;
        const uint32_t aabb_frame_offset = m_frame_resource_index * renderer_max_aabbs;
        const bool reduced_capacity = cvar_debug_renderdoc.GetValue() || m_frame_resource_index >= renderer_draw_data_buffer_count;
        const uint32_t indirect_draw_capacity = reduced_capacity ? 32 * 1024 : renderer_max_indirect_draws;

        // the cull pipeline drops survivors silently once a budget is hit, tracked so the log below can name the culprit
        uint64_t expected_survivors_worst_case = 0;
        uint64_t expected_instances_worst_case = 0;
        uint64_t expected_impostors_worst_case = 0;

        struct IndirectPlan
        {
            const Renderer_DrawCall* dc;
            uint32_t task_base;
            // Keep the serial budget pass off the per-draw cluster vectors unless needed.
            bool has_requests = false;
            bool has_levels   = false;
            bool has_proxy    = false;
        };
        static vector<IndirectPlan> plans;
        static vector<ExpandedClusterPlan> expanded_plans;
        static vector<ExpandedCommitSlot> commit_slots;
        SP_PROFILE_CPU_START("indirect_plan");
        // A plan's position is its resident root draw index. Keep the original
        // sorted order so a tight budget admits the same renders and refinements.
        const uint32_t frame_base = m_frame_resource_index * renderer_max_draw_calls;
        plans.clear();
        m_has_alpha_indirect = false;
        m_has_impostor_indirect = false;
        uint32_t cull_task_total = 0;
        for (uint32_t i = 0; i < m_draw_call_count && plans.size() < indirect_draw_capacity; ++i)
        {
            const Renderer_DrawCall& dc = m_draw_calls[i];
            if (!dc.meshlets)
                continue;

            plans.push_back({ &dc, cull_task_total });
            // Refinements inherit their root's alpha classification. Only an
            // attached canopy adds an impostor, accounted for during expansion.
            m_has_alpha_indirect |= dc.is_alpha_tested;
            expected_survivors_worst_case += static_cast<uint64_t>(dc.instance_count) * dc.meshlets;
            expected_instances_worst_case += dc.instance_count;
            cull_task_total += (dc.instance_count + INSTANCE_CULL_BATCH_SIZE - 1) / INSTANCE_CULL_BATCH_SIZE;
        }
        m_indirect_draw_count   = static_cast<uint32_t>(plans.size());
        m_indirect_render_count = m_indirect_draw_count;
        m_cull_task_count       = cull_task_total;
        // Keep the per-plan range and page storage as visibility fluctuates.
        if (expanded_plans.size() < plans.size())
        {
            expanded_plans.resize(plans.size());
            commit_slots.resize(plans.size());
        }
        if (m_cull_tasks.size() < cull_task_total)
        {
            m_cull_tasks.resize(cull_task_total);
        }
        SP_PROFILE_CPU_END();

        SP_PROFILE_CPU_START("indirect_fill");
        Camera* camera = GetViewCamera();
        const Vector3 view_position = camera ? camera->GetEntity()->GetPosition() : Vector3::Zero;
        const Vector3 view_forward = camera ? camera->GetEntity()->GetForward() : Vector3::Zero;
        const float geometry_res_y = max(GetResolutionRender().y, GetResolutionOutput().y);
        const float focal_pixels = camera ? abs(camera->GetProjectionMatrix().m11) * geometry_res_y * 0.5f : 0.0f;
        auto fill_plans = [&](uint32_t first, uint32_t last)
        {
            for (uint32_t p = first; p < last; p++)
            {
                // Sorting grouped materials but scattered their source records. Fetch
                // the next scene and transform while this worker processes its run.
                if (p + 4 < last)
                {
                    const auto& next = *plans[p + 4].dc;
                    const char* source = reinterpret_cast<const char*>(&m_draw_data_cpu[next.draw_data_index - frame_base]);
                    _mm_prefetch(source, _MM_HINT_T0);
                    _mm_prefetch(source + 128, _MM_HINT_T0);
                    _mm_prefetch(source + 256, _MM_HINT_T0);
                    const char* scene = reinterpret_cast<const char*>(&next.render->GetSceneData());
                    _mm_prefetch(scene, _MM_HINT_T0);
                    _mm_prefetch(scene + 64, _MM_HINT_T0);
                }
                IndirectPlan& plan           = plans[p];
                const Renderer_DrawCall& dc  = *plan.dc;
                Render* render               = dc.render;
                const auto& scene            = render->GetSceneData();
                Mesh* mesh                   = scene.mesh;
                const bool instanced         = (dc.geometry_flags & Renderer_DrawCall::instanced) != 0;
                const uint32_t aabb_slot     = m_draw_calls_prepass_count + p;
                if (aabb_slot < renderer_max_aabbs)
                {
                    const BoundingBox& aabb         = scene.bounding_box;
                    m_bindless_aabbs[aabb_slot].min = aabb.GetMin();
                    m_bindless_aabbs[aabb_slot].max = aabb.GetMax();
                }

                auto& draw = m_indirect_draw_data[p];
                draw = m_draw_data_cpu[dc.draw_data_index - frame_base];
                m_indirect_renders[p] = render;
                draw.aabb_index = aabb_frame_offset + aabb_slot;
                draw.flags |= dc.geometry_flags;
                // Planning already verified a resident root. Reuse it for all
                // offsets and bounds, including the current skinned vertex base.
                const auto& sub_mesh = mesh->GetSubMesh(scene.sub_mesh_index);
                const auto& root = sub_mesh.root;
                draw.geometry_first_index = mesh->GetGlobalIndexOffset() + root.index_offset;
                draw.instance_offset = render->GetGlobalInstanceOffset();
                draw.instance_index = 0;
                draw.geometry_vertex_offset = mesh->GetRenderVertexOffset() + root.vertex_offset;
                draw.geometry_meshlet_offset = mesh->GetGlobalMeshletOffset() + root.meshlet_offset;
                draw.geometry_meshlet_count = dc.meshlets;
                draw.meshlet_vertex_base = mesh->GetGlobalMeshletVertexOffset();
                draw.meshlet_micro_base = mesh->GetGlobalMeshletMicroOffset();
                const auto& bounds = root.aabb;
                draw.geometry_bounds_min = bounds.GetMin();
                draw.geometry_bounds_extent = bounds.GetSize();
                draw.geometry_bounds_diag = draw.geometry_bounds_extent.Length();
                draw.cluster_center = bounds.GetCenter();
                draw.cluster_radius = draw.geometry_bounds_diag * 0.5f;
                const float distance = scene.max_distance_render;
                draw.max_render_distance_squared = distance > 0.0f && distance < numeric_limits<float>::max() * 0.5f ? distance * distance : 0.0f;
                draw.instance_lod_distance = instanced ? scene.instance_lod_distance : 0.0f;
                if (camera && (sub_mesh.has_refinements || (!instanced && sub_mesh.parent_page)))
                {
                    const auto scale = draw.transform.GetScale();
                    const float projection = max({scale.x, scale.y, scale.z}) * focal_pixels;
                    const float error_pixels = GeometryErrorPixels(render);
                    const bool parent_selected = !instanced && sub_mesh.parent_page &&
                        SelectObjectParent(render, draw, camera, view_position, view_forward, projection, error_pixels);
                    if (!parent_selected && sub_mesh.has_refinements)
                    {
                        auto& expanded = expanded_plans[p];
                        if (PrepareVisibleClusters(render, sub_mesh, camera, view_position, view_forward, draw.transform,
                                                   projection / error_pixels, expanded))
                        {
                            plan.has_requests = !expanded.requests.empty();
                            plan.has_levels = !expanded.levels.empty();
                            expanded.error_pixels = error_pixels;
                        }
                    }
                }
                if (instanced || plan.has_levels)
                {
                    auto& slot = commit_slots[p];
                    slot = {};
                    slot.instanced = instanced;
                    if (instanced) PrepareExpandedProxy(render, slot);
                    plan.has_proxy = slot.proxy != nullptr;
                }
                // A proxy or refinement decides the final task fields after reservation.
                // Write those batches once in the commit worker, including any fallback.
                if (!plan.has_levels && !plan.has_proxy)
                    WriteIndirectCullTasks(plan.task_base, p, dc.instance_count);
            }
        };
        // Trees sharing a material sort together and can expand into many more
        // draws than their neighbours. Balance both phases in small batches.
        auto run_batches = [](uint32_t count, uint32_t max_chunk, auto&& run)
        {
            if (count < 16)
            {
                run(0, count);
                return;
            }
            atomic<uint32_t> next_plan{ 0 };
            const uint32_t workers = min(count, max(ThreadPool::GetThreadCount(), 1u));
            const uint32_t chunk   = clamp(count / (workers * 16u), 1u, max_chunk);
            ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
            {
                while (true)
                {
                    const uint32_t p = next_plan.fetch_add(chunk, memory_order_relaxed);
                    if (p >= count)
                    {
                        break;
                    }
                    run(p, min(p + chunk, count));
                }
            }, workers);
        };
        run_batches(static_cast<uint32_t>(plans.size()), 32u, fill_plans);
        SP_PROFILE_CPU_END();

        SP_PROFILE_CPU_START("indirect_expand");
        if (!plans.empty())
        {
            static vector<uint32_t> active_expand_plans;
            active_expand_plans.clear();
            for (uint32_t p = 0; p < plans.size(); ++p)
            {
                const IndirectPlan& plan = plans[p];
                if (plan.has_requests)
                {
                    auto& requests = expanded_plans[p].requests;
                    GeometryBuffer::MergePageRequests(requests);
                    // Slots beyond next frame's visible count must not retain page ownership.
                    requests.clear();
                }
                if (!plan.has_levels && !plan.has_proxy)
                    continue;
                ExpandedCommitSlot& slot = commit_slots[p];
                PlanExpandedCommit(plan.dc->instance_count, indirect_draw_capacity, expected_instances_worst_case,
                    expected_survivors_worst_case, plan.has_levels ? &expanded_plans[p] : nullptr, slot);
                // Only a canopy's first range can emit its proxy. Extra ranges suppress it
                // and the late cull skips crossfades already emitted in the early pass.
                if (slot.proxy_draw != UINT32_MAX && slot.canopy)
                {
                    m_has_impostor_indirect = true;
                    expected_impostors_worst_case += plan.dc->instance_count;
                }
                active_expand_plans.push_back(p);
            }
            if (m_cull_tasks.size() < m_cull_task_count)
            {
                m_cull_tasks.resize(m_cull_task_count);
            }
            const float diameter_pixels = GetTreeProxyCanopyPixels();
            const uint32_t active_count = static_cast<uint32_t>(active_expand_plans.size());
            if (active_count > 0)
            {
                // Reservations above fix draw order regardless of worker scheduling.
                run_batches(active_count, 8u, [&](uint32_t first, uint32_t last)
                {
                    for (uint32_t idx = first; idx < last; ++idx)
                    {
                        const uint32_t p         = active_expand_plans[idx];
                        const IndirectPlan& plan = plans[p];
                        CommitPlanWithProxyAt(plan.dc->render, p, plan.task_base, plan.dc->instance_count,
                            expanded_plans[p], commit_slots[p], diameter_pixels);
                    }
                });
            }
        }
        SP_PROFILE_CPU_END();

        EnsureCullingBufferCapacity(m_indirect_draw_count, expected_instances_worst_case, expected_survivors_worst_case, expected_impostors_worst_case);
        // Share the overlay's readback cadence. The worst case can exceed the
        // buffer on every frame even when very few meshlets survive culling.
        if (!secondary_render_root_active && expected_instances_worst_case)
        {
            auto& frame = m_frame_resources[m_frame_resource_index];
            const double now = Timer::GetTimeSec();
            const bool sample = now >= state().next_geometry_sample_sec;
            if (sample)
            {
                if (cvar_performance_metrics.GetValue() == 1.0f && (!Engine::IsHeadless() || Engine::HasArgument("--headless-ui")))
                    frame.geometry_candidates = static_cast<uint32_t>(expected_instances_worst_case);
                state().next_geometry_sample_sec = now + 0.25;
            }
            // read back every frame, the list grows from these counts
            {
                const uint32_t capacity = GetBuffer(Renderer_Buffer::MeshletInstances)->GetElementCount();
                if (expected_survivors_worst_case >= capacity / 2)
                    frame.meshlet_limit = capacity;
            }
        }
    }

    void Renderer::UpdateDrawCalls(future<void>* rt_candidates)
    {
        SP_PROFILE_CPU();
        UpdateFrameCb_ShadowBits();
        UpdateDrawCalls_ResetCounts();
        GeometryBuffer::SnapshotVertexHistory();
        UpdateDrawCalls_CollectAndSort();

        // Collection has finished updating visibility and the shared scene list.
        // TLAS selection can now read it alongside prepass and indirect draw preparation.
        if (rt_candidates)
            *rt_candidates = ThreadPool::AddTask(prepare_ray_tracing_renders);

        UpdateDrawCalls_BuildPrepass();
        UpdateDrawCalls_BuildIndirectAndCullTasks();
    }

    // an instance transform that is not finite, or large enough to swamp the scene bounds, gives that
    // instance an effectively infinite aabb, the bvh built around it degenerates and every ray then
    // tests every instance, which reads as a hang and gets the device killed by the driver watchdog
    static bool is_transform_traceable(const math::Matrix& m)
    {
        const float limit = 1e9f;
        const float values[12] =
        {
            m.m00, m.m10, m.m20, m.m30,
            m.m01, m.m11, m.m21, m.m31,
            m.m02, m.m12, m.m22, m.m32
        };

        for (float value : values)
        {
            if (!std::isfinite(value) || fabsf(value) > limit)
            {
                return false;
            }
        }

        return true;
    }

    // a skinned mesh whose deformed vertices went bad takes its blas with it, the world box is the
    // cheapest place to notice, checking it per instance costs nothing next to checking every vertex
    static bool is_bounding_box_traceable(const math::BoundingBox& box)
    {
        const float limit        = 1e9f;
        const math::Vector3& min = box.GetMin();
        const math::Vector3& max = box.GetMax();
        const float values[6]    = { min.x, min.y, min.z, max.x, max.y, max.z };

        for (float value : values)
        {
            if (!std::isfinite(value) || fabsf(value) > limit)
            {
                return false;
            }
        }

        return true;
    }

    // one tlas instance and its hit shader record for a world matrix
    // bit 0 = opaque, bit 1 = transparent, bit 2 = grass, bit 3 = casts no shadow
    // bit 4 = opaque hidden from primary camera, bit 5 = transparent hidden from primary camera, bit 6 = casts no shadow hidden from primary camera
    // Grass casts through screen-space depth only. Authored blades and renders with shadow
    // casting turned off get their own bits so shadow rays (masks 0x11 and 0x22) skip them
    // while reflection and GI surface rays (0xFF) still see them. Primary path tracing rays
    // use 0x8F so hidden-from-primary meshes (e.g. first-person head) still cast shadows and appear in reflections.
    // GPU procedural grass has no entities and never enters this TLAS.
    static uint32_t tlas_instance_mask(Render* render, Material* material)
    {
        if (material->GetProperty(MaterialProperty::IsGrassBlade) != 0.0f)
        {
            return 0x04;
        }

        const bool hide_primary = render->HasFlag(RenderFlags::ExcludeFromPrimaryCamera);
        if (!render->HasFlag(RenderFlags::CastsShadows))
        {
            return hide_primary ? 0x40 : 0x08;
        }

        if (hide_primary)
        {
            return material->IsTransparent() ? 0x20 : 0x10;
        }

        return material->IsTransparent() ? 0x02 : 0x01;
    }

    static uint32_t tlas_instance_flags(Material* material)
    {
        constexpr uint32_t rhi_geometry_instance_triangle_facing_cull_disable_bit = 0x00000001; // VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR
        constexpr uint32_t rhi_geometry_instance_force_opaque_bit                 = 0x00000004; // VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR
        constexpr uint32_t rhi_geometry_instance_force_no_opaque_bit              = 0x00000008; // VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR

        // Keep backface culling enabled only on terrain tiles so shadow/visibility rays using
        // RAY_FLAG_CULL_BACK_FACING_TRIANGLES skip underside hits against coarse terrain BLAS proxies
        // while all other meshes remain double-sided for thin roofs, walls, foliage and SSS exit rays.
        const bool is_terrain = material->GetProperty(MaterialProperty::IsTerrain) != 0.0f;
        uint32_t flags        = is_terrain ? 0u : rhi_geometry_instance_triangle_facing_cull_disable_bit;
        flags |= material->IsAlphaTested() ? rhi_geometry_instance_force_no_opaque_bit : rhi_geometry_instance_force_opaque_bit;
        return flags;
    }

    static void init_tlas_instance(
        Render* render,
        Material* material,
        uint64_t blas_address,
        RHI_AccelerationStructureInstance& instance,
        Sb_GeometryInfo& geometry_info
    )
    {
        const uint32_t instance_mask = tlas_instance_mask(render, material);
        const uint32_t flags         = tlas_instance_flags(material);

        instance                                             = {};
        instance.instance_custom_index                       = material->GetIndex(); // for hit shader material lookup
        instance.mask                                        = instance_mask;
        instance.instance_shader_binding_table_record_offset = 0;                    // sbt hit group offset
        instance.flags                                       = flags;
        instance.device_address                              = blas_address;

        geometry_info                = {};
        const GeometryRange range    = render->GetMesh()->GetBlasRange(render->GetSubMeshIndex());
        geometry_info.vertex_offset  = range.vertex_offset;
        geometry_info.index_offset   = range.index_offset;
        geometry_info.padding_rt     = range.index_count / 3u; // saved ray hit validation
        geometry_info.material_index = instance.instance_custom_index;
        // Backends with std430 layouts align the float4 rows to 16.
        static_assert(sizeof(Sb_GeometryInfo) == (alignof(Sb_GeometryInfo) == 16 ? 160 : 152), "RT geometry buffer layout must match HLSL");
        fill_uv_draw_fields_from_render(geometry_info, render);
    }

    static void set_instance_transform(const Matrix& m, RHI_AccelerationStructureInstance& instance)
    {
        // row-major 3x4 transform (transpose 3x3 because vulkan uses column vectors)
        instance.transform[0]  = m.m00; instance.transform[1]  = m.m10; instance.transform[2]  = m.m20; instance.transform[3]  = m.m30;
        instance.transform[4]  = m.m01; instance.transform[5]  = m.m11; instance.transform[6]  = m.m21; instance.transform[7]  = m.m31;
        instance.transform[8]  = m.m02; instance.transform[9]  = m.m12; instance.transform[10] = m.m22; instance.transform[11] = m.m32;
    }

    static void set_tlas_transform(const Matrix& m, RHI_AccelerationStructureInstance& instance, Sb_GeometryInfo& geometry_info)
    {
        set_instance_transform(m, instance);
        const Matrix inverse = m.Inverted();
        geometry_info.object_to_world_0 = Vector4(m.m00, m.m01, m.m02, m.m30);
        geometry_info.object_to_world_1 = Vector4(m.m10, m.m11, m.m12, m.m31);
        geometry_info.object_to_world_2 = Vector4(m.m20, m.m21, m.m22, m.m32);
        geometry_info.world_to_object_0 = Vector4(inverse.m00, inverse.m01, inverse.m02, 0.0f);
        geometry_info.world_to_object_1 = Vector4(inverse.m10, inverse.m11, inverse.m12, 0.0f);
        geometry_info.world_to_object_2 = Vector4(inverse.m20, inverse.m21, inverse.m22, 0.0f);
    }

    // Hit shading reads the already skinned vertices. Only traversal needs the motion
    // since the BLAS build, which can change independently of the entity transform.
    static bool set_skinned_instance_transform(Render* render, const Matrix& world, RHI_AccelerationStructureInstance& instance)
    {
        const Matrix transform = render->GetMesh()->GetBlasInstanceTransform(render->GetSubMeshIndex(), world);
        if (!is_transform_traceable(transform)) return false;
        set_instance_transform(transform, instance);
        return true;
    }

    // A kept blas has the same address after its mesh went out of range and came back, its vertices do not.
    static bool has_blas_range(const Sb_GeometryInfo& geometry, Render* render)
    {
        const GeometryRange range = render->GetMesh()->GetBlasRange(render->GetSubMeshIndex());
        return geometry.vertex_offset == range.vertex_offset && geometry.index_offset == range.index_offset;
    }

    static void build_tlas_instance(
        Render* render,
        Material* material,
        const Matrix& world,
        uint64_t blas_address,
        RHI_AccelerationStructureInstance& instance,
        Sb_GeometryInfo& geometry_info
    )
    {
        init_tlas_instance(render, material, blas_address, instance, geometry_info);
        set_tlas_transform(world, instance, geometry_info);
    }

    static void update_distant_shadows()
    {
        auto& cache = Renderer::state().distant_shadows;
        const size_t groups = distant_shadow_renders.size();
        if (!groups)
        {
            if (cache.tlas) cache = {};
            return;
        }

        // Compare the small set of source renders after BLAS compaction. A
        // material slot or UV change needs only a new table, never a new tree.
        bool rebuild = !cache.tlas || cache.sources.size() != groups;
        bool upload = !cache.buffer || cache.geometry.size() != groups;
        cache.sources.resize(groups);
        cache.geometry.resize(groups);
        uint64_t count = 0;
        float start = numeric_limits<float>::max();
        for (size_t i = 0; i < groups; ++i)
        {
            Render* render = distant_shadow_renders[i];
            Material* material = render->GetMaterial();
            const uint64_t address = render->GetAccelerationStructureDeviceAddress();
            count += render->GetInstanceCount();
            if (!address || !material || count > (1u << 24))
            {
                // A pending or invalidated BLAS cannot be referenced even for one frame.
                cache = {};
                return;
            }

            Sb_GeometryInfo geometry;
            RHI_AccelerationStructureInstance instance;
            init_tlas_instance(render, material, address, instance, geometry);
            const Renderer::DistantShadowState::Source source = {
                render->GetObjectId(), render->GetEntity()->GetTransformRevision(), render->GetInstanceRevision(),
                address, render->GetInstanceCount(), instance.mask, instance.flags
            };
            if (cache.sources[i] != source)
            {
                cache.sources[i] = source;
                rebuild = true;
            }
            if (memcmp(&cache.geometry[i], &geometry, sizeof(geometry)) != 0)
            {
                cache.geometry[i] = geometry;
                upload = true;
            }
            const float distance = render->GetMaxShadowDistance();
            if (isfinite(distance)) start = min(start, max(0.0f, distance));
        }
        cache.start = start == numeric_limits<float>::max() ? 0.0f : start;
        if (rebuild)
        {
            // The custom instance index selects the shared hit record. Only the TLAS needs
            // the individual transforms for the alpha-tested shadow query.
            vector<RHI_AccelerationStructureInstance> instances;
            instances.reserve(static_cast<size_t>(count));
            for (uint32_t i = 0; i < groups; ++i)
            {
                const auto& source = cache.sources[i];
                Render* render = distant_shadow_renders[i];
                RHI_AccelerationStructureInstance instance;
                instance.instance_custom_index = i;
                instance.mask = source.mask;
                instance.flags = source.flags;
                instance.device_address = source.blas_address;
                for (uint32_t j = 0; j < source.count; ++j)
                {
                    const Matrix world = render->GetInstance(j, true);
                    if (is_transform_traceable(world))
                        set_instance_transform(world, instances.emplace_back(instance));
                }
            }
            if (instances.empty())
            {
                cache = {};
                return;
            }
            RHI_CommandList::BeginMarker("distant_shadow_tlas");
            auto tlas = make_unique<RHI_AccelerationStructure>(RHI_AccelerationStructureType::Top, "distant_shadow_tlas");
            tlas->BuildTopLevel(instances);
            RHI_CommandList::EndMarker();
            if (!tlas->HasTopLevelInstances())
            {
                cache = {};
                return;
            }
            cache.tlas = move(tlas);
            SP_LOG_INFO("Distant shadows: %zu instances in %zu groups, starting at %.1f m", instances.size(), groups, cache.start);
        }
        if (upload)
        {
            if (!cache.buffer || cache.buffer->GetElementCount() != groups)
                cache.buffer = make_unique<RHI_Buffer>(RHI_Buffer_Type::Storage, sizeof(Sb_GeometryInfo),
                    static_cast<uint32_t>(groups), nullptr, true, "distant_shadow_geometry");
            cache.buffer->ResetOffset();
            cache.buffer->Update(cache.geometry.data(), static_cast<uint32_t>(groups * sizeof(Sb_GeometryInfo)));
        }
    }

    // instanced renders (terrain scatter) enter the tlas one instance each, culled around the
    // camera so a forest does not become hundreds of thousands of tlas entries. the culled set
    // is cached, a tlas rebuild for a moving entity only copies it
    struct InstancedTlasCache
    {
        uint64_t render_id       = 0;
        uint64_t transform_revision = 0;
        uint64_t instance_revision  = 0;
        Vector3 cull_center;
        float cull_radius       = 0.0f;
        uint64_t blas_address   = 0;
        uint32_t vertex_offset  = 0; // the blas outlives the vertices it was built from, they can load again elsewhere
        uint32_t index_offset   = 0;
        uint32_t material_index = 0;
        // the instance flags and the uv fields come out of the material, a cache only goes stale when its own material is edited,
        // dropping every cache on any upload rebuilt the whole forest each frame a car's brake lamp eased
        uint32_t material_revision = 0;
        uint64_t material_id    = 0;
        uint32_t instance_count = 0;
        uint32_t group_count    = 0;
        uint32_t mask           = 0;
        vector<RHI_AccelerationStructureInstance> instances;
        vector<Sb_GeometryInfo> geometry_infos;
        vector<uint32_t> source_indices;

        void ClearOutputs()
        {
            instances.clear();
            geometry_infos.clear();
            source_indices.clear();
        }
    };
    static vector<InstancedTlasCache> instanced_tlas_caches;

    struct SingleTlasCache
    {
        uint64_t entity_id = 0;
        uint64_t transform_revision = 0;
        uint32_t material_revision = 0;
        bool transform_traceable = false;
        bool valid = false;
        bool invalid_transform = false;
        bool instanced = false;
        bool is_skinned = false;
        MaterialOverride material_override;
        RHI_AccelerationStructureInstance instance = {};
        Sb_GeometryInfo geometry = {};
    };
    static vector<SingleTlasCache> single_tlas_caches;
    static vector<RHI_AccelerationStructureInstance> tlas_instances;
    static vector<Sb_GeometryInfo> tlas_geometry_infos;
    static vector<uint32_t> tlas_output_offsets;
    static vector<uint32_t> tlas_output_counts;
    static bool tlas_layout_valid = false;

    static bool upload_tlas_geometry(RHI_Buffer* buffer)
    {
        // Hit shaders always read this table at offset zero. A failed upload
        // must force a fresh layout next frame even in a stationary scene.
        buffer->ResetOffset();
        const uint64_t bytes = tlas_geometry_infos.size() * sizeof(Sb_GeometryInfo);
        if (!buffer->GetMappedData())
        {
            const RHI_CommandList::BufferUpdate region{0, bytes, tlas_geometry_infos.data()};
            return RHI_CommandList::UpdateBufferRegions(buffer, &region, 1);
        }
        buffer->Update(tlas_geometry_infos.data(), static_cast<uint32_t>(bytes));
        return true;
    }

    static bool upload_sparse_tlas_geometry(RHI_Buffer* buffer, vector<uint32_t>& slots)
    {
        // Moving vehicles can dirty hundreds of slots in a few contiguous runs.
        // Bound both transfer size and copy count before recording any writes.
        if (slots.size() > tlas_geometry_infos.size() / 2)
            return false;
        if (!is_sorted(slots.begin(), slots.end()))
            sort(slots.begin(), slots.end());

        constexpr uint64_t stride = sizeof(Sb_GeometryInfo);
        array<RHI_CommandList::BufferUpdate, 256> regions;
        uint32_t count = 0;
        for (const uint32_t slot : slots)
        {
            if (slot >= tlas_geometry_infos.size())
                return false;
            const uint64_t offset = slot * stride;
            if (count)
            {
                auto& previous = regions[count - 1];
                if (offset < previous.offset + previous.size)
                    continue; // duplicate slot, same final geometry
                if (offset == previous.offset + previous.size)
                {
                    previous.size += stride;
                    continue;
                }
            }
            if (count == regions.size())
                return false;
            regions[count++] = {offset, stride, &tlas_geometry_infos[slot]};
        }
        return RHI_CommandList::UpdateBufferRegions(buffer, regions.data(), count);
    }


    // scatter beyond its shadow distance casts nothing in either path, the margin lets the
    // camera travel before the set has to be rebuilt
    constexpr float instanced_tlas_hysteresis = 55.0f;

    // one bounds group of a stale instanced cache, groups are rebuilt in parallel and then appended in order
    struct InstancedTlasGroupWork
    {
        uint32_t cache_index = 0;
        Render* render       = nullptr;
        Material* material   = nullptr;
        const Render::InstanceBoundsGroup* group = nullptr;
        vector<RHI_AccelerationStructureInstance> instances;
        vector<Sb_GeometryInfo> geometry_infos;
        vector<uint32_t> source_indices;
    };

    enum class TlasRefresh : uint8_t { Current, Clear, Required, Distance, DistanceLimit };

    static TlasRefresh check_instanced_tlas(InstancedTlasCache& cache, Render* render, const Vector3& camera_position, bool full_transport, float& radius)
    {
        Material* material = render->GetMaterial();
        const uint64_t blas_address = material ? render->GetAccelerationStructureDeviceAddress() : 0;
        if (!blas_address)
            return TlasRefresh::Clear;

        constexpr float hysteresis = instanced_tlas_hysteresis;
        constexpr float radius_max = 500.0f;
        const float distance = full_transport ? max(render->GetMaxRenderDistance(), render->GetMaxShadowDistance()) : render->GetMaxShadowDistance();
        radius = max(0.0f, min(distance, radius_max));

        Entity* entity = render->GetEntity();
        const GeometryRange range = render->GetMesh()->GetBlasRange(render->GetSubMeshIndex());
        const bool structural_stale =
            cache.render_id != render->GetObjectId() ||
            cache.blas_address != blas_address ||
            cache.vertex_offset != range.vertex_offset ||
            cache.index_offset != range.index_offset ||
            cache.material_index != material->GetIndex() ||
            cache.material_revision != material->GetRevision() ||
            cache.material_id != material->GetObjectId() ||
            cache.mask != tlas_instance_mask(render, material) ||
            cache.instance_count != render->GetInstanceCount() ||
            cache.group_count != static_cast<uint32_t>(render->GetInstanceBoundsGroups().size()) ||
            cache.cull_radius != radius ||
            cache.transform_revision != entity->GetTransformRevision() ||
            cache.instance_revision != render->GetInstanceRevision();
        const float drift_sq = Vector3::DistanceSquared(cache.cull_center, camera_position);
        if (structural_stale)
            return TlasRefresh::Required;
        if (drift_sq <= hysteresis * hysteresis)
            return TlasRefresh::Current;

        const bool required = drift_sq >= (hysteresis * 1.5f) * (hysteresis * 1.5f);
        const TlasRefresh refresh = required ? TlasRefresh::DistanceLimit : TlasRefresh::Distance;
        if (!cache.instances.empty())
            return refresh;

        // An empty set with no groups in reach stays empty. Recenter it here
        // on its owning worker, leaving the serial refresh budget for visible
        // batches before they all reach the hard drift limit together.
        const float reach = radius + hysteresis;
        for (const auto& group : render->GetInstanceBoundsGroups())
        {
            if (Vector3::DistanceSquared(camera_position, group.bounds.GetClosestPoint(camera_position)) <= reach * reach)
                return refresh;
        }
        cache.cull_center = camera_position;
        return TlasRefresh::Current;
    }

    static void begin_instanced_tlas_refresh(InstancedTlasCache& cache, Render* render, Material* material, const Vector3& camera_position, float radius)
    {
        Entity* entity = render->GetEntity();
        cache.cull_center    = camera_position;
        cache.render_id      = render->GetObjectId();
        cache.transform_revision = entity->GetTransformRevision();
        cache.instance_revision  = render->GetInstanceRevision();
        cache.cull_radius    = radius;
        cache.blas_address   = render->GetAccelerationStructureDeviceAddress();
        const GeometryRange range = render->GetMesh()->GetBlasRange(render->GetSubMeshIndex());
        cache.vertex_offset  = range.vertex_offset;
        cache.index_offset   = range.index_offset;
        cache.material_index = material->GetIndex();
        cache.material_revision = material->GetRevision();
        cache.material_id    = material->GetObjectId();
        cache.mask           = tlas_instance_mask(render, material);
        cache.instance_count = render->GetInstanceCount();
        cache.group_count    = static_cast<uint32_t>(render->GetInstanceBoundsGroups().size());
    }

    static void build_instanced_tlas_group(InstancedTlasGroupWork& work, const InstancedTlasCache& cache)
    {
        work.instances.clear();
        work.geometry_infos.clear();
        work.source_indices.clear();
        Render* render              = work.render;
        const Vector3& center       = cache.cull_center;
        const float cull_radius     = cache.cull_radius + instanced_tlas_hysteresis;
        const float cull_radius_sq  = cull_radius * cull_radius;
        const Render::InstanceBoundsGroup& group = *work.group;
        // Instances in this group share their BLAS, hit material and UV overrides.
        // Initialize the template lazily because a boundary group can be fully culled.
        RHI_AccelerationStructureInstance instance;
        Sb_GeometryInfo geometry;
        for (uint32_t j = group.offset; j < group.offset + group.count; ++j)
        {
            const uint32_t index      = render->GetGroupedInstanceIndex(j);
            const BoundingBox& bounds = render->GetInstanceBounds(index);
            if (Vector3::DistanceSquared(center, bounds.GetClosestPoint(center)) > cull_radius_sq)
            {
                continue;
            }

            const Matrix world = render->GetInstance(index, true);
            if (!is_transform_traceable(world) || !is_bounding_box_traceable(bounds))
            {
                continue;
            }

            if (work.instances.empty())
                init_tlas_instance(render, work.material, cache.blas_address, instance, geometry);
            set_tlas_transform(world, work.instances.emplace_back(instance), work.geometry_infos.emplace_back(geometry));
            work.source_indices.push_back(index);
        }
    }

    namespace
    {
        Renderer::BlasStatus s_blas_status;
    }

    Renderer::BlasStatus Renderer::GetBlasStatus()
    {
        return s_blas_status;
    }

    void Renderer::UpdateAccelerationStructures(RHI_SyncPrimitive* upload_timeline, uint64_t upload_value)
    {
        SP_PROFILE_CPU();

        static vector<InstancedTlasGroupWork> group_work;
        enum class TlasMode : uint8_t { Disabled, Hybrid, Restir, Reference };
        static TlasMode previous_mode = TlasMode::Disabled;
        const bool restir_requested = cvar_restir_pt.GetValueAs<bool>();
        TlasMode mode = TlasMode::Disabled;
        if (IsPathTracingActive())
            mode = TlasMode::Reference;
        else if (restir_requested && !IsStereoView())
            mode = TlasMode::Restir;
        else if (restir_requested || WantsSplitRc() || cvar_ray_traced_reflections.GetValue() == 1.0f || cvar_ray_traced_gi.GetValue() == 1.0f ||
                 cvar_ray_traced_sun_shadows.GetValueAs<bool>() || cvar_ray_traced_local_shadows.GetValueAs<bool>())
        {
            mode = TlasMode::Hybrid;
        }

        // ReSTIR must fit its fixed history remap. Hybrid and reference rays read the hit table directly.
        const bool reference          = mode == TlasMode::Reference;
        const bool track_restir_slots = mode == TlasMode::Restir;
        const uint32_t geometry_limit = reference || mode == TlasMode::Hybrid ? geometry_info_max_capacity : geometry_info_capacity;
        if (!secondary_render_root_active && mode != previous_mode)
        {
            // A group may have been truncated at the previous mode's limit even
            // when its culling radius has not changed. Recollect and rebind all slots.
            previous_mode = mode;
            tlas_layout_valid = false;
            ray_tracing_membership_dirty = true;
            instanced_tlas_caches.clear();
            state().distant_shadows = {};
            m_pass_state.restir.history_invalid      = true;
            m_pass_state.restir.instance_remap_count = 0;
            RHI_Buffer* info = GetBuffer(Renderer_Buffer::GeometryInfo);
            if (info && info->GetElementCount() > geometry_limit)
            {
                // Retire the TLAS staging and scratch allocations together with the oversized table.
                m_tlas.reset();
                ResizeGeometryInfoBuffer(geometry_limit);
                vector<InstancedTlasGroupWork>().swap(group_work);
                vector<RHI_AccelerationStructureInstance>().swap(tlas_instances);
                vector<Sb_GeometryInfo>().swap(tlas_geometry_infos);
            }
        }
        if (mode == TlasMode::Disabled || !RHI_Device::Caps().ray_tracing)
        {
            s_blas_status = {};
            return;
        }

        if (!RHI_Device::IsRecording())
        {
            s_blas_status = {};
            SP_LOG_WARNING("Command list invalid, skipping update");
            return;
        }

        // Background loading must not freeze transforms/material indices in an
        // existing TLAS. Continue the budgeted resident-scene update; only the
        // first TLAS waits for loading to finish.
        if (frame_is_loading && !m_tlas)
        {
            return;
        }

        // a secondary view only sees its own subtree, building the tlas from that would throw
        // away the primary camera's instances and force a full rebuild on the next frame, the
        // preview does not ray trace so the primary structures are left untouched instead
        if (secondary_render_root_active)
        {
            return;
        }

        // World animation has already marked deformable meshes before frame preparation.
        if (ray_tracing_prepared_at != Timer::GetTimeMs()) prepare_ray_tracing_renders();

        m_pass_state.skip_rt_trace = false;
        // blas builds run in wave-batched parallel command lists; initial load uses large waves, runtime keeps small frame budgets
        bool blas_burst_done = true;
        bool blas_refit_done = false;
        bool blas_built_this_frame = false;
        uint32_t frame_blas_built     = 0;
        uint32_t frame_blas_refit     = 0;
        uint32_t frame_blas_remaining = 0;
        const uint32_t frame_blas_total = static_cast<uint32_t>(ray_tracing_renders.size() + distant_shadow_renders.size());
        if (!ray_tracing_build_work.empty())
        {
            SP_PROFILE_CPU_START("rt_blas_update");
            RHI_CommandList::BeginMarker("blas_build");

            const bool large_backlog                = (m_tlas == nullptr) || World::IsWarmingUp();
            // Bound both scratch memory and time spent queuing work before the editor can
            // process input again. Compaction can retire a full batch on the next pass.
            // Every frame with a build also rebuilds the whole TLAS, so a few larger batches cost less than many small ones.
            const uint32_t blas_builds_per_frame    = large_backlog ? 2048u : 16u;
            const uint64_t blas_triangles_per_frame = large_backlog ? 5000000ull : 150000ull;
            const double blas_cpu_budget_ms         = large_backlog ? 18.0 : 1.0;
            const auto blas_start                 = chrono::steady_clock::now();
            uint64_t blas_triangles               = 0;

            static chrono::steady_clock::time_point burst_start     = {};
            static uint32_t burst_built_total                       = 0;
            static uint32_t burst_frames                            = 0;

            uint32_t attempts       = 0;
            uint32_t blas_built     = 0;
            uint32_t blas_remaining = 0;
            const uint32_t blas_total = frame_blas_total;

            // A failed in-place copy leaves the allocation resident but its
            // geometry stale. Retry builds and keep refits pending until the
            // upload pass has submitted those edits successfully.
            const bool deferred_mesh = GeometryBuffer::HasDeferredMeshUploads();
            RHI_Buffer* vertex_buffer = deferred_mesh ? nullptr : GeometryBuffer::GetVertexBuffer();
            RHI_Buffer* index_buffer  = GeometryBuffer::GetIndexBuffer();
            const uint64_t vb_address = vertex_buffer ? RHI_Device::GetBufferDeviceAddress(vertex_buffer->GetRhiResource()) : 0;
            const uint32_t vb_stride  = vertex_buffer ? vertex_buffer->GetStride() : 0;
            const uint64_t ib_address = index_buffer ? RHI_Device::GetBufferDeviceAddress(index_buffer->GetRhiResource()) : 0;

            struct PendingBlasEntry
            {
                Render* render  = nullptr;
                bool used_detail = false;
            };
            static vector<RHI_BlasBuildItem> batch_items;
            static vector<PendingBlasEntry> batch_entries;
            batch_items.clear();
            batch_entries.clear();

            if (vb_address != 0 && ib_address != 0)
            {
                batch_items.reserve(min<size_t>(ray_tracing_build_work.size(), blas_builds_per_frame));
                batch_entries.reserve(min<size_t>(ray_tracing_build_work.size(), blas_builds_per_frame));
            }

            for (Render* render : ray_tracing_build_work)
            {
                const bool finest  = needs_finest_blas(reference, render);
                const bool release = !finest && render->GetMesh() && render->GetMesh()->HasReferenceGeometry(render->GetSubMeshIndex());
                if (release || !render->HasAccelerationStructure(finest))
                {
                    if (vb_address != 0 && ib_address != 0)
                    {
                        const uint32_t triangles = finest && render->GetMesh() && render->GetIndexCount() ?
                            render->GetMesh()->GetBlasRange(render->GetSubMeshIndex(), true).index_count / 3 : render->GetIndexCount() / 3;
                        const double elapsed_ms = chrono::duration<double, milli>(chrono::steady_clock::now() - blas_start).count();
                        // Always allow one build to make progress, even for a large mesh.
                        if ((!finest || attempts < blas_builds_per_frame) && (batch_items.empty() || (batch_items.size() < blas_builds_per_frame &&
                            blas_triangles + triangles <= blas_triangles_per_frame && elapsed_ms < blas_cpu_budget_ms)))
                        {
                            // the replacement is built in this same batch, so the mesh is never absent from a frame
                            if (release) render->GetMesh()->ReleaseReferenceGeometry(render->GetSubMeshIndex());
                            RHI_BlasBuildItem item = {};
                            bool used_detail       = false;
                            if (render->PrepareBlasBuild(finest, vb_address, vb_stride, ib_address, item, used_detail))
                            {
                                ++attempts;
                                batch_items.push_back(item);
                                batch_entries.push_back({ render, used_detail });
                                blas_triangles += item.primitive_count;
                            }
                        }
                        else
                        {
                            blas_remaining++;
                        }
                    }
                    else
                    {
                        blas_remaining++;
                    }
                }
            }

            if (!batch_items.empty())
            {
                if (burst_frames == 0)
                {
                    burst_start       = blas_start;
                    burst_built_total = 0;
                }

                RHI_AccelerationStructure::BuildBottomLevelBatch(batch_items, upload_timeline, upload_value);

                for (const PendingBlasEntry& entry : batch_entries)
                {
                    entry.render->FinalizeBlasBuild(entry.used_detail);
                    if (entry.render->HasAccelerationStructure(needs_finest_blas(reference, entry.render)))
                    {
                        blas_built++;
                    }
                }

                burst_built_total += blas_built;
                burst_frames++;
            }

            // refit blas for deformable meshes (cloth, skinned, etc.)
            {
                RHI_AccelerationStructure::RefitBatch batch;
                for (Render* render : ray_tracing_build_work)
                {
                    if (!deferred_mesh && render->NeedsBlasRefit() && render->HasAccelerationStructure())
                    {
                        if (!blas_refit_done) RHI_CommandList::BeginPass("blas_refit");
                        render->RefitAccelerationStructure();
                        render->SetNeedsBlasRefit(false);
                        blas_refit_done = true;
                        frame_blas_refit++;
                    }
                }
            }

            if (blas_refit_done) RHI_CommandList::EndPass();

            frame_blas_built     = blas_built;
            frame_blas_remaining = blas_remaining;
            blas_burst_done = (blas_remaining == 0);
            blas_built_this_frame = blas_built > 0;

            // Both backends barrier BLAS writes before TLAS construction, then TLAS
            // writes before tracing. Compute batch B follows A on the same queue.
            // Only initial preparation needs a blackout; runtime additions are safe
            // to trace this frame, with still-unbuilt meshes omitted below.
            m_pass_state.skip_rt_trace = !m_tlas && (blas_built_this_frame || !blas_burst_done);

            // Reserve the small streaming arena between terrain chunks.
            // Avoid synchronous file logging for each few meshes streamed.
            if (blas_burst_done && blas_built > 0)
            {
                RHI_AccelerationStructure::TrimSharedBlasScratch();
                if (burst_built_total >= 128)
                {
                    const double burst_ms = chrono::duration<double, milli>(chrono::steady_clock::now() - burst_start).count();
                    SP_LOG_INFO("Ray tracing: BLAS build burst complete (%u BLAS built in %.1f ms across %u frames, last frame %u, total %u)",
                        burst_built_total, burst_ms, burst_frames, blas_built, blas_total);
                }
                burst_built_total   = 0;
                burst_frames        = 0;
            }

            RHI_CommandList::EndMarker();
            SP_PROFILE_CPU_END();
        }

        auto publish_blas_status = [&]()
        {
            const uint32_t compacting_pending = RHI_AccelerationStructure::GetCompactionPendingCount();
            s_blas_status.built_this_frame    = frame_blas_built;
            s_blas_status.refit_this_frame    = frame_blas_refit;
            s_blas_status.remaining           = frame_blas_remaining;
            s_blas_status.total               = frame_blas_total;
            s_blas_status.compacting_pending  = compacting_pending;
            if (frame_blas_built > 0 || frame_blas_remaining > 0)
            {
                const uint32_t pending_total = frame_blas_built + frame_blas_remaining;
                s_blas_status.session_total  = max(s_blas_status.session_total, pending_total);
                s_blas_status.session_built  = s_blas_status.session_total > frame_blas_remaining ? (s_blas_status.session_total - frame_blas_remaining) : 0u;
            }
            else if (compacting_pending == 0)
            {
                s_blas_status.session_built = 0;
                s_blas_status.session_total = 0;
            }
            s_blas_status.active = frame_blas_built > 0 || frame_blas_remaining > 0 || compacting_pending > 0;
        };

        // Wait for the initial resident set, but keep an existing scene current while
        // newly spawned geometry is budgeted in. Never retain invalidated BLAS references.
        Terrain* preparing_terrain = Terrain::FindActive();
        const uint32_t compact_budget = (!m_tlas || World::IsWarmingUp()) ? 2048u :
            (frame_blas_built >= 256u || frame_blas_remaining >= 256u) ? 512u : 256u;
        // no tlas references the initial burst yet, compacting as builds retire keeps the whole scene from sitting uncompacted at once
        if (!m_tlas && !blas_burst_done)
        {
            RHI_CommandList::BeginMarker("blas_compact");
            RHI_AccelerationStructure::CompactBottomLevels(compact_budget);
            RHI_CommandList::EndMarker();
        }
        if ((!blas_burst_done && !m_tlas) || Spline::HasPendingRoadWork() || (preparing_terrain && preparing_terrain->IsGenerating()))
        {
            publish_blas_status();
            m_pass_state.skip_rt_trace = true;
            return;
        }

        // every path below rebuilds or drops the tlas, so it never keeps pointing at pre-compaction storage
        RHI_CommandList::BeginMarker("blas_compact");
        // A compaction changes BLAS addresses and forces a full TLAS build.
        // Group small streaming bursts, still draining retired memory every frame.
        const bool defer_compact = m_tlas &&
            !World::IsWarmingUp() && frame_blas_remaining && RHI_AccelerationStructure::GetCompactionPendingCount() < 128u;
        const bool blas_compacted = RHI_AccelerationStructure::CompactBottomLevels(defer_compact ? 0u : compact_budget);
        RHI_CommandList::EndMarker();
        publish_blas_status();

        if (mode == TlasMode::Hybrid) update_distant_shadows();

        RHI_Buffer* geometry_info_buffer = GetBuffer(Renderer_Buffer::GeometryInfo);
        // Collect against the mode limit before sizing the GPU table so the old allocation cannot truncate the count.
        const size_t geometry_capacity = geometry_info_buffer ? geometry_limit : 0;

        // static scenes keep a valid tlas, only rebuild when transforms, materials, or blas move
        bool tlas_scene_changed      = false;
        bool structural_tlas_rebuild = false;
        {
            const bool tlas_non_compact_rebuild =
                !m_tlas ||
                ray_tracing_membership_dirty ||
                materials_uploaded_this_frame ||
                blas_built_this_frame;
            structural_tlas_rebuild =
                tlas_non_compact_rebuild ||
                blas_compacted ||
                !tlas_layout_valid ||
                tlas_instances.empty() ||
                single_tlas_caches.size() != ray_tracing_renders.size() ||
                tlas_output_offsets.size() != ray_tracing_renders.size();
            materials_uploaded_this_frame = false;

            tlas_scene_changed = tlas_non_compact_rebuild || blas_refit_done;

            // instanced renders are culled around the camera, a stale set is as good as a moved entity
            {
                const Vector3 camera_position = Renderer::view().frame.camera_position;
                SP_PROFILE_CPU_START("rt_instanced_cache");
                // Both lists follow the same stable render order. Identity checks
                // invalidate shifted slots after membership changes or entity reuse.
                const bool instanced_count_changed = instanced_tlas_caches.size() != ray_tracing_instanced_renders.size();
                structural_tlas_rebuild |= instanced_count_changed;
                tlas_scene_changed      |= instanced_count_changed;
                instanced_tlas_caches.resize(ray_tracing_instanced_renders.size());
                static vector<pair<float, const Render::InstanceBoundsGroup*>> candidate_groups;
                uint32_t group_work_count = 0;
                // Several nearby streams drift together. Share one TLAS
                // rebuild across them, bounding the optional CPU work by
                // candidate count. Hard limits and edits are always serviced.
                uint32_t distance_refreshes = 0;
                size_t distance_candidates = 0;
                const float cull_margin   = instanced_tlas_hysteresis;
                // Check independent headers in parallel, then spend the drift budget in scene order.
                struct Refresh { TlasRefresh reason; float radius; };
                static vector<Refresh> refresh;
                const uint32_t count = static_cast<uint32_t>(ray_tracing_instanced_renders.size());
                refresh.resize(count);
                const bool full_transport = reference || IsRestirActive();
                auto check = [&](uint32_t first, uint32_t last)
                {
                    for (uint32_t i = first; i < last; ++i)
                        refresh[i].reason = check_instanced_tlas(instanced_tlas_caches[i], ray_tracing_instanced_renders[i], camera_position, full_transport, refresh[i].radius);
                };
                if (count >= 256)
                    ThreadPool::ParallelLoop(check, count);
                else
                    check(0, count);

                for (uint32_t i = 0; i < count; ++i)
                {
                    const TlasRefresh reason = refresh[i].reason;
                    if (reason == TlasRefresh::Current)
                        continue;
                    InstancedTlasCache& cache = instanced_tlas_caches[i];
                    if (reason == TlasRefresh::Clear)
                    {
                        const bool cleared = !cache.instances.empty();
                        structural_tlas_rebuild |= cleared;
                        tlas_scene_changed      |= cleared;
                        cache = {};
                        continue;
                    }

                    if (reason == TlasRefresh::Distance)
                    {
                        // Always make the original three refreshes, including
                        // when a single dense stream fills the soft budget.
                        if (distance_refreshes >= 16 || (distance_refreshes >= 3 && distance_candidates >= 8192))
                            continue;
                        ++distance_refreshes;
                    }
                    Render* render = ray_tracing_instanced_renders[i];
                    Material* material = render->GetMaterial();
                    const bool empty_before = cache.instances.empty();
                    begin_instanced_tlas_refresh(cache, render, material, camera_position, refresh[i].radius);

                    const float cull_radius    = cache.cull_radius + cull_margin;
                    const float cull_radius_sq = cull_radius * cull_radius;
                    candidate_groups.clear();
                    size_t candidate_instance_count = 0;
                    for (const Render::InstanceBoundsGroup& group : render->GetInstanceBoundsGroups())
                    {
                        const float dist_sq = Vector3::DistanceSquared(camera_position, group.bounds.GetClosestPoint(camera_position));
                        if (dist_sq > cull_radius_sq)
                        {
                            continue;
                        }
                        candidate_groups.emplace_back(dist_sq, &group);
                        candidate_instance_count += group.count;
                    }

                    if (reason == TlasRefresh::Distance)
                        distance_candidates += candidate_instance_count;

                    // The header is up to date. A refresh that stays empty
                    // changes no TLAS slots, even after a material edit.
                    if (candidate_groups.empty())
                    {
                        if (empty_before) continue;
                        cache.ClearOutputs();
                        structural_tlas_rebuild = true;
                        tlas_scene_changed      = true;
                        continue;
                    }

                    // bound per-render collection to the tlas geometry table capacity, keeping the nearest groups first
                    if (geometry_capacity > 0 && candidate_instance_count > geometry_capacity)
                    {
                        sort(candidate_groups.begin(), candidate_groups.end(), [](const auto& a, const auto& b)
                        {
                            return a.first < b.first;
                        });
                    }

                    size_t queued_instances = 0;
                    for (const auto& [dist_sq, group] : candidate_groups)
                    {
                        if (geometry_capacity > 0 && queued_instances >= geometry_capacity)
                        {
                            break;
                        }
                        if (group_work.size() <= group_work_count)
                        {
                            group_work.emplace_back();
                        }
                        InstancedTlasGroupWork& work = group_work[group_work_count++];
                        work.cache_index = static_cast<uint32_t>(i);
                        work.render      = render;
                        work.material    = material;
                        work.group       = group;
                        queued_instances += group->count;
                    }
                }

                if (group_work_count > 0)
                {
                    auto build_groups = [&](uint32_t first, uint32_t last)
                    {
                        for (uint32_t w = first; w < last; ++w)
                        {
                            build_instanced_tlas_group(group_work[w], instanced_tlas_caches[group_work[w].cache_index]);
                        }
                    };
                    if (group_work_count >= 4)
                    {
                        ThreadPool::ParallelLoop(build_groups, group_work_count);
                    }
                    else
                    {
                        build_groups(0, group_work_count);
                    }

                    // Camera drift can select the same instances even when the candidate
                    // groups change. Compare the final clipped sequence, including slot
                    // identities for ReSTIR and hit data such as per-render UV overrides.
                    auto unchanged = [&](const InstancedTlasCache& cache, uint32_t first, uint32_t end)
                    {
                        size_t offset = 0;
                        for (uint32_t w = first; w < end && offset < geometry_capacity; ++w)
                        {
                            const auto& work = group_work[w];
                            const size_t take = min(work.instances.size(), geometry_capacity - offset);
                            if (!take) continue;
                            if (offset + take > cache.instances.size() ||
                                memcmp(cache.source_indices.data() + offset, work.source_indices.data(), take * sizeof(uint32_t)) ||
                                memcmp(cache.instances.data() + offset, work.instances.data(), take * sizeof(RHI_AccelerationStructureInstance)) ||
                                memcmp(cache.geometry_infos.data() + offset, work.geometry_infos.data(), take * sizeof(Sb_GeometryInfo)))
                                return false;
                            offset += take;
                        }
                        return offset == cache.instances.size();
                    };

                    // Work items are in cache then group order, preserving the serial layout.
                    for (uint32_t first = 0, end; first < group_work_count; first = end)
                    {
                        const uint32_t index = group_work[first].cache_index;
                        InstancedTlasCache& cache = instanced_tlas_caches[index];
                        end = first + 1;
                        while (end < group_work_count && group_work[end].cache_index == index) ++end;
                        if (!structural_tlas_rebuild && refresh[index].reason != TlasRefresh::Required && unchanged(cache, first, end))
                            continue;

                        structural_tlas_rebuild = true;
                        tlas_scene_changed      = true;
                        cache.ClearOutputs();
                        for (uint32_t w = first; w < end && cache.instances.size() < geometry_capacity; ++w)
                        {
                            const auto& work = group_work[w];
                            const size_t take = min(work.instances.size(), geometry_capacity - cache.instances.size());
                            if (!take) continue;
                            cache.instances.insert(cache.instances.end(), work.instances.begin(), work.instances.begin() + take);
                            cache.geometry_infos.insert(cache.geometry_infos.end(), work.geometry_infos.begin(), work.geometry_infos.begin() + take);
                            cache.source_indices.insert(cache.source_indices.end(), work.source_indices.begin(), work.source_indices.begin() + take);
                        }
                    }
                }
                SP_PROFILE_CPU_END();
            }

            // fast incremental path: when membership and structure are intact, scan in parallel for only the
            // handful of renders whose transform, material, BLAS, decals, or UVs changed and patch their slots in place
            if (!structural_tlas_rebuild)
            {
                SP_PROFILE_CPU_START("rt_instance_prepare");
                const uint32_t render_count = static_cast<uint32_t>(ray_tracing_renders.size());
                const uint32_t jobs         = min(render_count, 32u);
                static array<vector<uint32_t>, 32> chunk_dirty_instances;
                static array<vector<uint32_t>, 32> chunk_dirty_geometries;
                atomic<bool> fallback_to_full{ false };

                auto scan_chunk = [&](uint32_t first_job, uint32_t last_job)
                {
                    for (uint32_t job = first_job; job < last_job; ++job)
                    {
                        vector<uint32_t>& dirty_inst = chunk_dirty_instances[job];
                        vector<uint32_t>& dirty_geom = chunk_dirty_geometries[job];
                        dirty_inst.clear();
                        dirty_geom.clear();

                        const uint32_t begin = render_count * job / jobs;
                        const uint32_t end   = render_count * (job + 1) / jobs;
                        for (uint32_t i = begin; i < end; ++i)
                        {
                            if (fallback_to_full.load(memory_order_relaxed))
                            {
                                return;
                            }

                            Render* render         = ray_tracing_renders[i];
                            SingleTlasCache& cache = single_tlas_caches[i];
                            const bool instanced   = render->HasInstancing();
                            if (instanced != cache.instanced)
                            {
                                fallback_to_full.store(true, memory_order_relaxed);
                                return;
                            }
                            if (instanced)
                            {
                                continue;
                            }

                            Entity* entity                = render->GetEntity();
                            Material* material            = render->GetMaterial();
                            const uint64_t device_address = material ? render->GetAccelerationStructureDeviceAddress() : 0;
                            const bool eligible           = material != nullptr && device_address != 0;
                            if (eligible != cache.valid)
                            {
                                fallback_to_full.store(true, memory_order_relaxed);
                                return;
                            }
                            if (!eligible || tlas_output_counts[i] != 1)
                            {
                                continue;
                            }

                            const uint64_t entity_id          = entity->GetObjectId();
                            const uint64_t transform_revision = entity->GetTransformRevision();
                            const uint32_t mat_index          = material->GetIndex();
                            const uint32_t mat_revision       = material->GetRevision();
                            const bool transform_changed      = cache.entity_id != entity_id || cache.transform_revision != transform_revision;
                            const bool blas_or_mat_changed    = cache.instance.device_address != device_address || cache.instance.instance_custom_index != mat_index;
                            const bool uv_or_mat_rev_changed  = cache.material_revision != mat_revision ||
                                memcmp(&cache.material_override, &render->GetMaterialOverride(), sizeof(MaterialOverride)) != 0;
                            const bool has_decals             = !render->GetDecals().empty() || cache.geometry.decal_count != 0;

                            if (!transform_changed && !blas_or_mat_changed && !uv_or_mat_rev_changed && !has_decals && !cache.is_skinned)
                            {
                                continue;
                            }

                            if (!render->GetVertexBuffer() || !render->GetIndexBuffer())
                            {
                                fallback_to_full.store(true, memory_order_relaxed);
                                return;
                            }

                            const Matrix& m = entity->GetMatrix();
                            if (transform_changed)
                            {
                                cache.transform_traceable = is_transform_traceable(m);
                            }
                            if (!cache.transform_traceable || !is_bounding_box_traceable(render->GetBoundingBox()))
                            {
                                fallback_to_full.store(true, memory_order_relaxed);
                                return;
                            }

                            const GeometryRange range = render->GetMesh()->GetBlasRange(render->GetSubMeshIndex());
                            if (transform_changed ||
                                blas_or_mat_changed ||
                                cache.instance.flags != tlas_instance_flags(material) ||
                                cache.instance.mask != tlas_instance_mask(render, material) ||
                                cache.geometry.vertex_offset != range.vertex_offset ||
                                cache.geometry.index_offset != range.index_offset)
                            {
                                cache.entity_id          = entity_id;
                                cache.transform_revision = transform_revision;
                                build_tlas_instance(render, material, m, device_address, cache.instance, cache.geometry);
                            }
                            cache.material_revision = mat_revision;
                            cache.material_override = render->GetMaterialOverride();
                            cache.is_skinned        = render->GetMesh()->IsSkinned();
                            if (cache.is_skinned && !set_skinned_instance_transform(render, m, cache.instance))
                            {
                                fallback_to_full.store(true, memory_order_relaxed);
                                return;
                            }
                            fill_uv_draw_fields_from_render(cache.geometry, render);
                            cache.geometry.decal_offset = 0;
                            cache.geometry.decal_count  = 0;
                            if (!render->GetDecals().empty())
                            {
                                const auto decal_it = m_decal_ranges.find(render);
                                if (decal_it != m_decal_ranges.end())
                                {
                                    cache.geometry.decal_offset = decal_it->second.first;
                                    cache.geometry.decal_count  = decal_it->second.second;
                                }
                            }

                            const uint32_t slot = tlas_output_offsets[i];
                            if (memcmp(&tlas_instances[slot], &cache.instance, sizeof(RHI_AccelerationStructureInstance)) != 0)
                            {
                                tlas_instances[slot] = cache.instance;
                                dirty_inst.push_back(slot);
                            }
                            if (memcmp(&tlas_geometry_infos[slot], &cache.geometry, sizeof(Sb_GeometryInfo)) != 0)
                            {
                                tlas_geometry_infos[slot] = cache.geometry;
                                dirty_geom.push_back(slot);
                            }
                        }
                    }
                };

                if (jobs > 0)
                {
                    ThreadPool::ParallelLoop(scan_chunk, jobs);
                }
                SP_PROFILE_CPU_END();

                if (!fallback_to_full.load(memory_order_relaxed))
                {
                    static vector<uint32_t> dirty_instance_slots;
                    static vector<uint32_t> dirty_geometry_slots;
                    dirty_instance_slots.clear();
                    dirty_geometry_slots.clear();
                    for (uint32_t j = 0; j < jobs; ++j)
                    {
                        dirty_instance_slots.insert(dirty_instance_slots.end(), chunk_dirty_instances[j].begin(), chunk_dirty_instances[j].end());
                        dirty_geometry_slots.insert(dirty_geometry_slots.end(), chunk_dirty_geometries[j].begin(), chunk_dirty_geometries[j].end());
                    }

                    if (dirty_instance_slots.empty() && dirty_geometry_slots.empty() && !blas_refit_done)
                    {
                        return;
                    }

                    if (!dirty_geometry_slots.empty() && geometry_info_buffer)
                    {
                        if (void* mapped = geometry_info_buffer->GetMappedData())
                        {
                            Sb_GeometryInfo* dst = static_cast<Sb_GeometryInfo*>(mapped);
                            uint32_t min_slot    = UINT32_MAX;
                            uint32_t max_slot    = 0;
                            for (const uint32_t slot : dirty_geometry_slots)
                            {
                                dst[slot] = tlas_geometry_infos[slot];
                                min_slot  = min(min_slot, slot);
                                max_slot  = max(max_slot, slot);
                            }
                            if (min_slot <= max_slot)
                            {
                                geometry_info_buffer->MarkDirty(
                                    static_cast<uint64_t>(min_slot) * sizeof(Sb_GeometryInfo),
                                    static_cast<uint64_t>(max_slot - min_slot + 1) * sizeof(Sb_GeometryInfo)
                                );
                            }
                        }
                        else if (!upload_sparse_tlas_geometry(geometry_info_buffer, dirty_geometry_slots))
                        {
                            tlas_layout_valid = upload_tlas_geometry(geometry_info_buffer);
                        }
                    }

                    if (!dirty_instance_slots.empty() || blas_refit_done)
                    {
                        RHI_CommandList::BeginPass("rt_tlas_update");
                        m_tlas->UpdateTopLevel(tlas_instances, dirty_instance_slots);
                        RHI_CommandList::EndPass();
                    }

                    if (tlas_scene_changed || !dirty_instance_slots.empty() || !dirty_geometry_slots.empty())
                    {
                        ++m_pass_state.path_tracing.scene_revision;
                    }
                    return;
                }
            }

            // moving geometry must match this frame's gbuffer: tracing against last frame's
            // transforms causes alternating self-intersections in shadows and reflections.
        }

        // full tlas rebuild
        {
            SP_PROFILE_CPU_START("rt_instance_prepare");
            RHI_CommandList::BeginMarker("tlas_build");

            if (!m_tlas)
            {
                m_tlas = make_unique<RHI_AccelerationStructure>(RHI_AccelerationStructureType::Top, "world_tlas");
            }

            vector<RHI_AccelerationStructureInstance>& instances = tlas_instances;
            vector<Sb_GeometryInfo>& geometry_infos              = tlas_geometry_infos;

            single_tlas_caches.resize(ray_tracing_renders.size());
            uint32_t invalid_transforms   = 0;
            const char* first_invalid_name = nullptr;

            // Each render owns a stable output slot. Preparation only reads scene state;
            // the main thread compacts the results and submits GPU work afterwards.
            const uint32_t render_count = static_cast<uint32_t>(ray_tracing_renders.size());
            const uint32_t jobs = min(render_count, 32u);
            if (jobs > 0)
            ThreadPool::ParallelLoop([&](uint32_t first_job, uint32_t last_job)
            {
                const uint32_t begin = render_count * first_job / jobs;
                const uint32_t end = render_count * last_job / jobs;
                for (uint32_t i = begin; i < end; ++i)
                {
                    Render* render = ray_tracing_renders[i];
                    SingleTlasCache& cache = single_tlas_caches[i];
                    const bool was_valid = cache.valid;
                    cache.valid = false;
                    cache.invalid_transform = false;
                    cache.instanced = render->HasInstancing();
                    if (cache.instanced) continue;
                    Entity* entity = render->GetEntity();
                    Material* material = render->GetMaterial();
                    if (!material) continue;
                    const uint64_t device_address = render->GetAccelerationStructureDeviceAddress();
                    if (!device_address || !render->GetVertexBuffer() || !render->GetIndexBuffer()) continue;
                    const uint64_t transform_revision = entity->GetTransformRevision();
                    const bool transform_changed = cache.entity_id != entity->GetObjectId() ||
                        cache.transform_revision != transform_revision;
                    // Fast path for static, non-skinned renders with no decals and unchanged material/BLAS.
                    if (was_valid && !transform_changed && cache.material_revision == material->GetRevision() &&
                        cache.instance.mask == tlas_instance_mask(render, material) &&
                        cache.instance.flags == tlas_instance_flags(material) &&
                        cache.instance.device_address == device_address &&
                        has_blas_range(cache.geometry, render) &&
                        cache.instance.instance_custom_index == material->GetIndex() &&
                        !render->GetMesh()->IsSkinned() &&
                        render->GetDecals().empty() &&
                        cache.geometry.decal_count == 0)
                    {
                        fill_uv_draw_fields_from_render(cache.geometry, render);
                        cache.material_revision = material->GetRevision();
                        cache.material_override = render->GetMaterialOverride();
                        cache.is_skinned        = false;
                        cache.valid = true;
                        continue;
                    }
                    const GeometryRange range = render->GetMesh()->GetBlasRange(render->GetSubMeshIndex());
                    const Matrix& m = entity->GetMatrix();
                    if (transform_changed)
                        cache.transform_traceable = is_transform_traceable(m);
                    // Geometry bounds can change independently through skinning;
                    // static matrix validation only needs repeating after a pose edit.
                    if (!cache.transform_traceable || !is_bounding_box_traceable(render->GetBoundingBox()))
                    {
                        cache.invalid_transform = true;
                        continue;
                    }
                    if (transform_changed ||
                        cache.instance.device_address != device_address ||
                        cache.instance.instance_custom_index != material->GetIndex() ||
                        cache.instance.flags != tlas_instance_flags(material) ||
                        cache.instance.mask != tlas_instance_mask(render, material) ||
                        cache.geometry.vertex_offset != range.vertex_offset ||
                        cache.geometry.index_offset != range.index_offset)
                    {
                        cache.entity_id = entity->GetObjectId();
                        cache.transform_revision = transform_revision;
                        build_tlas_instance(render, material, m, device_address, cache.instance, cache.geometry);
                    }
                    cache.material_revision = material->GetRevision();
                    cache.material_override = render->GetMaterialOverride();
                    cache.is_skinned        = render->GetMesh()->IsSkinned();
                    if (cache.is_skinned && !set_skinned_instance_transform(render, m, cache.instance))
                    {
                        cache.invalid_transform = true;
                        continue;
                    }
                    fill_uv_draw_fields_from_render(cache.geometry, render);
                    // decal ranges were staged by draw preparation earlier this frame and are only read here
                    cache.geometry.decal_offset = 0;
                    cache.geometry.decal_count  = 0;
                    if (!render->GetDecals().empty())
                    {
                        const auto range = m_decal_ranges.find(render);
                        if (range != m_decal_ranges.end())
                        {
                            cache.geometry.decal_offset = range->second.first;
                            cache.geometry.decal_count  = range->second.second;
                        }
                    }
                    cache.valid = true;
                }
            }, jobs);
            SP_PROFILE_CPU_START("rt_compact");

            // each render's output slot comes from a prefix sum, then the copies run in parallel
            vector<uint32_t>& output_offsets = tlas_output_offsets;
            vector<uint32_t>& output_counts  = tlas_output_counts;
            static vector<uint32_t> instanced_slots;
            static vector<uint32_t> instanced_indices;
            output_offsets.assign(render_count, 0);
            output_counts.assign(render_count, 0);
            instanced_slots.resize(render_count);
            instanced_indices.clear();
            uint32_t output_count    = 0;
            size_t total_geometries  = 0;
            // primary hit history and reconnection vertices both cache tlas slots, one identity per slot lets
            // the temporal pass follow an instance to its new slot when streaming or culling compacts the list
            // moving transforms preserve identity, geometry replacement does not
            auto& slot_keys = restir_instances.slot_keys;
            slot_keys.clear();
            auto slot_key = [](uint64_t owner, uint64_t blas_address, uint64_t geometry)
            {
                uint64_t key = 14695981039346656037ull;
                key = (key ^ owner) * 1099511628211ull;
                key = (key ^ blas_address) * 1099511628211ull;
                key = (key ^ geometry) * 1099511628211ull;
                return key;
            };
            // assign non-instanced renders first so dense scatter cannot evict unique world geometry,
            // and clamp to geometry_capacity before allocating output buffers
            for (uint32_t i = 0; i < render_count; ++i)
            {
                const SingleTlasCache& cache = single_tlas_caches[i];
                if (cache.instanced)
                {
                    instanced_slots[i] = static_cast<uint32_t>(instanced_indices.size());
                    instanced_indices.push_back(i);
                    continue;
                }
                if (cache.valid)
                {
                    ++total_geometries;
                    if (output_count < geometry_capacity)
                    {
                        output_offsets[i] = output_count++;
                        output_counts[i]  = 1;
                        if (track_restir_slots)
                        {
                            slot_keys.push_back(slot_key(cache.entity_id, cache.instance.device_address, (static_cast<uint64_t>(cache.geometry.vertex_offset) << 31) ^ cache.geometry.index_offset));
                        }
                    }
                }
                else if (cache.invalid_transform)
                {
                    ++invalid_transforms;
                    if (!first_invalid_name)
                    {
                        first_invalid_name = ray_tracing_renders[i]->GetEntity()->GetObjectName().c_str();
                    }
                }
            }
            for (uint32_t i : instanced_indices)
            {
                const InstancedTlasCache& instances_cache = instanced_tlas_caches[instanced_slots[i]];
                const size_t cache_size = instances_cache.instances.size();
                total_geometries += cache_size;
                const uint32_t remaining = geometry_capacity > output_count ? static_cast<uint32_t>(geometry_capacity - output_count) : 0;
                const uint32_t take      = min(static_cast<uint32_t>(cache_size), remaining);
                output_offsets[i] = output_count;
                output_counts[i]  = take;
                if (track_restir_slots)
                {
                    for (uint32_t k = 0; k < take; ++k)
                    {
                        slot_keys.push_back(slot_key(instances_cache.render_id, instances_cache.blas_address, (1ull << 63) | instances_cache.source_indices[k]));
                    }
                }
                output_count += take;
            }
            if (geometry_info_buffer && output_count > geometry_info_buffer->GetElementCount())
            {
                uint32_t capacity = geometry_info_capacity;
                while (capacity < output_count)
                    capacity *= 2;
                geometry_info_buffer = ResizeGeometryInfoBuffer(capacity);
                SP_LOG_INFO("Ray tracing: expanded geometry info for %u instances to %u slots", output_count, capacity);
            }
            instances.resize(output_count);
            geometry_infos.resize(output_count);
            auto copy_outputs = [&](uint32_t first, uint32_t last)
            {
                for (uint32_t i = first; i < last; ++i)
                {
                    const uint32_t count = output_counts[i];
                    if (count == 0)
                    {
                        continue;
                    }
                    const SingleTlasCache& cache = single_tlas_caches[i];
                    const uint32_t offset        = output_offsets[i];
                    if (cache.instanced)
                    {
                        const InstancedTlasCache& instanced = instanced_tlas_caches[instanced_slots[i]];
                        copy_n(instanced.instances.begin(), count, instances.begin() + offset);
                        copy_n(instanced.geometry_infos.begin(), count, geometry_infos.begin() + offset);
                    }
                    else if (cache.valid)
                    {
                        instances[offset]      = cache.instance;
                        geometry_infos[offset] = cache.geometry;
                    }
                }
            };
            if (render_count >= 256)
            {
                ThreadPool::ParallelLoop(copy_outputs, render_count);
            }
            else if (render_count > 0)
            {
                copy_outputs(0, render_count);
            }

            SP_PROFILE_CPU_END();
            // log only when the count moves so a persistent bad entity does not spam every frame
            static uint32_t last_invalid_transforms = 0;
            if (invalid_transforms != last_invalid_transforms)
            {
                if (invalid_transforms > 0)
                {
                    SP_LOG_WARNING(
                        "Ray tracing: %u instances have a non finite or out of range transform and were excluded from the tlas, first is '%s'",
                        invalid_transforms,
                        first_invalid_name ? first_invalid_name : "unknown"
                    );
                }

                last_invalid_transforms = invalid_transforms;
            }

            // the table is written and read in lockstep with the instances, so a scene that outgrows the
            // buffer drops the tail of both rather than writing past the end of the allocation
            if (total_geometries > geometry_capacity)
            {
                SP_LOG_WARNING(
                    "Ray tracing: %zu geometries exceed the geometry info buffer's %zu, dropping the rest",
                    total_geometries,
                    geometry_capacity
                );
            }

            // clearing the reservoirs whenever the instance list changed left restir without temporal reuse
            // in every world that streams or culls geometry around the camera, the list changes on most frames
            // of a walk there, the history now keeps its samples and looks their instances up in a remap table,
            // only the samples whose instance left the tlas are dropped
            {
                // identities of the tlas being traced and of the tlas the reservoir history was written against
                auto& tlas_slot_keys    = restir_instances.tlas_slot_keys;
                auto& history_slot_keys = restir_instances.history_slot_keys;
                if (!track_restir_slots)
                {
                    tlas_slot_keys.clear();
                    history_slot_keys.clear();
                    m_pass_state.restir.history_invalid      = true;
                    m_pass_state.restir.instance_remap_count = 0;
                }
                else if (slot_keys != tlas_slot_keys)
                {
                    SP_PROFILE_CPU_START("rt_restir_remap");

                    // a pending remap means the history is older than the tlas being replaced, its identities stay
                    if (m_pass_state.restir.instance_remap_count == 0)
                    {
                        history_slot_keys.swap(tlas_slot_keys);
                    }
                    tlas_slot_keys = slot_keys;

                    RHI_Buffer* remap_buffer     = GetBuffer(Renderer_Buffer::RestirInstanceRemap);
                    const uint32_t history_count = static_cast<uint32_t>(history_slot_keys.size());
                    const uint32_t current_count = static_cast<uint32_t>(tlas_slot_keys.size());
                    const bool history_tracked   = cvar_restir_pt.GetValueAs<bool>() && !m_pass_state.restir.history_invalid && history_count > 0 && remap_buffer && history_count <= remap_buffer->GetElementCount();
                    if (!history_tracked)
                    {
                        m_pass_state.restir.history_invalid      = true;
                        m_pass_state.restir.instance_remap_count = 0;
                    }
                    else
                    {
                        // open addressing over the current identities, a free cell holds the invalid slot
                        constexpr uint32_t invalid_slot = 0xFFFFFFFFu;
                        auto& table_keys  = restir_instances.table_keys;
                        auto& table_slots = restir_instances.table_slots;
                        auto& remap       = restir_instances.remap;
                        uint32_t table_size = 16;
                        while (table_size < current_count * 2u)
                        {
                            table_size <<= 1;
                        }
                        const uint32_t table_mask = table_size - 1;
                        table_keys.resize(table_size);
                        table_slots.assign(table_size, invalid_slot);
                        auto table_home = [table_mask](uint64_t key) { return static_cast<uint32_t>((key * 0x9E3779B97F4A7C15ull) >> 32) & table_mask; };
                        for (uint32_t slot = 0; slot < current_count; ++slot)
                        {
                            const uint64_t key = tlas_slot_keys[slot];
                            uint32_t cell      = table_home(key);
                            while (table_slots[cell] != invalid_slot)
                            {
                                cell = (cell + 1) & table_mask;
                            }
                            table_keys[cell]  = key;
                            table_slots[cell] = slot;
                        }

                        remap.resize(history_count);
                        auto lookup = [&](uint32_t first, uint32_t last)
                        {
                            for (uint32_t slot = first; slot < last; ++slot)
                            {
                                const uint64_t key = history_slot_keys[slot];
                                uint32_t cell      = table_home(key);
                                uint32_t found     = invalid_slot;
                                while (table_slots[cell] != invalid_slot)
                                {
                                    if (table_keys[cell] == key)
                                    {
                                        found = table_slots[cell];
                                        break;
                                    }
                                    cell = (cell + 1) & table_mask;
                                }
                                remap[slot] = found;
                            }
                        };
                        if (history_count >= 16384)
                        {
                            ThreadPool::ParallelLoop(lookup, history_count);
                        }
                        else
                        {
                            lookup(0, history_count);
                        }

                        // ordered on the compute queue, after last frame's temporal pass and before this frame's
                        RHI_CommandList::UpdateBuffer(remap_buffer, 0, static_cast<uint64_t>(history_count) * sizeof(uint32_t), remap.data(), false);
                        m_pass_state.restir.instance_remap_count = history_count;
                    }

                    SP_PROFILE_CPU_END();
                }
            }

            static uint32_t last_instance_count = 0;
            if (!instances.empty())
            {
                // Camera culling changes the count routinely while driving. Log
                // creation, not every normal rebuild/refit of the moving scene.
                if (last_instance_count == 0)
                {
                    SP_LOG_INFO("Ray tracing: building TLAS with %zu instances", instances.size());
                }
                last_instance_count = static_cast<uint32_t>(instances.size());
                SP_PROFILE_CPU_END();
                RHI_CommandList::BeginPass("rt_tlas_build");
                m_tlas->BuildTopLevel(instances);
                RHI_CommandList::EndPass();
                SP_PROFILE_CPU_START("rt_geometry_upload");
                if (tlas_scene_changed)
                {
                    ++m_pass_state.path_tracing.scene_revision;
                }

                tlas_layout_valid            = upload_tlas_geometry(geometry_info_buffer);
                ray_tracing_membership_dirty = false;
            }
            else if (last_instance_count != 0)
            {
                SP_LOG_INFO("Ray tracing: destroying TLAS (world changed)");
                m_tlas = nullptr;
                ++m_pass_state.path_tracing.scene_revision;
                last_instance_count = 0;
                ray_tracing_membership_dirty = false;
                tlas_layout_valid            = false;
            }

            RHI_CommandList::EndMarker();
            SP_PROFILE_CPU_END();
        }
    }

    RHI_AccelerationStructure* Renderer::GetTopLevelAccelerationStructure()
    {
        return m_tlas.get();
    }

    void Renderer::DestroyAccelerationStructures()
    {
        RHI_Device::QueueWaitAll();
        RHI_AccelerationStructure::FreeSharedBlasScratch();

        m_tlas = nullptr;
        state().distant_shadows = {};
        distant_shadow_renders.clear();
        ray_tracing_prepared_at = -1.0;
        instanced_tlas_caches.clear();
        single_tlas_caches.clear();
        tlas_instances.clear();
        tlas_geometry_infos.clear();
        tlas_output_offsets.clear();
        tlas_output_counts.clear();
        tlas_layout_valid = false;

        // World teardown invalidates every mesh. Dedup since many renders share one.
        std::unordered_set<Mesh*> meshes;
        for (Entity* entity : render_entities())
        {
            if (!entity)
            {
                continue;
            }

            if (Render* render = entity->GetComponent<Render>())
            {
                if (Mesh* mesh = render->GetMesh())
                {
                    meshes.insert(mesh);
                }
            }
        }
        for (Mesh* mesh : meshes)
        {
            if (mesh)
            {
                mesh->InvalidateAllBlas();
            }
        }

        SP_LOG_INFO("Acceleration structures destroyed for world change");
    }

    void Renderer::UpdateShadowAtlas()
    {
        const uint32_t min_slice_res = 256;
        const uint32_t border        = 8;

        // collect slices
        m_shadow_slices.clear();
        for (const auto& entity : light_entities())
        {
            if (!is_secondary_view_entity(entity))
            {
                continue;
            }
            Light* light = entity->GetComponent<Light>();
            if (!light)
            {
                continue;
            }
            light->ClearAtlasRectangles();
            if (IsRayTracedShadowsActive() || IsRestirActive() || IsPathTracingActive())
            {
                continue;
            }
            if (light->GetIndex() == numeric_limits<uint32_t>::max())
            {
                continue;
            }
            // skip lights that are out of shadow distance, the shader and shadow pass
            // both rely on rect.IsDefined() so leaving them unallocated is enough
            if (!light->IsShadowEffective())
            {
                continue;
            }
            for (uint32_t i = 0; i < light->GetSliceCount(); ++i)
            {
                m_shadow_slices.emplace_back(light, i, 0, math::Rectangle::Zero);
            }
        }

        // Keep the original per-view resolution for every raster shadow, including the fallback while RT is unavailable.
        const uint32_t base_atlas_resolution = min(renderer_resolution_shadow_atlas, RHI_Device::Caps().max_depth_target_dimension);
        const uint32_t resolution_atlas = m_shadow_slices.empty() ? 1u : min(IsSecondaryViewActive() ? base_atlas_resolution / 2 : base_atlas_resolution, RHI_Device::Caps().max_texture_2d_dimension);
        GetRenderTarget(Renderer_RenderTarget::shadow_atlas)->ResizeRenderTarget(resolution_atlas, resolution_atlas);
        if (m_shadow_slices.empty())
        {
            return;
        }

        // when the atlas is full the slices at the end go without, so the sun and then the lights nearest the camera come first
        {
            Camera* camera           = GetViewCamera();
            const Vector3 camera_pos = camera ? camera->GetEntity()->GetPosition() : Vector3::Zero;
            auto priority = [&](const Light* light)
            {
                return light->GetLightType() == LightType::Directional ? -1.0f : Vector3::DistanceSquared(light->GetEntity()->GetPosition(), camera_pos);
            };
            stable_sort(m_shadow_slices.begin(), m_shadow_slices.end(), [&](const ShadowSlice& a, const ShadowSlice& b)
            {
                return priority(a.light) < priority(b.light);
            });
        }

        // row-based packing: lays out uniform-sized slices left-to-right, wrapping to the next row
        // when rects is null it only tests whether the layout fits; when non-null it writes the rectangles
        auto pack_row = [&](uint32_t slice_res, uint32_t num_slices, vector<ShadowSlice>* rects) -> bool
        {
            if (slice_res > resolution_atlas)
            {
                return false;
            }

            uint32_t x = 0, y = 0, row_h = 0;
            for (uint32_t i = 0; i < num_slices; ++i)
            {
                uint32_t left_pad = (x == 0) ? 0 : border;
                uint32_t placed_x = x + left_pad;

                if (placed_x + slice_res > resolution_atlas)
                {
                    y        += row_h + border;
                    x         = 0;
                    row_h     = 0;
                    placed_x  = 0;
                }

                if (placed_x + slice_res > resolution_atlas || y + slice_res > resolution_atlas)
                {
                    return false;
                }

                if (rects)
                {
                    (*rects)[i].resolution = slice_res;
                    (*rects)[i].rect       = math::Rectangle(
                        static_cast<float>(placed_x), static_cast<float>(y),
                        static_cast<float>(slice_res), static_cast<float>(slice_res));
                }

                x     = placed_x + slice_res;
                row_h = max(row_h, slice_res);
            }
            return true;
        };

        // binary search for max uniform slice resolution
        uint32_t max_slice_res = resolution_atlas;
        uint32_t num_slices    = static_cast<uint32_t>(m_shadow_slices.size());
        if (num_slices > 1)
        {
            uint32_t low  = min_slice_res;
            uint32_t high = resolution_atlas;
            while (low < high)
            {
                uint32_t mid = (low + high + 1) / 2;
                if (pack_row(mid, num_slices, nullptr))
                {
                    low = mid;
                }
                else
                {
                    high = mid - 1;
                }
            }
            max_slice_res = low;
        }
        max_slice_res = max(max_slice_res, min_slice_res);

        // assign rectangles
        pack_row(max_slice_res, num_slices, &m_shadow_slices);

        for (const auto& slice : m_shadow_slices)
        {
            slice.light->SetAtlasRectangle(slice.slice_index, slice.rect);
        }
    }

    bool Renderer::Screenshot()
    {
        return Screenshot("");
    }

    bool Renderer::Screenshot(const string& file_path)
    {
        lock_guard<mutex> lock(screenshot_mutex);
        if (screenshot.pending || screenshot.ready)
        {
            SP_LOG_WARNING("Screenshot already pending");
            return false;
        }

        screenshot = make_screenshot_request(file_path);
        return true;
    }

    bool Renderer::ScreenshotRestirRadiance(const string& file_path, bool specular)
    {
        lock_guard<mutex> lock(screenshot_mutex);
        if (screenshot.pending || screenshot.ready || !cvar_restir_pt.GetValueAs<bool>())
            return false;
        screenshot = make_screenshot_request(file_path);
        screenshot.restir_radiance = true;
        screenshot.restir_specular = specular;
        screenshot.ui = false;
        return true;
    }

    uint32_t Renderer::GetScreenshotSavesInFlight()
    {
        return screenshot_saves_in_flight.load();
    }

    uint32_t Renderer::GetScreenshotSaveFailures()
    {
        return screenshot_save_failures.load();
    }

    void Renderer::SetCleanCapture(bool enabled)
    {
        clean_capture = enabled;
    }

    void Renderer::NotifyCameraCut()
    {
        camera_cut_pending = true;
    }

    bool Renderer::ScreenshotSecondary(
        const string& file_path
    )
    {
        lock_guard<mutex> lock(screenshot_mutex);
        if (secondary_view_request_generation == 0)
        {
            SP_LOG_WARNING(
                "Secondary screenshot requested with no preview to capture"
            );
            return false;
        }

        // a request that has been rendered is waiting for its readback this frame, so it has to be left
        // alone. one that is only pending has not been touched by the gpu yet and the newer request is the
        // one the caller wants, superseding it is what stops a single stranded capture from refusing every
        // capture taken afterwards
        if (secondary_capture.ready)
        {
            SP_LOG_WARNING(
                "Secondary screenshot is still being written, try again"
            );
            return false;
        }

        secondary_capture =
            make_screenshot_request(file_path, true);
        return true;
    }

    static bool ensure_ui_target(shared_ptr<RHI_Texture>& target, uint32_t width, uint32_t height, RHI_Format format, const char* name)
    {
        if (!target || target->GetWidth() != width || target->GetHeight() != height || target->GetFormat() != format)
        {
            target = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D, width, height, 1, 1,
                format, RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, name
            );
        }
        return target->GetRhiResource() != nullptr;
    }

    bool Renderer::CanRecordVideo()
    {
        return video_ready && !World::IsLoadingFromFile() && !Xr::IsSessionRunning();
    }

    static void record_video_frame(uint32_t index, RHI_Texture* composited)
    {
        video.requested = false;
        RHI_Texture* source = composited ? composited : (video.sdr_frame ? video.sdr_frame : Renderer::GetRenderTarget(Renderer_RenderTarget::frame_output));
        VideoReadback& slot = video.slots[index];
        const auto& request = slot.request;
        if (!source || !source->GetRhiResource())
            return;

        const uint32_t rows = request.height * 3 / 2;
        if (!video.nv12 || video.nv12->GetWidth() != request.stride || video.nv12->GetHeight() != rows)
        {
            video.nv12 = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, request.stride, rows, 1, 1, RHI_Format::R8_Unorm,
                RHI_Texture_Srv | RHI_Texture_Uav | RHI_Texture_ClearBlit, "video_nv12");
        }
        if (!video.nv12->GetRhiResource())
            return;

        // Enough for the frames in flight on the GPU and the encoder's queue. Skip a frame rather than wait for the encoder.
        constexpr size_t buffers_max = renderer_draw_data_buffer_count + Video::queue_max + 2;
        const uint32_t bytes = request.stride * rows;
        erase_if(video.buffers, [&](const auto& buffer) { return buffer.use_count() == 1 && buffer->GetObjectSize() < bytes; });
        const auto unused = find_if(video.buffers.begin(), video.buffers.end(), [](const auto& buffer) { return buffer.use_count() == 1; });
        if (unused != video.buffers.end())
            slot.buffer = *unused;
        else if (video.buffers.size() < buffers_max)
            slot.buffer = video.buffers.emplace_back(make_shared<RHI_Buffer>(RHI_Buffer_Type::Readback, bytes, 1, nullptr, true, "video_readback"));
        if (!slot.buffer || !slot.buffer->GetRhiResource() || !slot.buffer->GetMappedData())
            return;

        // Convert on the GPU. At 4K the CPU cannot do it 60 times a second next to the game.
        {
            RenderPass pass("video_nv12", Renderer_Shader::video_nv12_c, false);
            pass.Bind(Renderer_BindingsSrv::tex, source);
            pass.Bind(Renderer_BindingsUav::tex, video.nv12.get());
            pass.Set(pass_video_nv12::frame_size, Vector2(static_cast<float>(request.width), static_cast<float>(request.height)));
            pass.Dispatch(video.nv12.get());
            // The first dispatch only requests the pipeline. Skip frames until it has compiled.
            if (!pass.Ready())
                return;
        }
        RHI_CommandList::CopyTextureToBuffer(video.nv12.get(), slot.buffer.get());
        slot.pending = true;
    }

    void Renderer::CaptureUi(uint32_t width, uint32_t height, const math::Rectangle& frame_rect, const UiReplay& replay)
    {
        if (video.requested)
        {
            // The 3D view and the game's UI at the resolution of the recording, never the editor's panels. Keep the plain
            // scene if the view is not showing or the UI replay pipeline is still compiling.
            RHI_Texture* composited = nullptr;
            const auto& request     = video.slots[m_frame_resource_index].request;
            if (frame_rect.width >= 1.0f && frame_rect.height >= 1.0f &&
                ensure_ui_target(video.ui, request.source_width, request.source_height, RHI_Format::R8G8B8A8_Unorm, "video_ui"))
            {
                RHI_CommandList::ClearTexture(video.ui.get(), Color::standard_black);
                if (replay("imgui_video", video.ui.get(), true, UiReplayContent::Game))
                    composited = video.ui.get();
            }
            record_video_frame(m_frame_resource_index, composited);
        }
        // Ultra HDR needs the HUD in both images or the gain map will undo it on HDR displays.
        if (RHI_Texture* window = GetUiScreenshotTarget(width, height))
        {
            RHI_CommandList::ClearTexture(window, Color::standard_black);
            if (replay("imgui_screenshot", window, true, UiReplayContent::Window))
                SetUiScreenshotRecorded();
            return;
        }

        if (frame_rect.width <= 0.0f || frame_rect.height <= 0.0f)
            return;

        RHI_Texture* hdr = nullptr;
        if (RHI_Texture* sdr = GetViewportUiScreenshotTarget(width, height, hdr))
        {
            RHI_CommandList::ClearTexture(sdr, Color::standard_black);
            if (!replay("imgui_screenshot_viewport", sdr, true, UiReplayContent::Window))
                return;

            if (hdr)
            {
                RHI_CommandList::ClearTexture(hdr, Color::standard_black);
                if (!replay("imgui_screenshot_viewport_hdr", hdr, false, UiReplayContent::Window))
                    return;
            }
            SetViewportUiScreenshotRecorded(frame_rect);
        }
    }

    void Renderer::CaptureWithoutUi()
    {
        if (video.requested && RHI_Device::IsRecording(RHI_Frame_List::Graphics))
        {
            RHI_Device::Bind(RHI_Frame_List::Graphics);
            record_video_frame(m_frame_resource_index, nullptr);
        }
    }

    RHI_Texture* Renderer::GetUiScreenshotTarget(uint32_t width, uint32_t height)
    {
        lock_guard<mutex> lock(screenshot_mutex);
        if (!screenshot.pending || screenshot.ready || !screenshot.ui || width == 0 || height == 0)
        {
            return nullptr;
        }

        if (!ensure_ui_target(screenshot_ui_target, width, height, RHI_Format::R8G8B8A8_Unorm, "screenshot_ui"))
        {
            return nullptr;
        }

        // the request stays pending until the editor records a complete replay, there is no other image to fall back to
        if (++screenshot.ui_replay_attempts > screenshot_ui_replay_attempts_max)
        {
            SP_LOG_ERROR("Screenshot dropped, the editor ui could not be replayed");
            screenshot = {};
            screenshot_save_failures++;
            return nullptr;
        }

        return screenshot_ui_target.get();
    }

    void Renderer::SetUiScreenshotRecorded()
    {
        lock_guard<mutex> lock(screenshot_mutex);
        if (screenshot.pending && screenshot.ui)
        {
            screenshot.frame_color_space = ImageColorSpace::Srgb;
            screenshot.pending         = false;
            screenshot.ready           = true;
        }
    }

    RHI_Texture* Renderer::GetViewportUiScreenshotTarget(uint32_t width, uint32_t height, RHI_Texture*& hdr_target)
    {
        lock_guard<mutex> lock(screenshot_mutex);
        hdr_target = nullptr;
        if (
            !screenshot.ready ||
            screenshot.ui ||
            screenshot.viewport_ui ||
            screenshot.secondary_view ||
            screenshot.restir_radiance ||
            clean_capture ||
            Xr::IsSessionRunning() ||
            width == 0 ||
            height == 0
        )
        {
            return nullptr;
        }

        // the gain map encoder reads both the base and the display image as floating point rgba
        const bool hdr = wants_hdr_pair(screenshot);
        const RHI_Format format = hdr ? RHI_Format::R16G16B16A16_Float : RHI_Format::R8G8B8A8_Unorm;
        if (!ensure_ui_target(screenshot_ui_target, width, height, format, "screenshot_ui") ||
            (hdr && !ensure_ui_target(screenshot_ui_hdr_target, width, height, format, "screenshot_ui_hdr")))
        {
            return nullptr;
        }

        // the readback holds the capture until the replay is recorded, past the limit the plain render capture stands
        if (++screenshot.ui_replay_attempts > screenshot_ui_replay_attempts_max)
        {
            return nullptr;
        }

        hdr_target = hdr ? screenshot_ui_hdr_target.get() : nullptr;
        screenshot.viewport_ui_owed = true;
        return screenshot_ui_target.get();
    }

    void Renderer::SetViewportUiScreenshotRecorded(const math::Rectangle& rect)
    {
        lock_guard<mutex> lock(screenshot_mutex);
        if (!screenshot.ready || screenshot.ui || !screenshot_ui_target)
        {
            return;
        }

        screenshot.viewport_ui_owed = false;

        const float target_width  = static_cast<float>(screenshot_ui_target->GetWidth());
        const float target_height = static_cast<float>(screenshot_ui_target->GetHeight());
        const float x0            = clamp(round(rect.x), 0.0f, target_width);
        const float y0            = clamp(round(rect.y), 0.0f, target_height);
        const float x1            = clamp(round(rect.x + rect.width), 0.0f, target_width);
        const float y1            = clamp(round(rect.y + rect.height), 0.0f, target_height);
        if (x1 - x0 < 1.0f || y1 - y0 < 1.0f)
        {
            return;
        }

        screenshot.viewport_ui = true;
        screenshot.crop_x      = static_cast<uint32_t>(x0);
        screenshot.crop_y      = static_cast<uint32_t>(y0);
        screenshot.crop_width  = static_cast<uint32_t>(x1 - x0);
        screenshot.crop_height = static_cast<uint32_t>(y1 - y0);
    }

    void Renderer::Pass_Screenshot(RHI_Texture* tex_pre_tonemap)
    {
        if (secondary_render_root_active || !tex_pre_tonemap)
            return;

        // a whole window capture is the editor's to record, but an hdr frame is display encoded, so it gets the
        // sdr tonemap of the frame here for the editor to show in its place
        const bool hdr = Renderer::view().frame.hdr_enabled != 0.0f;
        bool capture_screenshot = false;
        bool ui_capture = false;
        {
            lock_guard<mutex> lock(screenshot_mutex);
            if (screenshot.pending && screenshot.restir_radiance)
            {
                screenshot.pending = false;
                screenshot.ready = true;
            }
            ui_capture = screenshot.ui;
            capture_screenshot = screenshot.pending && !screenshot.ready && (!ui_capture || hdr);
        }
        // An SDR display already has the correct frame. HDR recording shares the
        // screenshot's SDR tonemap, before the desktop's PQ or scRGB encoding.
        const bool capture_video = video.requested && hdr;
        if (!capture_screenshot && !capture_video)
            return;

        RHI_Texture* tex_sdr =
            GetRenderTarget(
                Renderer_RenderTarget::screenshot_sdr
            );
        RHI_Texture* tex_ping = GetRenderTarget(Renderer_RenderTarget::screenshot_sdr_2);
        if (!tex_sdr || !tex_ping)
        {
            EnsureScreenshotTargets();
            tex_sdr  = GetRenderTarget(Renderer_RenderTarget::screenshot_sdr);
            tex_ping = GetRenderTarget(Renderer_RenderTarget::screenshot_sdr_2);
        }
        if (!tex_sdr || !tex_ping)
        {
            return;
        }

        RHI_CommandList::BeginMarker("screenshot_sdr");
        {
            Pass_Tonemap(tex_pre_tonemap, tex_sdr, true);

            RHI_Texture* tex_in  = tex_sdr;
            RHI_Texture* tex_out = tex_ping;
            Pass_PostProcess_DisplayEffects(tex_in, tex_out, false, true);

            if (tex_in != tex_sdr)
            {
                RHI_CommandList::Copy(tex_in, tex_sdr, false);
            }

            if (!secondary_render_root_active && !clean_capture)
            {
                Pass_PostProcess_EditorOverlays(tex_sdr);
                Pass_Text(tex_sdr, false);
            }
            else if (!secondary_render_root_active)
            {
                Pass_Text(tex_sdr, false, true);
            }
        }
        RHI_CommandList::EndMarker();

        if (capture_video)
            video.sdr_frame = tex_sdr;
        if (!capture_screenshot)
            return;

        lock_guard<mutex> lock(screenshot_mutex);
        if (screenshot.pending)
        {
            // Snapshot the encoding of this frame before another view changes constants.
            const float hdr_mode         = Renderer::view().frame.hdr_enabled;
            screenshot.frame_color_space = hdr_mode > 1.5f ? ImageColorSpace::LinearRec709 : (hdr_mode > 0.0f ? ImageColorSpace::Hdr10 : ImageColorSpace::Srgb);

            // gran turismo 7 writes absolute nits around its own paper white, the other tonemappers scale their sdr output to the desktop's sdr white
            const float sdr_white_nits    = Renderer::view().frame.hdr_sdr_white_nits > 0.0f ? Renderer::view().frame.hdr_sdr_white_nits : 203.0f;
            const bool is_gt7             = cvar_tonemapping.GetValueAs<uint32_t>() == static_cast<uint32_t>(Renderer_Tonemapping::GranTurismo7);
            screenshot.hdr_white_nits     = hdr_mode > 0.0f ? (is_gt7 ? screenshot_gt7_white_nits : sdr_white_nits) : 0.0f;
            screenshot.sdr_frame_rendered = true;

            // a whole window capture stays pending until the editor records it
            if (!ui_capture)
            {
                screenshot.pending = false;
                screenshot.ready   = true;
            }
        }
    }

    RHI_Texture* Renderer::GetScreenshotSdrFrame()
    {
        if (video.requested && video.sdr_frame)
            return video.sdr_frame;
        // the tonemap is only needed in place of an hdr frame, an sdr frame is shown as it is
        lock_guard<mutex> lock(screenshot_mutex);
        if (!screenshot.sdr_frame_rendered || screenshot.hdr_white_nits <= 0.0f)
        {
            return nullptr;
        }

        RHI_Texture* tex_sdr = GetRenderTarget(Renderer_RenderTarget::screenshot_sdr);
        return tex_sdr && tex_sdr->GetRhiResource() ? tex_sdr : nullptr;
    }

    void Renderer::Pass_ScreenshotXr()
    {
        {
            lock_guard<mutex> lock(screenshot_mutex);
            if (
                !screenshot.pending ||
                screenshot.ready ||
                screenshot.ui ||
                secondary_render_root_active
            )
            {
                return;
            }
        }

        RHI_Texture* tex_stereo = GetRenderTarget(Renderer_RenderTarget::frame_output_stereo);
        RHI_Texture* tex_sdr    = GetRenderTarget(Renderer_RenderTarget::screenshot_sdr);
        if (!tex_sdr)
        {
            EnsureScreenshotTargets();
            tex_sdr = GetRenderTarget(Renderer_RenderTarget::screenshot_sdr);
        }
        if (!tex_stereo || !tex_sdr)
        {
            return;
        }

        // both eyes side by side like the desktop mirror, srgb encoded for the png
        {
            RenderPass pass("screenshot_xr", Renderer_Shader::xr_mirror_c, false);
            pass.Bind(Renderer_BindingsSrv::tex,  tex_stereo, rhi_all_mips, 0, 0);
            pass.Bind(Renderer_BindingsSrv::tex2, tex_stereo, rhi_all_mips, 0, 1);
            pass.Bind(Renderer_BindingsUav::tex,  tex_sdr);
            pass.Set(pass_xr_mirror::display_size, Vector2(static_cast<float>(tex_sdr->GetWidth()), static_cast<float>(tex_sdr->GetHeight())));
            pass.Set(pass_xr_mirror::encode_srgb, true);
            pass.Dispatch(tex_sdr);
        }

        lock_guard<mutex> lock(screenshot_mutex);
        if (screenshot.pending)
        {
            screenshot.pending = false;
            screenshot.ready   = true;
        }
    }

    void Renderer::Pass_XrMirror()
    {
        RHI_Texture* tex_stereo = GetRenderTarget(Renderer_RenderTarget::frame_output_stereo);
        RHI_Texture* tex_output = GetRenderTarget(Renderer_RenderTarget::frame_output);
        if (!tex_stereo || !tex_output)
        {
            return;
        }

        // frame_output is eye sized in stereo but shown stretched over the desktop viewport
        Vector2 display_size = Vector2(static_cast<float>(tex_output->GetWidth()), static_cast<float>(tex_output->GetHeight()));
        uint32_t output_w = 0, output_h = 0, render_w = 0, render_h = 0;
        float viewport_w = 0.0f, viewport_h = 0.0f;
        if (Xr::TryGetPersistedDesktopResolution(output_w, output_h, render_w, render_h, viewport_w, viewport_h) && viewport_w > 0.0f && viewport_h > 0.0f)
        {
            display_size = Vector2(viewport_w, viewport_h);
        }

        RenderPass pass("xr_mirror", Renderer_Shader::xr_mirror_c);
        pass.Bind(Renderer_BindingsSrv::tex,  tex_stereo, rhi_all_mips, 0, 0);
        pass.Bind(Renderer_BindingsSrv::tex2, tex_stereo, rhi_all_mips, 0, 1);
        pass.Bind(Renderer_BindingsUav::tex,  tex_output);
        pass.Set(pass_xr_mirror::display_size, display_size);
        pass.Set(pass_xr_mirror::encode_srgb, false);
        pass.Dispatch(tex_output);
    }

    void Renderer::FinalizeScreenshotReadback()
    {
        array<screenshot_request, 2> requests;
        uint32_t request_count = 0;
        {
            lock_guard<mutex> lock(screenshot_mutex);
            if (screenshot.ready && screenshot.viewport_ui_owed)
            {
                // the editor took the ui target but its replay was incomplete (its pipeline is still compiling) and the
                // target is black, the capture waits for the next frame's replay instead of saving that
                screenshot.viewport_ui_owed = false;
                if (wants_hdr_pair(screenshot))
                {
                    // regenerate the sdr base with the next frame so the two replays stay in sync
                    screenshot.pending            = true;
                    screenshot.ready              = false;
                    screenshot.sdr_frame_rendered = false;
                }
            }
            else if (screenshot.ready)
            {
                requests[request_count++] = screenshot;
                screenshot = {};
            }
            if (secondary_capture.ready)
            {
                requests[request_count++] = secondary_capture;
                secondary_capture = {};
            }
        }
        if (request_count == 0)
        {
            return;
        }

        // present submitted the capture work, wait once so every readback sees finished pixels
        RHI_Device::QueueWaitAll(true);

        for (uint32_t i = 0; i < request_count; i++)
        {
            const screenshot_request& request = requests[i];
            if (request.restir_radiance)
            {
                RHI_Texture* radiance = GetRenderTarget(request.restir_specular
                    ? Renderer_RenderTarget::restir_specular_output : Renderer_RenderTarget::restir_output);
                if (!radiance || radiance->GetChannelCount() != 4 || radiance->GetBitsPerChannel() != 32)
                {
                    screenshot_save_failures++;
                    SP_LOG_ERROR("ReSTIR radiance capture requires an RGBA32F output");
                    continue;
                }
                auto staging = copy_texture_to_staging(radiance);
                const uint32_t width = radiance->GetWidth(), height = radiance->GetHeight();
                screenshot_saves_in_flight++;
                ThreadPool::AddTask([request, staging, width, height]()
                {
                    struct in_flight_guard
                    {
                        ~in_flight_guard() { screenshot_saves_in_flight--; }
                    } guard;
                    ensure_screenshot_directory_exists(request.file_path);
                    const string temporary_path = request.file_path + ".tmp.exr";
                    if (FileSystem::Exists(temporary_path)) FileSystem::Delete(temporary_path);
                    ImageImporter::Save(temporary_path, width, height, 4, 32,
                        staging->GetMappedData(), ImageColorSpace::LinearRec709);
                    if (!FileSystem::Exists(temporary_path))
                    {
                        screenshot_save_failures++;
                        return;
                    }
                    if (FileSystem::Exists(request.file_path)) FileSystem::Delete(request.file_path);
                    FileSystem::Rename(temporary_path, request.file_path);
                    if (!FileSystem::Exists(request.file_path)) screenshot_save_failures++;
                });
                continue;
            }
            if (request.save_exr && !request.secondary_view && !request.ui && !Xr::IsSessionRunning())
            {
                RHI_Texture* frame = GetRenderTarget(Renderer_RenderTarget::frame_output);
                auto staging = copy_texture_to_staging(frame);
                if (staging && staging->GetMappedData())
                {
                    ThreadPool::AddTask([request, staging, width = frame->GetWidth(), height = frame->GetHeight(),
                                         channels = frame->GetChannelCount(), bits = frame->GetBitsPerChannel()]()
                    {
                        ImageImporter::Save(request.exr_path, width, height, channels, bits, staging->GetMappedData(), request.frame_color_space);
                    });
                }
            }

            if (wants_hdr_pair(request))
            {
                save_hdr_screenshot_async(request, stage_hdr_pair(request));
                // the two full window fp16 targets are only needed while recording the pair
                screenshot_ui_hdr_target.reset();
                screenshot_ui_target.reset();
                continue;
            }

            RHI_Texture* tex_sdr =
                request.ui || request.viewport_ui
                    ? screenshot_ui_target.get()
                    : request.secondary_view
                        ? secondary_view_output.get()
                        : GetRenderTarget(
                            Renderer_RenderTarget::screenshot_sdr
                        );
            if (!tex_sdr)
            {
                continue;
            }

            save_sdr_screenshot_async(request, copy_texture_to_staging(tex_sdr), tex_sdr->GetWidth(),
                tex_sdr->GetHeight(), tex_sdr->GetChannelCount(), tex_sdr->GetBitsPerChannel());
        }
    }

    Renderer::GeometryStats Renderer::GetGeometryStats()
    {
        // A view change or a pipeline still compiling can interrupt sampling. Retire stale counts.
        if (!m_frame_packet.has_camera || !m_cull_task_count || IsPathTracingActive() ||
            Timer::GetTimeSec() - state().last_geometry_result_sec > 1.0)
            return {};

        return state().geometry_stats;
    }

    uint32_t Renderer::GetClusterOverflowCount()
    {
        // best effort readback of a host visible buffer, the value can lag a frame on discrete gpus
        RHI_Buffer* buffer = GetBuffer(Renderer_Buffer::ClusterStats);
        if (buffer)
        {
            if (void* mapped = buffer->GetMappedData())
            {
                return *static_cast<const uint32_t*>(mapped);
            }
        }
        return 0;
    }

    // draw calls

    void Renderer::UpdateSkysphereConvergenceState()
    {
        const uint32_t temporal_convergence_frames = 8;
        Light* directional_light         = World::GetDirectionalLight();
        const bool has_directional_light = directional_light != nullptr;
        const Quaternion light_rotation  = has_directional_light && directional_light->GetEntity() ? directional_light->GetEntity()->GetRotation() : Quaternion::Identity;
        const float light_intensity      = has_directional_light && directional_light->GetEntity() && directional_light->GetEntity()->GetActive()
            ? directional_light->GetIntensityPhotometric() : 0.0f;
        const float cloud_coverage       = Environment::GetCloudCoverageEffective();
        const Vector3 wind               = World::GetWind();
        const Vector2 cloud_seed_offset  = World::GetCloudSeedOffset();
        const double expected_time       = m_pass_state.cloud_environment.time + static_cast<double>(Renderer::view().frame.delta_time);
        const bool time_discontinuous    = !m_pass_state.sky.first_frame && !IsPathTracingActive() && abs(Renderer::view().frame.time - expected_time) > 0.25;
        const bool camera_teleported     = (Renderer::view().frame.camera_position - Renderer::view().frame.camera_position_previous).LengthSquared() > 250000.0f;
        // Normal daylight/weather animation is handled by the rolling panorama
        // and scheduled LUT updates. Exact rotation comparisons (and absolute
        // lux deltas) restarted all eight full-resolution warmup frames forever.
        // Only a discontinuity needs to discard the temporal history.
        const bool light_changed         = directional_light != m_pass_state.cloud_environment.light ||
                                           abs(Quaternion::Dot(light_rotation, m_pass_state.cloud_environment.light_rotation)) < 0.99999f ||
                                           abs(light_intensity - m_pass_state.cloud_environment.light_intensity) > max(1.0f, abs(m_pass_state.cloud_environment.light_intensity) * 0.05f) ||
                                           abs(cloud_coverage - m_pass_state.cloud_environment.coverage) > 0.1f;
        // Only invalidate the frozen field when the mode changes. Gusts still drive the ground wind.
        const bool motion_enabled        = (view().frame.options & (1u << 6)) != 0;
        const bool motion_changed        = motion_enabled != m_pass_state.cloud_environment.motion_enabled;
        const bool wind_changed          = motion_enabled && (wind - m_pass_state.cloud_environment.wind).LengthSquared() > 4.0f;
        const bool seed_changed          = cloud_seed_offset != m_pass_state.cloud_environment.seed_offset;
        const auto environment = World::GetEnvironment();
        const bool celestial_changed = (environment.moon - m_pass_state.cloud_environment.sky_moon).LengthSquared() > 0.0001f ||
            (environment.equatorial_x - m_pass_state.cloud_environment.sky_equatorial_x).LengthSquared() > 0.0001f;
        const bool lighting_changed = m_pass_state.sky.first_frame || light_changed || celestial_changed;
        if (lighting_changed)
        {
            // A world load or sudden sun change invalidates both screen and world lighting.
            // Use the fresh sky until all eight strips of the new cloud panorama are ready.
            view().frame.radiance_cache_reset_frame          = view().frame.frame;
            m_pass_state.rt_gi_history.valid                 = false;
            m_pass_state.cloud_environment.environment_ready = false;
        }
        const bool environment_changed = !m_pass_state.atmosphere_lut_produced || !m_pass_state.cloud_noise_produced ||
            lighting_changed || motion_changed || wind_changed || seed_changed || time_discontinuous;
        m_pass_state.sky.state_changed_this_frame = environment_changed || camera_teleported;
        if (m_pass_state.sky.state_changed_this_frame)
        {
            // A camera cut invalidates cloud history, but an already converged sky
            // can refresh its panorama once with the usual steady-state mip chain.
            if (environment_changed || IsPathTracingActive() || m_pass_state.sky.frames_remaining > 0)
                m_pass_state.sky.frames_remaining = temporal_convergence_frames;

            m_pass_state.cloud_history.valid      = false;
            m_pass_state.cloud_environment.environment_dirty = true;
        }
        m_pass_state.cloud_environment.sky_moon = environment.moon;
        m_pass_state.cloud_environment.sky_equatorial_x = environment.equatorial_x;
        m_pass_state.cloud_environment.light           = directional_light;
        m_pass_state.cloud_environment.light_rotation  = light_rotation;
        m_pass_state.cloud_environment.light_intensity = light_intensity;
        m_pass_state.cloud_environment.coverage        = cloud_coverage;
        m_pass_state.cloud_environment.motion_enabled  = motion_enabled;
        m_pass_state.cloud_environment.wind            = wind;
        m_pass_state.cloud_environment.seed_offset     = cloud_seed_offset;
        m_pass_state.cloud_environment.time            = Renderer::view().frame.time;

        // capture this frame's warmup status before we decrement, so Pass_Skysphere can pick
        // between the full-burst and the partial-dispatch mode on the same frame
        m_pass_state.sky.warmup_this_frame = m_pass_state.sky.frames_remaining > 0;

        // progressive average, the n-th warmup frame weighs 1/n so the first one fully replaces the panorama
        const uint32_t warmup_frame_index = temporal_convergence_frames - m_pass_state.sky.frames_remaining;
        m_pass_state.sky.warmup_blend     = 1.0f / static_cast<float>(warmup_frame_index + 1);

        if (m_pass_state.sky.frames_remaining > 0)
        {
            m_pass_state.sky.frames_remaining--;
        }

        m_pass_state.sky.first_frame           = false;
        m_pass_state.sky.had_directional_light = has_directional_light;
    }

    void Renderer::SetStandardResources(RHI_CommandList* cmd_list)
    {
        if (cmd_list)
        {
            RHI_Device::Bind(cmd_list);
        }
        if (!RHI_Device::IsRecording())
        {
            return;
        }
        RHI_CommandList::SetConstantBuffer(static_cast<uint32_t>(Renderer_BindingsCb::frame), GetBuffer(Renderer_Buffer::ConstantFrame));
        RHI_CommandList::SetTexture("tex_perlin", GetStandardTexture(Renderer_StandardTexture::Noise_perlin));
        RHI_CommandList::SetTexture("tex_blue_noise", GetStandardTexture(Renderer_StandardTexture::Noise_blue));
        RHI_Texture* tex_ies = ies::get_atlas();
        RHI_CommandList::SetTexture("tex_ies", tex_ies && tex_ies->GetRhiSrv() ? tex_ies : GetStandardTexture(Renderer_StandardTexture::Black));
        RHI_CommandList::SetBuffer(static_cast<uint32_t>(Renderer_BindingsUav::decals), GetBuffer(Renderer_Buffer::Decals));
        RHI_CommandList::SetBuffer(static_cast<uint32_t>(Renderer_BindingsUav::rain_occlusion), GetBuffer(Renderer_Buffer::RainOcclusion));

        RHI_Texture* tex_exposure = GetRenderTarget(Renderer_RenderTarget::auto_exposure_previous);
        if (tex_exposure)
        {
            RHI_CommandList::SetTexture("tex_effective_exposure", tex_exposure);
        }

        bool is_graphics_queue = RHI_Device::GetBoundQueueType() == RHI_Queue_Type::Graphics;
        RHI_Texture* tex_wind  = GetRenderTarget(Renderer_RenderTarget::wind_field);
        if (is_graphics_queue && tex_wind)
        {
            RHI_CommandList::SetTexture("tex_wind_field", tex_wind);
        }

        // pushed grass, shrubs and branches, sampled by every vegetation vertex path
        if (is_graphics_queue)
        {
            const auto& vegetation = m_pass_state.vegetation_interaction;
            const bool readable    = vegetation.valid && !vegetation.writing && vegetation.fields[0];
            RHI_Texture* black     = GetStandardTexture(Renderer_StandardTexture::Black);
            RHI_CommandList::SetTexture("tex_vegetation_interaction", readable ? vegetation.fields[vegetation.current].get() : black);
            RHI_CommandList::SetTexture("tex_vegetation_interaction_previous", readable ? vegetation.fields[1 - vegetation.current].get() : black);

            // tire ruts, read by the terrain tessellation, the g-buffer and the grass
            RHI_Texture* deformation = m_pass_state.terrain_deformation.texture.get();
            RHI_CommandList::SetTexture("tex_terrain_deformation", IsTerrainDeformationReady() ? deformation : black);

            // interactive ocean wake, read by the water vertices, the g-buffer and the foam in reflections_apply
            const auto& wake = m_pass_state.ocean_wake;
            const bool wake_ready = IsOceanWakeReady();
            RHI_CommandList::SetTexture("tex_ocean_wake", wake_ready ? wake.textures[wake.current].get() : black);
            RHI_CommandList::SetTexture("tex_ocean_wake_previous", wake_ready ? wake.textures[1 - wake.current].get() : black);
        }

        // the occupied car's water, read by the g-buffer
        if (is_graphics_queue)
        {
            RHI_CommandList::SetTexture("tex_car_rain_surface", GetRenderTarget(Renderer_RenderTarget::car_rain_surface));
            RHI_CommandList::SetTexture("tex_car_rain_micro", GetRenderTarget(Renderer_RenderTarget::car_rain_micro));
            RHI_CommandList::SetTexture("tex_car_rain_ids", GetRenderTarget(Renderer_RenderTarget::car_rain_ids));
            RHI_CommandList::SetBuffer("car_rain_drops", GetBuffer(Renderer_Buffer::CarRainDrops));
            RHI_CommandList::SetBuffer("car_dirt_entries", GetBuffer(Renderer_Buffer::CarDirtEntries));
            RHI_CommandList::SetTexture("tex_car_dirt_color", GetRenderTarget(Renderer_RenderTarget::car_dirt_color));
            RHI_CommandList::SetTexture("tex_car_dirt_state", GetRenderTarget(Renderer_RenderTarget::car_dirt_state));
            RHI_CommandList::SetTexture("tex_car_dirt_wear", GetRenderTarget(Renderer_RenderTarget::car_dirt_wear));
            RHI_CommandList::SetTexture("tex_car_dirt_albedo", GetStandardTexture(Renderer_StandardTexture::Car_dirt_albedo));
            RHI_CommandList::SetTexture("tex_car_dirt_detail", GetStandardTexture(Renderer_StandardTexture::Car_dirt_detail));
        }

        // terrain analysis maps, bound globally because the raster, reflection and gi paths all
        // evaluate the same terrain surface and must agree on it
        // the slots always get a descriptor, the shader gates the read on the has_maps flag but the
        // binding itself must stay valid whether or not a terrain exists
        {
            RHI_Texture* map_a = m_pass_state.terrain_enabled ? m_pass_state.terrain.map_a : nullptr;
            RHI_Texture* map_b = m_pass_state.terrain_enabled ? m_pass_state.terrain.map_b : nullptr;
            const bool ready =
                map_a && map_b &&
                map_a->GetResourceState() == ResourceState::PreparedForGpu &&
                map_b->GetResourceState() == ResourceState::PreparedForGpu;

            RHI_Texture* fallback = GetStandardTexture(Renderer_StandardTexture::Noise_perlin);
            RHI_CommandList::SetTexture("tex_terrain_map_a", ready ? map_a : fallback);
            RHI_CommandList::SetTexture("tex_terrain_map_b", ready ? map_b : fallback);

            RHI_Texture* height = m_pass_state.terrain_enabled ? m_pass_state.terrain.height_map : nullptr;
            const bool height_ready =
                height &&
                height->GetResourceState() == ResourceState::PreparedForGpu;
            RHI_CommandList::SetTexture(
                "tex_terrain_height",
                height_ready ? height : fallback
            );

            const bool detail_ready = IsTerrainDetailReady();
            RHI_CommandList::SetTexture("tex_terrain_detail_table", detail_ready ? m_pass_state.terrain.detail_table : fallback);
            RHI_CommandList::SetTexture("tex_terrain_detail_atlas", detail_ready ? m_pass_state.terrain.detail_atlas : fallback);

            RHI_Texture* shore = ocean_shore::get_texture();
            RHI_CommandList::SetTexture("tex_ocean_shore", shore ? shore : fallback);

            RHI_Texture* prop_mask = m_pass_state.grass_far.prop_mask;
            const bool prop_mask_ready =
                prop_mask &&
                prop_mask->GetResourceState() == ResourceState::PreparedForGpu;
            RHI_CommandList::SetTexture("tex_terrain_prop_mask", prop_mask_ready ? prop_mask : fallback);
        }

        Renderer_RenderTarget ocean_displacement_current = m_pass_state.ocean_history.SelectWrite(
            Renderer_RenderTarget::ocean_displacement,
            Renderer_RenderTarget::ocean_displacement_previous
        );
        Renderer_RenderTarget ocean_displacement_previous =
            m_pass_state.ocean_history.valid ?
            m_pass_state.ocean_history.SelectRead(
                Renderer_RenderTarget::ocean_displacement,
                Renderer_RenderTarget::ocean_displacement_previous
            ) :
            ocean_displacement_current;

        RHI_Texture* tex_ocean_disp = GetRenderTarget(
            ocean_displacement_current
        );
        RHI_Texture* tex_ocean_disp_previous = GetRenderTarget(
            ocean_displacement_previous
        );
        RHI_Texture* tex_ocean_norm = GetRenderTarget(
            Renderer_RenderTarget::ocean_normal
        );
        // while Pass_Ocean is executing on the async compute queue, opaque/shadow passes never sample ocean displacement/normal maps;
        // skipping their binding avoids cross-queue layout transitions and data races until Graphics waits on fog_work/compute_b
        if (!m_ocean_async_in_flight)
        {
            if (tex_ocean_disp)
            {
                RHI_CommandList::SetTexture("tex_ocean_displacement", tex_ocean_disp);
            }
            if (tex_ocean_disp_previous)
            {
                RHI_CommandList::SetTexture("tex_ocean_displacement_previous", tex_ocean_disp_previous);
            }
            if (tex_ocean_norm)
            {
                RHI_CommandList::SetTexture("tex_ocean_normal", tex_ocean_norm);
            }
        }
    }

    void Renderer::Pass_VariableRateShading()
    {
        // ReSTIR needs per-pixel primary surface and motion guides. Coarse
        // shading selected from last frame's luminance makes those inputs
        // depend on lighting history, changing normal-map detail and transport.
        if (
            !cvar_variable_rate_shading.GetValueAs<bool>() ||
            cvar_restir_pt.GetValueAs<bool>() ||
            IsSecondaryViewActive()
        )
        {
            return;
        }

        RHI_Shader* shader_c = GetShader(Renderer_Shader::variable_rate_shading_c);
        RHI_Texture* tex_in  = GetRenderTarget(Renderer_RenderTarget::frame_output);
        RHI_Texture* tex_out = GetRenderTarget(Renderer_RenderTarget::shading_rate);
        if (!shader_c || !shader_c->IsCompiled() || !tex_in || !tex_out)
        {
            return;
        }

        // clear to full rate on first use or after render target recreation
        if (tex_out != m_pass_state.vrs_last_cleared_texture)
        {
            RHI_CommandList::ClearTexture(tex_out, Color(0.0f, 0.0f, 0.0f, 0.0f));
            m_pass_state.vrs_last_cleared_texture = tex_out;
        }

        RenderPass pass("variable_rate_shading", shader_c);
        pass.Bind(Renderer_BindingsSrv::tex,      tex_in);
        pass.Bind(Renderer_BindingsUav::tex_uint, tex_out);
        pass.Dispatch(tex_out);
    }

    void Renderer::Pass_ComputeBatchA(
        bool update_skysphere,
        RHI_SyncPrimitive* upload_timeline,
        uint64_t upload_value
    )
    {
        RHI_CommandList::BeginMarker("compute_batch_a");

        m_pass_state.skip_rt_trace = m_frame_packet.tlas_prepared_on_main ? m_pass_state.skip_rt_trace : false;

        // accel structures first so batch b's rt passes inherit the tlas via compute queue order
        if (!m_frame_packet.tlas_prepared_on_main)
        {
            UpdateAccelerationStructures(upload_timeline, upload_value);
        }

        // only needs the camera frustum and the light list, so it overlaps the gbuffer pass instead of waiting in batch b
        Pass_LightClusterAssign();

        {
            RHI_Shader* lut_shader = GetShader(Renderer_Shader::light_integration_c);
            const uint64_t lut_hash = lut_shader ? lut_shader->GetHash() : 0;
            if (lut_shader && lut_shader->IsCompiled() &&
                (!m_pass_state.brdf_lut_produced || m_pass_state.brdf_lut_shader_hash != lut_hash))
            {
                m_pass_state.brdf_lut_produced = Pass_Lut_BrdfSpecular();
                if (m_pass_state.brdf_lut_produced)
                    m_pass_state.brdf_lut_shader_hash = lut_hash;
            }
        }

        if (update_skysphere)
        {
            if (!m_pass_state.atmosphere_lut_produced)
            {
                m_pass_state.atmosphere_lut_produced = Pass_Lut_AtmosphericScattering();
            }
            if (!m_pass_state.cloud_noise_produced)
            {
                m_pass_state.cloud_noise_produced = Pass_CloudNoise();
            }
        }

        RHI_CommandList::EndMarker();
    }

    bool Renderer::Pass_ComputeBatchB(bool include_gi, bool trace_shadows_on_graphics)
    {
        bool denoise_on_graphics = false;
        RHI_CommandList::BeginMarker("compute_batch_b");
        if (!IsRestirActive())
        {
            Pass_ScreenSpaceAmbientOcclusion();
            Pass_ScreenSpaceShadows();
            if (!trace_shadows_on_graphics && Pass_RayTracedShadows())
            {
                // Keep SIGMA on one queue across camera moves. Switching queues
                // forces NRD to drain both queues and recreate its history.
                denoise_on_graphics = RHI_Device::CanOverlapCompute();
                if (!denoise_on_graphics)
                    Pass_Denoise_RayTracedShadows();
            }
        }
        if (include_gi && IsRestirActive())
        {
            Pass_ReSTIR_WithHistory(false);
        }
        RHI_CommandList::EndMarker();
        return denoise_on_graphics;
    }

    bool Renderer::Pass_ReSTIR_CopyGBuffer()
    {
        // Keep the visible primary guides, including transparent surfaces, for replay.
        const bool async_wanted = cvar_restir_pt_async.GetValueAs<bool>() && RHI_Device::IsAsyncComputeConcurrent();
        if (secondary_render_root_active || IsStereoView() || Window::IsMinimized() || !cvar_restir_pt.GetValueAs<bool>() || !RHI_Device::Caps().ray_tracing)
        {
            m_pass_state.restir.gbuffer_copy_frames = 0;
            return false;
        }

        const uint32_t index = m_pass_state.restir.gbuffer_copy_index ^ 1;
        const uint32_t base  = static_cast<uint32_t>(index == 0 ? Renderer_RenderTarget::restir_gbuffer_color_0 : Renderer_RenderTarget::restir_gbuffer_color_1);
        const Renderer_RenderTarget sources[] =
        {
            Renderer_RenderTarget::gbuffer_color,
            Renderer_RenderTarget::gbuffer_normal,
            Renderer_RenderTarget::gbuffer_material,
            Renderer_RenderTarget::gbuffer_emissive,
            Renderer_RenderTarget::gbuffer_velocity,
            Renderer_RenderTarget::gbuffer_depth
        };
        for (uint32_t i = 0; i < 6; i++)
        {
            if (!async_wanted && i != 1 && i != 5)
                continue;
            RHI_Texture* source      = GetRenderTarget(sources[i]);
            RHI_Texture* destination = GetRenderTarget(static_cast<Renderer_RenderTarget>(base + i));
            if (!source || !destination || source->GetWidth() != destination->GetWidth() || source->GetHeight() != destination->GetHeight())
            {
                m_pass_state.restir.gbuffer_copy_frames = 0;
                return false;
            }
        }

        RHI_CommandList::BeginMarker("restir_gbuffer_copy");
        for (uint32_t i = 0; i < 6; i++)
        {
            if (!async_wanted && i != 1 && i != 5)
                continue;
            RHI_CommandList::Copy(GetRenderTarget(sources[i]), GetRenderTarget(static_cast<Renderer_RenderTarget>(base + i)), false);
        }
        RHI_CommandList::EndMarker();

        m_pass_state.restir.gbuffer_copy_index = index;
        m_pass_state.restir.gbuffer_copy_frames++;
        return true;
    }

    void Renderer::Pass_ReSTIR_WithHistory(bool use_current_copy)
    {
        // Sync tracing reads the live G-buffer and its preserved history.
        // Async tracing also reads current copies so graphics can overwrite the originals.
        const uint32_t current  = m_pass_state.restir.gbuffer_copy_index;
        const uint32_t base     = static_cast<uint32_t>(current == 0 ? Renderer_RenderTarget::restir_gbuffer_color_0 : Renderer_RenderTarget::restir_gbuffer_color_1);
        const uint32_t base_old = static_cast<uint32_t>(current == 0 ? Renderer_RenderTarget::restir_gbuffer_color_1 : Renderer_RenderTarget::restir_gbuffer_color_0);
        const pair<Renderer_RenderTarget, uint32_t> redirects[] =
        {
            { Renderer_RenderTarget::gbuffer_color,             base + 0 },
            { Renderer_RenderTarget::gbuffer_normal,            base + 1 },
            { Renderer_RenderTarget::gbuffer_material,          base + 2 },
            { Renderer_RenderTarget::gbuffer_emissive,          base + 3 },
            { Renderer_RenderTarget::gbuffer_velocity,          base + 4 },
            { Renderer_RenderTarget::gbuffer_depth,             base + 5 },
            { Renderer_RenderTarget::gbuffer_normal_previous,   base_old + 1 },
            { Renderer_RenderTarget::gbuffer_velocity_previous, base_old + 4 },
            { Renderer_RenderTarget::gbuffer_depth_previous,    base_old + 5 }
        };
        auto& render_targets = GetRenderTargets();
        auto redirect = [&]()
        {
            for (const auto& [target, copy] : redirects)
            {
                if (!use_current_copy &&
                    (m_pass_state.restir.gbuffer_copy_frames < 2 ||
                     (target != Renderer_RenderTarget::gbuffer_normal_previous &&
                      target != Renderer_RenderTarget::gbuffer_depth_previous)))
                    continue;
                swap(render_targets[static_cast<uint32_t>(target)], render_targets[copy]);
            }
        };

        redirect();
        RHI_CommandList::BeginMarker(use_current_copy ? "restir_async" : "restir_sync");
        Pass_ReSTIR_PathTracing();
        Pass_ReSTIR_Denoising();
        RHI_CommandList::EndMarker();
        redirect();
    }

    void Renderer::Pass_GraphicsPhase1_Geometry(bool cull_prepared_async, bool scatter_prepared_async)
    {
        // the async path already ran both cull_early and cull_late before Pass_ComputeBatchA
        if (!cull_prepared_async)
        {
            Pass_Cull_Early();
            Pass_Cull_Late();
            // populate the gpu procedural grass ring before the geometry rasters that consume it
            // safe to run unconditionally, the pass early-outs when grass is disabled
            Pass_Grass_Populate();
            Pass_Grass_Interaction();
        }
        Pass_GBuffer(false, scatter_prepared_async);
        Pass_MeshletVisualize();
    }

    void Renderer::Pass_GraphicsPhase2_ShadowsAndRT()
    {
        // Select one shadow technique before entering the raster pass.
        if (!IsRayTracedShadowsActive())
        {
            Pass_ShadowMaps();
        }
    }

    void Renderer::ProduceFrame_PerEye(
        uint32_t eye,
        uint32_t eye_layer,
        bool early_work_recorded,
        bool clouds_prepared_early,
        bool reflections_shaded_early,
        bool water_visible,
        bool rt_gi_async,
        RHI_SyncPrimitive* compute_b_timeline,
        uint64_t compute_b_value,
        RHI_SyncPrimitive* rt_gi_timeline,
        uint64_t rt_gi_value
    )
    {
        const bool clouds_prepared = early_work_recorded ? clouds_prepared_early : Pass_Clouds_Prepare(eye_layer);
        if (IsRestirActive())
        {
            m_pass_state.subsurface_scattered = false;
            if (cvar_subsurface_scattering.GetValueAs<bool>() && m_pass_state.subsurface_profiles_present)
            {
                Pass_Light(false, eye_layer);
                Pass_Light_Subsurface(eye_layer);
            }
            Pass_Light_Composition(false, eye_layer);
        }
        else
        {
            Pass_Light(false, eye_layer);
            Pass_Light_Subsurface(eye_layer);
            Pass_Light_Composition(false, eye_layer);
            // screen-probe ray traced gi runs before opaque ibl so indirect bounce is baked into frame_render before water refraction copies it
            if (rt_gi_async && rt_gi_timeline)
            {
                // overlap reflection denoising on Graphics with Pass_RayTracedGI running on Async Compute when reflections ran early,
                // then submit this pre-IBL batch waiting only on ComputeB so Graphics waits on RT GI right before Pass_Light_Ibl
                if (reflections_shaded_early)
                {
                    Pass_Reflections_Denoise(eye_layer);
                }
                RHI_Device::Submit(RHI_Frame_List::Graphics, nullptr, false, nullptr, compute_b_timeline, compute_b_value);
                RHI_Device::Bind(RHI_Frame_List::Graphics);
                m_cross_queue_sync.pending_compute_timeline       = rt_gi_timeline;
                m_cross_queue_sync.pending_compute_timeline_value = rt_gi_value;
                RHI_Device::SetFrameWait(rt_gi_timeline, rt_gi_value);
            }
            else if (IsRayTracedGiActive())
            {
                Pass_RayTracedGI();
            }
            if (!IsSecondaryViewActive() && !IsStereoView() && WantsSplitRc())
            {
                Pass_SplitRc(tlas_layout_valid ? static_cast<uint32_t>(tlas_geometry_infos.size()) : 0u);
            }
            // opaque ambient must be in the frame before water copies its underwater refraction background
            Pass_Light_Ibl(false, eye_layer);

            if (eye == 0)
            {
                Pass_LightClusterVisualize();
            }

            if (water_visible)
            {
                RHI_CommandList::Blit(GetRenderTarget(Renderer_RenderTarget::frame_render), GetRenderTarget(Renderer_RenderTarget::frame_render_opaque), false);
                if (clouds_prepared)
                {
                    Pass_Clouds_Composite(eye_layer, GetRenderTarget(Renderer_RenderTarget::frame_render_opaque));
                }

                Pass_GBuffer(true);
                Pass_Light(true, eye_layer);
                Pass_Light_Composition(true, eye_layer);
            }

            // trace after water gbuffer so water pixels own their reflection rays instead of the seabed behind them
            // without ray tracing the ambient occlusion has to be ready first, it dims the sky where the screen has no answer
            if (!early_work_recorded || water_visible || !RHI_Device::Caps().ray_tracing)
            {
                Pass_Reflections_Trace(eye_layer);
            }

            if (water_visible)
            {
                Pass_Light_Ibl(true, eye_layer);
            }
            if (!reflections_shaded_early)
            {
                Pass_Reflections_Shade(eye_layer);
            }
            if (!rt_gi_async || !reflections_shaded_early)
            {
                Pass_Reflections_Denoise(eye_layer);
            }

            Pass_Reflections_Apply(eye_layer);
            Pass_Reflections_Snapshot();
        }
        Pass_LightFlares(eye_layer);
        Pass_DistantLamps(eye_layer);
        Pass_DistantCars(eye_layer);
        // Fog the background to scene depth. Clouds add only the fog in front
        // of their own layer. Keep fog inspection modes on top of the scene.
        const bool inspect_fog = cvar_fog_debug.GetValue() >= 0.5f;
        if (!inspect_fog)
        {
            Pass_Fog_Composite(eye_layer);
        }
        if (clouds_prepared)
        {
            const bool xr_stereo = IsStereoView();
            Pass_Clouds(eye_layer, !xr_stereo || eye == Xr::eye_count - 1);
        }

        if (inspect_fog)
        {
            Pass_Fog_Composite(eye_layer);
        }

        // forward glass and alpha-blended meshes composite over the finished opaque + water + clouds + fog frame
        if (!IsRestirActive() && m_forward_transparents_present)
        {
            Pass_Transparent(eye, eye_layer);
        }

        // particles remain foreground content and composite after world space clouds
        Pass_Upscaler_Reactivity(eye_layer);
        // particles simulate as they draw, a second view would step the world's emitters twice
        if (eye == 0 && !secondary_render_root_active)
        {
            Pass_Particles_Render();
        }

        Pass_SplitRcDiagnostic();
        Pass_AA_Upscale(eye_layer);
        Pass_PostProcess(eye_layer);

        if (IsStereoView())
        {
            RHI_CommandList::BlitToArrayLayer(
                GetRenderTarget(Renderer_RenderTarget::frame_output),
                GetRenderTarget(Renderer_RenderTarget::frame_output_stereo),
                eye
            );
        }
    }

    bool Renderer::IsPathTracingActive()
    {
        return cvar_path_tracing.GetValueAs<bool>() && IsShaderGroupReady(ShaderGroup::PathTracing) && RHI_Device::Caps().ray_tracing &&
            !secondary_render_root_active && !IsStereoView();
    }

    uint32_t Renderer::GetPathTracingSampleCount()
    {
        return m_pass_state.path_tracing.samples;
    }

    bool Renderer::IsPathTracingDenoised()
    {
        return m_pass_state.path_tracing.denoiser.preview_valid;
    }

    void Renderer::ResetPathTracing()
    {
        m_pass_state.path_tracing.samples                  = 0;
        m_pass_state.path_tracing.phase                    = 0;
        m_pass_state.path_tracing.slow_frames              = 0;
        m_pass_state.path_tracing.denoiser.samples         = 0;
        m_pass_state.path_tracing.denoiser.guides_valid    = false;
        m_pass_state.path_tracing.denoiser.complete_guides = false;
        m_pass_state.path_tracing.denoiser.preview_valid   = false;
    }

    void Renderer::Pass_PathTracing(bool sky_changed)
    {
        auto& history = m_pass_state.path_tracing;
        string requested_sky;
        {
            lock_guard lock(reference_sky_mutex);
            requested_sky = reference_sky_path;
        }
        if (history.environment_path != requested_sky)
        {
            history.environment_path = requested_sky;
            history.environment = requested_sky.empty() ? nullptr : load_reference_sky(requested_sky, history.environment_lux);
            if (!requested_sky.empty() && !history.environment)
                SP_LOG_WARNING("Cannot load reference sky '%s', using the world sky", requested_sky.c_str());
            sky_changed = true;
        }
        const float sky_scale = history.environment ? clamp(cvar_reference_lux.GetValue(), 0.01f, 200000.0f) / history.environment_lux : 0.0f;
        sky_changed |= history.environment_scale != sky_scale;
        history.environment_scale = sky_scale;
        RHI_Texture* output = GetRenderTarget(Renderer_RenderTarget::frame_output);
        const bool has_scene = m_tlas && m_tlas->GetRhiResource();
        RHI_Shader* shader = GetShader(has_scene ? Renderer_Shader::path_tracing_c : Renderer_Shader::path_tracing_sky_c);
        if (!GetViewCamera() || (!has_scene && frame_is_loading) || m_pass_state.skip_rt_trace ||
            !m_pass_state.atmosphere_lut_produced || !shader || !shader->IsCompiled())
        {
            ResetPathTracing();
            RHI_CommandList::ClearTexture(output, Color::standard_black);
            return;
        }

        if (!history.accumulation || history.accumulation->GetWidth() != output->GetWidth() ||
            history.accumulation->GetHeight() != output->GetHeight())
        {
            history.denoiser = {};
            history.stride   = 1;
            history.accumulation = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D,
                output->GetWidth(), output->GetHeight(), 1, 1, RHI_Format::R32G32B32A32_Float,
                RHI_Texture_Srv | RHI_Texture_Uav, "path_tracing_history");
            ResetPathTracing();
        }
        const float requested_bounces = cvar_path_tracing_bounces.GetValue();
        const uint32_t bounces = static_cast<uint32_t>(std::isfinite(requested_bounces) ? std::clamp(requested_bounces, 1.0f, 32.0f) : 8.0f);
        const Matrix& camera = view().frame.view_projection_unjittered;
        const bool subsurface = cvar_subsurface_scattering.GetValueAs<bool>();
        auto matrices_close = [](const Matrix& a, const Matrix& b) -> bool
        {
            const float* ea = a.Data();
            const float* eb = b.Data();
            for (uint32_t i = 0; i < 16; ++i)
            {
                if (abs(ea[i] - eb[i]) > 1e-6f)
                {
                    return false;
                }
            }
            return true;
        };
        // Camera transport is part of every sample, so changing the medium starts a new mean.
        uint64_t shader_hash = rhi_hash_combine(shader->GetHash(), view().frame.options & frame_option::path_local_shadows);
        for (Renderer_Shader id : { Renderer_Shader::fog_sky_visibility_c, Renderer_Shader::fog_inject_c, Renderer_Shader::fog_integrate_c })
        {
            RHI_Shader* fog_shader = GetShader(id);
            shader_hash = rhi_hash_combine(shader_hash, fog_shader && fog_shader->IsCompiled() ? fog_shader->GetHash() : 0);
        }
        for (float value : { cvar_mist_density.GetValue(), cvar_mist_height.GetValue(), cvar_ground_mist.GetValue(), cvar_mist_variation.GetValue() })
            shader_hash = rhi_hash_combine(shader_hash, std::hash<float>{}(value));
        if (!matrices_close(history.camera, camera) || history.accumulated_revision != history.scene_revision ||
            history.shader_hash != shader_hash || history.bounces != bounces || history.subsurface != subsurface || sky_changed)
        {
            ResetPathTracing();
        }
        history.camera = camera;
        history.accumulated_revision = history.scene_revision;
        history.shader_hash = shader_hash;
        history.bounces = bounces;
        history.subsurface = subsurface;

        auto& denoiser = history.denoiser;
        RHI_Shader* guided_shader = GetShader(Renderer_Shader::path_tracing_guided_c);
        RHI_Shader* resolve_shader = GetShader(Renderer_Shader::path_tracing_nrd_resolve_c);
        constexpr uint32_t denoise_converged_samples = 512;
        const bool guided = has_scene && cvar_path_tracing_denoise.GetValueAs<bool>() && RHI_VendorTechnology::Denoise_IsSupported(Denoise_Signal::Reference) &&
            guided_shader && guided_shader->IsCompiled() && resolve_shader && resolve_shader->IsCompiled();
        const bool use_denoiser = guided && denoiser.samples < denoise_converged_samples;
        auto texture = [&](RHI_Format format, const char* name, uint32_t flags = 0)
        {
            return make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, output->GetWidth(), output->GetHeight(),
                1, 1, format, RHI_Texture_Srv | RHI_Texture_Uav | flags, name);
        };
        if (!guided)
        {
            denoiser.samples         = 0;
            denoiser.guides_valid    = false;
            denoiser.complete_guides = false;
            denoiser.preview_valid   = false;
        }
        else if (!use_denoiser)
        {
            // Fully converged to the unbiased raw path-traced mean; skip NRD completely.
            denoiser.preview_valid = false;
        }
        else if (!denoiser.preview)
        {
            denoiser.motion      = texture(RHI_Format::R16G16_Float, "reference_nrd_motion", RHI_Texture_ClearBlit);
            denoiser.normal      = texture(RHI_Format::R10G10B10A2_Unorm, "reference_nrd_normal");
            denoiser.depth       = texture(RHI_Format::R32_Float, "reference_nrd_viewz");
            denoiser.diffuse     = texture(RHI_Format::R32G32B32A32_Float, "reference_diffuse_history");
            denoiser.specular    = texture(RHI_Format::R32G32B32A32_Float, "reference_specular_history");
            denoiser.emission    = texture(RHI_Format::R16G16B16A16_Float, "reference_emission_history");
            denoiser.diff_factor = texture(RHI_Format::R16G16B16A16_Float, "reference_diffuse_factor");
            denoiser.spec_factor = texture(RHI_Format::R16G16B16A16_Float, "reference_specular_factor");
            denoiser.input       = texture(RHI_Format::R16G16B16A16_Float, "reference_nrd_input");
            denoiser.output      = texture(RHI_Format::R16G16B16A16_Float, "reference_nrd_output");
            denoiser.spec_input  = texture(RHI_Format::R16G16B16A16_Float, "reference_nrd_spec_input");
            denoiser.spec_output = texture(RHI_Format::R16G16B16A16_Float, "reference_nrd_spec_output");
            denoiser.preview     = texture(RHI_Format::R16G16B16A16_Float, "reference_nrd_preview");
            // Motion is zero in a static accumulation. A camera or scene edit starts a new sweep.
            RHI_CommandList::ClearTexture(denoiser.motion.get(), Color::standard_black);
        }
        RHI_Texture* target = history.accumulation.get();
        // Stop before the sample count loses integer precision in the FP32 running mean.
        if (history.samples < (1u << 24))
        {
            // Adapt spatial stride between sweeps so fast GPUs trace 1 full spp per frame (stride 1)
            // while heavy scenes or slower GPUs stay responsive without hitting TDR.
            if (history.phase == 0)
            {
                if (history.samples >= 2)
                {
                    const float frame_ms = static_cast<float>(Timer::GetDeltaTimeRealMs());
                    if (frame_ms > 45.0f)
                    {
                        if (++history.slow_frames >= 3)
                        {
                            history.stride      = min(history.stride + 1u, 8u);
                            history.slow_frames = 0;
                        }
                    }
                    else
                    {
                        history.slow_frames = 0;
                        if (frame_ms < 22.0f && history.stride > 1u)
                        {
                            --history.stride;
                        }
                    }
                }
                history.stride = clamp(history.stride, 1u, 8u);
            }
            const uint32_t stride = history.stride;
            auto blocks = [&](uint32_t pixels) { return (pixels + stride - 1) / stride; };

            // Reproject only within the same reference view. The primary ray supplies
            // the endpoint for composition, so there is no raster depth dependency.
            if (history.samples == 0 && history.phase == 0)
                m_pass_state.ResetCameraHistory();
            if (HasWater())
                Pass_Ocean();
            Pass_Fog(0);

            bool traced = false;
            {
                RenderPass pass("path_tracing", use_denoiser ? guided_shader : shader);
                if (use_denoiser)
                {
                    const bool write_guides = !denoiser.guides_valid;
                    pass.Set(pass_path_tracing::write_guides, write_guides);
                    pass.Set(pass_path_tracing::denoiser_samples, denoiser.samples);
                    if (history.phase == 0 && write_guides)
                    {
                        denoiser.complete_guides = true;
                    }
                    pass.Bind("pt_diffuse_history", denoiser.diffuse.get());
                    pass.Bind("pt_specular_history", denoiser.specular.get());
                    pass.Bind("pt_diffuse_factor", denoiser.diff_factor.get());
                    pass.Bind("pt_specular_factor", denoiser.spec_factor.get());
                    pass.Bind("pt_emission_history", denoiser.emission.get());
                    pass.Bind(Renderer_BindingsUav::tex2, denoiser.normal.get());
                    pass.Bind(Renderer_BindingsUav::tex3, denoiser.depth.get());
                    pass.Bind(Renderer_BindingsUav::tex4, denoiser.input.get());
                    pass.Bind(Renderer_BindingsUav::tex5, denoiser.spec_input.get());
                }
                if (has_scene)
                {
                    pass.Bind(Renderer_BindingsSrv::tlas, m_tlas.get());
                    GetBuffer(Renderer_Buffer::GeometryInfo)->ResetOffset();
                    pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
                }
                pass.Bind(Renderer_BindingsSrv::tex, Renderer_RenderTarget::lut_atmosphere_transmittance);
                pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::lut_atmosphere_multiscatter);
                pass.Bind("tex_fog_extinction", Renderer_RenderTarget::fog_extinction);
                pass.Bind("tex_fog_air_source", m_pass_state.fog_source);
                pass.Bind("tex_fog_water_source", m_pass_state.fog_water_source);
                pass.Bind("tex_fog_scattering", Renderer_RenderTarget::fog_integrated);
                pass.Bind("tex_fog_transmittance", Renderer_RenderTarget::fog_transmittance);
                pass.Bind(Renderer_BindingsSrv::tex3, history.environment ? history.environment.get() : GetLightingEnvironment());
                pass.Bind(Renderer_BindingsSrv::tex6, Renderer_RenderTarget::cloud_shadow);
                pass.Set(pass_path_tracing::environment_scale, sky_scale);
                pass.Bind(Renderer_BindingsUav::tex,  target);
                pass.Set(pass_path_tracing::samples, history.samples);
                pass.Set(pass_path_tracing::bounces, bounces);
                pass.Set(pass_path_tracing::stride, stride);
                pass.Set(pass_path_tracing::phase, history.phase);
                pass.Dispatch((blocks(output->GetWidth()) + 7) / 8, (blocks(output->GetHeight()) + 7) / 8);
                traced = pass.Ready();
            }
            if (!traced && history.samples == 0 && history.phase == 0)
            {
                RHI_CommandList::ClearTexture(output, Color::standard_black);
                return;
            }
            if (traced && ++history.phase == stride * stride)
            {
                history.phase = 0;
                ++history.samples;
                if (use_denoiser)
                {
                    ++denoiser.samples;
                    if (denoiser.complete_guides)
                    {
                        denoiser.guides_valid = true;
                    }
                    const bool run_denoiser = denoiser.guides_valid && (denoiser.samples <= 32 || (denoiser.samples % 4) == 0);
                    if (run_denoiser)
                    {
                        RenderPass pass("reference_denoise");
                        RHI_VendorTechnology::DenoiseRequest request;
                        request.signal           = Denoise_Signal::Reference;
                        request.input            = denoiser.input.get();
                        request.output           = denoiser.output.get();
                        request.motion           = denoiser.motion.get();
                        request.normal_roughness = denoiser.normal.get();
                        request.view_z           = denoiser.depth.get();
                        request.specular_input   = denoiser.spec_input.get();
                        request.specular_output  = denoiser.spec_output.get();
                        request.samples          = denoiser.samples;
                        denoiser.preview_valid   = RHI_VendorTechnology::Denoise(request);
                        if (denoiser.preview_valid)
                        {
                            pass.Shader(resolve_shader);
                            pass.Bind(Renderer_BindingsSrv::tex,  target);
                            pass.Bind(Renderer_BindingsSrv::tex2, denoiser.depth.get());
                            pass.Bind(Renderer_BindingsSrv::tex3, denoiser.output.get());
                            pass.Bind(Renderer_BindingsSrv::tex4, denoiser.spec_output.get());
                            pass.Bind(Renderer_BindingsSrv::tex5, denoiser.diff_factor.get());
                            pass.Bind(Renderer_BindingsSrv::tex6, denoiser.spec_factor.get());
                            pass.Bind("pt_emission_srv", denoiser.emission.get());
                            pass.Bind(Renderer_BindingsUav::tex,  denoiser.preview.get());
                            pass.Set(pass_path_tracing::denoiser_samples, denoiser.samples);
                            pass.Dispatch(denoiser.preview.get());
                            denoiser.preview_valid = pass.Ready();
                        }
                    }
                }
            }
        }
        if (denoiser.preview_valid)
            target = denoiser.preview.get();

        // Meter the accumulated radiance only in automatic mode. Manual
        // exposure comes directly from the camera in the frame constants.
        if (m_frame_packet.camera_auto_exposure_enabled)
        {
            Pass_AutoExposure(history.accumulation.get());
            RHI_CommandList::Blit(GetRenderTarget(Renderer_RenderTarget::auto_exposure),
                GetRenderTarget(Renderer_RenderTarget::auto_exposure_previous), false);
        }
        Pass_Tonemap(target, output);
        Pass_Screenshot(target);
        m_taau_reset_history = true;
        m_pass_state.hiz_history_valid = false;
        m_pass_state.restir.history_invalid = true;
    }

    void Renderer::ProduceFrame()
    {
        SP_PROFILE_CPU();

        // The primary view owns the page pool. Ray tracing and views without a sun skip the raster pass.
        auto& vsm = m_pass_state.virtual_shadows;
        if (vsm.depth && !IsSecondaryViewActive() && vsm.frame + 1 < GetFrameNumber())
            vsm = {};

        // ReSTIR readers and writers share a reservoir layout. When the common
        // hit or miss program changes, all ray pipelines also share a payload.
        // Keep the old modules live until every affected replacement is ready.
        const auto& shaders = GetShaders();
        auto is_restir_shader = [](const auto& shader)
        {
            return shader->GetFilePath().find("restir_pt") != string::npos;
        };
        auto needs_reload = [&](Renderer_Shader id)
        {
            const auto& shader = shaders[static_cast<size_t>(id)];
            return shader && (shader->IsReloading() || shader->ReloadFailed());
        };
        const bool shared_stages_changed = needs_reload(Renderer_Shader::ray_miss_r) || needs_reload(Renderer_Shader::ray_hit_r);
        auto reload_together = [&](const auto& shader)
        {
            const auto stage = shader->GetShaderStage();
            const bool ray_stage = stage == RHI_Shader_Type::RayGeneration || stage == RHI_Shader_Type::RayMiss || stage == RHI_Shader_Type::RayHit;
            return (shared_stages_changed && ray_stage) || is_restir_shader(shader);
        };

        bool group_ready = true;
        for (const auto& shader : shaders)
        {
            if (!shader || !reload_together(shader))
                continue;

            if (shader->ReloadReadyFailed())
                shader->ApplyReload(); // Report the error and keep the last good module.

            if (shader->IsReloading() ? !shader->IsReloadReady() : shader->ReloadFailed())
                group_ready = false;
        }

        // Hot reloaded shaders swap before this frame builds any pipelines.
        bool restir_changed = false;
        for (const auto& shader : shaders)
        {
            if (shader && shader->IsReloadReady() && (group_ready || !reload_together(shader)))
            {
                const uint64_t previous_hash = shader->GetHash();
                shader->ApplyReload();
                restir_changed |= is_restir_shader(shader) && previous_hash != shader->GetHash();
            }
        }
        if (restir_changed)
        {
            m_pass_state.restir.reservoirs_initialized = false;
            m_pass_state.restir.history_invalid = true;
            RHI_VendorTechnology::ResetHistory();
            ResetTaauHistory();
            SP_LOG_INFO("ReSTIR shader reload applied as a group; history reset");
        }

        // prewarm compute, ray-tracing, and cached graphics PSOs in the background as shaders become ready
        pso_prewarm::tick();

        // Skip scene recording during initial shader compilation; never wait on the compiler here.
        static bool shaders_ready = false;
        if (!shaders_ready)
        {
            for (const auto& shader : GetShaders())
            {
                if (!shader)
                {
                    continue;
                }
                const RHI_ShaderCompilationState state = shader->GetCompilationState();
                if (
                    state == RHI_ShaderCompilationState::Idle ||
                    state == RHI_ShaderCompilationState::Compiling
                )
                {
                    if (RHI_Device::IsRecording(RHI_Frame_List::ComputeA))
                    {
                        // PrepareFrame may already have recorded BLAS/TLAS work. It
                        // needs the upload fence even when shader compilation skips the scene.
                        const RHI_Work compute = RHI_Device::Submit(RHI_Frame_List::ComputeA, nullptr, false, nullptr,
                            m_frame_packet.tlas_prepared_on_main ? m_frame_packet.uploads_timeline : nullptr, m_frame_packet.uploads_value);
                        m_cross_queue_sync.pending_compute_timeline       = compute.timeline.get();
                        m_cross_queue_sync.pending_compute_timeline_value = compute.value;
                        RHI_Device::SetFrameWait(compute.timeline.get(), compute.value);
                    }
                    if (RHI_Device::IsRecording(RHI_Frame_List::ComputeB))
                    {
                        RHI_Device::Submit(RHI_Frame_List::ComputeB, nullptr, false);
                    }

                    // the compilation progress overlay is the only thing worth showing while the scene can't render
                    if (!secondary_render_root_active)
                    {
                        RHI_Texture* frame_output = GetRenderTarget(Renderer_RenderTarget::frame_output);
                        RHI_Device::Bind(RHI_Frame_List::Graphics);
                        RHI_CommandList::ClearTexture(frame_output, Color::standard_black);
                        Pass_Text(frame_output, true);
                    }
                    return;
                }
            }
            shaders_ready = true;
        }

        RHI_Texture* rt_output = GetRenderTarget(Renderer_RenderTarget::frame_output);
        // Refresh the panorama once when entering reference mode; subsequent sky/sun changes are detected by UpdateSkysphereConvergenceState().
        if (IsPathTracingActive() && !m_pass_state.path_tracing.accumulation)
        {
            m_pass_state.sky.first_frame = true;
        }
        const bool update_skysphere = !secondary_render_root_active;

        RHI_Work uploads;
        if (m_frame_packet.tlas_prepared_on_main)
        {
            uploads.value = m_frame_packet.uploads_value;
        }
        else
        {
            RHI_Device::Bind(RHI_Frame_List::Graphics);
            {
                vector<QueuedTextureUpload> texture_uploads;
                {
                    lock_guard lock(queued_texture_uploads_mutex);
                    texture_uploads.swap(queued_texture_uploads);
                }
                for (const QueuedTextureUpload& upload : texture_uploads)
                {
                    ++m_pass_state.path_tracing.scene_revision;
                    upload.texture->UpdateRegion(upload.x, upload.y, upload.width, upload.height, upload.data.data(), true);
                }
            }
            // the emissive pool is rewritten in place, last frame's async gi may still be sampling it
            RHI_SyncPrimitive* uploads_wait_timeline = m_cross_queue_sync.gi_upload_hazard ? m_cross_queue_sync.gi_timeline : nullptr;
            const uint64_t uploads_wait_value        = uploads_wait_timeline ? m_cross_queue_sync.gi_timeline_value : 0;
            m_cross_queue_sync.gi_upload_hazard      = false;
            uploads = RHI_Device::Submit(RHI_Frame_List::Graphics, nullptr, false, nullptr, uploads_wait_timeline, uploads_wait_value);
        }
        RHI_SyncPrimitive* uploads_timeline_ptr = m_frame_packet.tlas_prepared_on_main ? m_frame_packet.uploads_timeline : uploads.timeline.get();
        const uint64_t uploads_timeline_val     = m_frame_packet.tlas_prepared_on_main ? m_frame_packet.uploads_value : uploads.value;

        // Raster and path tracing share the view's meter. Both must start at
        // the measured target when the camera, mode or history texture changes.
        Camera* exposure_camera = m_frame_packet.valid ? m_frame_packet.camera_identity : GetViewCamera();
        const bool has_early_camera = exposure_camera != nullptr;
        const bool auto_exposure_enabled = has_early_camera && (m_frame_packet.valid ? m_frame_packet.camera_auto_exposure_enabled
            : exposure_camera->GetExposureMode() == CameraExposureMode::automatic);
        RHI_Texture* tex_exposure_previous = GetRenderTarget(Renderer_RenderTarget::auto_exposure_previous);
        auto& exposure = view().exposure;
        exposure.history_reset = auto_exposure_enabled &&
            (exposure_camera != exposure.camera || tex_exposure_previous != exposure.history_texture || !exposure.was_automatic);
        exposure.camera          = exposure_camera;
        exposure.history_texture = tex_exposure_previous;
        exposure.was_automatic   = auto_exposure_enabled;
        if (exposure.history_reset)
        {
            // Record the clear before the geometry submission that async GI
            // waits on. Both queues can sample the old exposure for lighting.
            RHI_Device::Bind(RHI_Frame_List::Graphics);
            RHI_CommandList::ClearTexture(tex_exposure_previous, Color::standard_black);
            RHI_CommandList::PrepareTextureForCompute(tex_exposure_previous);
        }

        if (IsPathTracingActive())
        {
            RHI_Device::Bind(RHI_Frame_List::ComputeA);
            Pass_ComputeBatchA(update_skysphere, uploads.timeline.get(), uploads.value);
            RHI_Work batch_a = RHI_Device::Submit(
                RHI_Frame_List::ComputeA,
                nullptr,
                false,
                nullptr,
                uploads.timeline.get(),
                uploads.value
            );
            m_cross_queue_sync.pending_compute_timeline       = batch_a.timeline.get();
            m_cross_queue_sync.pending_compute_timeline_value = batch_a.value;
            RHI_Device::SetFrameWait(batch_a.timeline.get(), batch_a.value);

            // Keep the normal queue dependency on compute A (AS builds and sky LUTs).
            // Everything after this branch is the hybrid raster pipeline.
            if (RHI_Device::IsRecording(RHI_Frame_List::ComputeB))
                RHI_Device::Submit(RHI_Frame_List::ComputeB, nullptr, false);
            RHI_Device::Bind(RHI_Frame_List::Graphics);
            // Hold the converged panorama fixed while integrating this lighting solution.
            const bool refresh_sky = m_pass_state.sky.warmup_this_frame || !m_pass_state.path_tracing.accumulation ||
                m_pass_state.cloud_environment.environment_baking;
            if (refresh_sky)
                Pass_Skysphere();
            Pass_PathTracing(refresh_sky);
            Pass_Text(rt_output, true, state().clean_view);
            if (!secondary_render_root_active)
                m_frame_packet.scene_recorded = true;
            return;
        }
        if (!secondary_render_root_active)
        {
            if (m_pass_state.path_tracing.accumulation)
                m_pass_state.ResetCameraHistory();
            m_pass_state.path_tracing.denoiser = {};
            m_pass_state.path_tracing.accumulation.reset();
            m_pass_state.path_tracing.environment.reset();
            m_pass_state.path_tracing.environment_path.clear();
            ResetPathTracing();
        }

        // Reuse the visibility result only after the frame slot's GPU work has
        // completed. Keep water after a positive result to cover camera motion.
        const uint32_t water_vis_slot = m_frame_resource_index % renderer_draw_data_buffer_count;
        if (!secondary_render_root_active && has_early_camera)
        {
            const Vector3 position = m_frame_packet.valid ? m_frame_packet.camera_position : Renderer::view().frame.camera_position;
            const Vector3 forward  = m_frame_packet.valid ? m_frame_packet.camera_forward : Renderer::view().frame.camera_forward;
            const bool camera_jumped = Vector3::DistanceSquared(position, m_pass_state.water_view_position) > 400.0f ||
                                       Vector3::Dot(forward, m_pass_state.water_view_forward) < 0.99f;
            m_pass_state.water_view_position = position;
            m_pass_state.water_view_forward  = forward;

            bool visible = !m_water_present || m_non_ocean_water_present || !m_pass_state.ocean || IsStereoView() || IsRestirActive() ||
                m_is_hiz_suppressed || !m_pass_state.hiz_history_valid || m_frame_num < 30 || camera_jumped ||
                position.y <= m_pass_state.ocean->GetSeaLevel() + 2.5f || !(m_pass_state.water_visibility_written & (1u << water_vis_slot));
            if (!visible)
            {
                RHI_Buffer* readback = GetBuffer(static_cast<Renderer_Buffer>(static_cast<uint32_t>(Renderer_Buffer::WaterVisibilityReadback0) + water_vis_slot));
                visible = !readback || !readback->GetMappedData() || *static_cast<const uint32_t*>(readback->GetMappedData()) != 0u;
            }
            if (visible)
                m_pass_state.water_visible_hold_frames = 30;
            else if (m_pass_state.water_visible_hold_frames > 0)
                --m_pass_state.water_visible_hold_frames;
        }
        const bool water_visible = m_water_present && (secondary_render_root_active || m_pass_state.water_visible_hold_frames > 0);

        const bool fog_prepared_async = has_early_camera && (IsRayTracedShadowsActive() || IsRestirActive()) &&
            !Xr::IsSessionRunning() && !IsSecondaryViewActive();
        const bool ocean_prepared_async = fog_prepared_async && !(IsRestirActive() && m_transparents_present);

        // Start early graphics work (wind, VRS, early+late depth prepass) BEFORE recording
        // Pass_ComputeBatchA so the GPU executes cull_early + cull_late while CPU prepares TLAS.
        // When ocean_prepared_async is active, Pass_Ocean runs on the async compute queue after
        // surface (ocean_wake) so it never delays cull_early on the graphics critical path.
        RHI_Work surface;
        RHI_Work scatter_work;
        RHI_Device::Bind(RHI_Frame_List::Graphics);
        if (!secondary_render_root_active)
        {
            Pass_WindField();
            Pass_Vegetation_Interaction();
            Pass_TerrainDeformation();
            Pass_OceanWake();
            Pass_CarRain();
            if (!ocean_prepared_async)
            {
                Pass_Ocean();
            }
        }
        const bool has_gpu_scatter = HasActiveGpuScatter();
        if (has_early_camera)
        {
            Pass_VariableRateShading();
            if (fog_prepared_async)
            {
                Pass_Cull_Early();
                if (!has_gpu_scatter)
                {
                    Pass_Cull_Late();
                }
                surface = RHI_Device::Submit(RHI_Frame_List::Graphics, nullptr, false);
            }
        }

        // Submit ComputeA (TLAS build) and sky LUTs BEFORE scatter_commands on the Compute queue.
        // ComputeA only waits on uploads, so it executes concurrently with cull_early on Graphics
        // instead of stalling behind scatter_commands' wait on surface (cull_early).
        RHI_Device::Bind(RHI_Frame_List::ComputeA);
        Pass_ComputeBatchA(update_skysphere, uploads_timeline_ptr, uploads_timeline_val);
        RHI_Work batch_a = RHI_Device::Submit(
            RHI_Frame_List::ComputeA,
            nullptr,
            false,
            nullptr,
            uploads_timeline_ptr,
            uploads_timeline_val
        );
        RHI_SyncPrimitive* batch_a_timeline = batch_a.timeline.get();
        const uint64_t batch_a_value        = batch_a.value;
        m_cross_queue_sync.pending_compute_timeline       = batch_a_timeline;
        m_cross_queue_sync.pending_compute_timeline_value = batch_a_value;
        RHI_Device::SetFrameWait(batch_a_timeline, batch_a_value);

        // Inland fog samples the sky, TLAS and the last ocean state. It needs
        // no screen-space inputs, so it can share the sky submission during culling.
        // On a meter reset, fog must wait for the graphics queue to clear the previous exposure.
        const bool fog_with_sky = update_skysphere && fog_prepared_async && !water_visible && !exposure.history_reset &&
            !IsRestirActive() && RHI_Device::CanOverlapCompute();
        RHI_CommandList* sky_commands = nullptr;
        RHI_Work sky_work;
        if (update_skysphere)
        {
            sky_commands = RHI_Device::GetQueue(RHI_Queue_Type::Compute)->NextCommandList();
            sky_commands->Begin();
            RHI_Device::Bind(sky_commands);
            Pass_Skysphere();
            if (fog_with_sky)
                Pass_Fog(0);
        }
        auto submit_sky = [&]()
        {
            if (!sky_commands)
            {
                return;
            }
            sky_commands->Submit(nullptr, false);
            sky_work     = sky_commands->GetWork();
            sky_commands = nullptr;
            m_cross_queue_sync.pending_compute_timeline       = sky_work.timeline.get();
            m_cross_queue_sync.pending_compute_timeline_value = sky_work.value;
            RHI_Device::SetFrameWait(sky_work.timeline.get(), sky_work.value);
        };

        if (has_early_camera && fog_prepared_async)
        {
            submit_sky();

            if (has_gpu_scatter)
            {
                // Record grass scatter BEFORE Pass_Cull_Late sets cull_late_active so Pass_Grass_Populate
                // samples gbuffer_depth_hiz_early (synced by surface) and overlaps Pass_Cull_Late cleanly.
                RHI_CommandList* scatter_commands = RHI_Device::GetQueue(RHI_Queue_Type::Compute)->NextCommandList();
                scatter_commands->Begin();
                RHI_Device::Bind(scatter_commands);
                Pass_Grass_Populate();
                Pass_Grass_Interaction();
                scatter_commands->Submit(nullptr, false, nullptr, surface.timeline.get(), surface.value);
                scatter_work = scatter_commands->GetWork();

                // cull_late reads cull_early's depth/Hi-Z and runs on Graphics concurrently with scatter_commands.
                RHI_Device::Bind(RHI_Frame_List::Graphics);
                Pass_Cull_Late();
                RHI_Device::Submit(RHI_Frame_List::Graphics, nullptr, false);
            }
            else
            {
                m_pass_state.grass_far = {};
                m_pass_state.grass_interaction.valid = false;
                m_pass_state.grass_interaction.wheel_valid.fill(false);
            }
        }

        // Water fog needs the current waves and TLAS, but no G-buffer.
        // Queue it after scatter so the opaque pass only waits for grass.
        // The surface fence covers ocean wake writes and prior graphics.
        const bool fog_after_scatter = water_visible && ocean_prepared_async && !secondary_render_root_active &&
            !IsRestirActive() && !IsStereoView() && !exposure.history_reset && surface.timeline &&
            RHI_Device::CanOverlapCompute();
        RHI_Work ocean_fog;
        if (fog_after_scatter)
        {
            RHI_CommandList* commands = RHI_Device::GetQueue(RHI_Queue_Type::Compute)->NextCommandList();
            commands->Begin();
            RHI_Device::Bind(commands);
            Pass_Ocean();
            Pass_Fog(0);
            commands->Submit(nullptr, false, nullptr, surface.timeline.get(), surface.value);
            ocean_fog = commands->GetWork();
            m_ocean_async_in_flight = true;
        }

        RHI_Device::Bind(RHI_Frame_List::Graphics);

        if (has_early_camera)
        {
            submit_sky();

            // restir's history targets are render targets only, a compute list can't clear them on d3d12
            if (!m_pass_state.restir.reservoirs_initialized && cvar_restir_pt.GetValueAs<bool>() && !secondary_render_root_active)
            {
                if (RHI_Texture* normal_previous = GetRenderTarget(Renderer_RenderTarget::gbuffer_normal_previous))
                {
                    RHI_CommandList::ClearTexture(normal_previous, Color::standard_black);
                }
                if (RHI_Texture* velocity_previous = GetRenderTarget(Renderer_RenderTarget::gbuffer_velocity_previous))
                {
                    RHI_CommandList::ClearTexture(velocity_previous, Color::standard_black);
                }
            }

            Pass_GraphicsPhase1_Geometry(fog_prepared_async, fog_prepared_async && has_gpu_scatter);
            if (!secondary_render_root_active)
            {
                m_pass_state.water_visibility_written &= ~(1u << water_vis_slot);
                if (Pass_Water_Visibility())
                    m_pass_state.water_visibility_written |= (1u << water_vis_slot);
            }
            if (IsRestirActive() && m_transparents_present)
                Pass_GBuffer(true);

            // Both graphics and ComputeB read these surfaces after phase 1.
            // Transition on the producer so neither reader relies on the other
            // queue having executed its first SRV bind.
            for (Renderer_RenderTarget target : { Renderer_RenderTarget::gbuffer_color, Renderer_RenderTarget::gbuffer_normal,
                Renderer_RenderTarget::gbuffer_material, Renderer_RenderTarget::gbuffer_velocity, Renderer_RenderTarget::gbuffer_emissive,
                Renderer_RenderTarget::gbuffer_depth })
                RHI_CommandList::PrepareTextureForCompute(GetRenderTarget(target));

            RHI_Work phase1 = RHI_Device::Submit(RHI_Frame_List::Graphics, nullptr, false,
                nullptr, scatter_work.timeline.get(), scatter_work.value);

            // Preserve the primary surfaces for temporal reuse. The prior trace must finish reading
            // the snapshot before this frame overwrites it.
            RHI_Work gbuffer_copy;
            const bool gbuffer_history = m_pass_state.restir.gbuffer_copy_frames > 0;
            RHI_Device::Bind(RHI_Frame_List::Graphics);
            if (Pass_ReSTIR_CopyGBuffer())
            {
                gbuffer_copy = RHI_Device::Submit(RHI_Frame_List::Graphics, nullptr, false,
                    nullptr, m_cross_queue_sync.gi_timeline, m_cross_queue_sync.gi_timeline_value);
                m_cross_queue_sync.gi_timeline       = nullptr;
                m_cross_queue_sync.gi_timeline_value = 0;
            }
            const bool restir_async =
                IsRestirActive() && gbuffer_copy.timeline &&
                gbuffer_history &&
                cvar_restir_pt_async.GetValueAs<bool>() &&
                RHI_Device::IsAsyncComputeConcurrent() &&
                m_pass_state.restir.reservoirs_initialized;

            const bool xr_stereo           = IsStereoView();
            const bool early_work_recorded = !xr_stereo;
            const bool rt_gi_async         = !IsRestirActive() && IsRayTracedGiActive() && !xr_stereo && RHI_Device::IsAsyncComputeConcurrent();

            // Reflection shading and GI both update the radiance cache. Keep the
            // graphics signal between them, then overlap independent shadow rays with GI.
            const bool gi_after_reflections = rt_gi_async && !water_visible && fog_prepared_async &&
                (cvar_ray_traced_reflections.GetValue() == 1.0f);
            // With water in view the reflections wait for refraction. The
            // independent shadow rays can still run alongside opaque GI.
            const bool trace_shadows_on_graphics = RHI_Device::CanOverlapCompute() && rt_gi_async && fog_prepared_async &&
                (gi_after_reflections || water_visible);

            // Keep ComputeB from binding ocean textures while Graphics runs Pass_Ocean concurrently with it.
            const bool ocean_overlap_graphics = !secondary_render_root_active && ocean_prepared_async && water_visible && !fog_after_scatter;
            m_ocean_async_in_flight = ocean_overlap_graphics;
            RHI_Device::Bind(RHI_Frame_List::ComputeB);
            // Water defers reflections until after refraction. Start probes
            // behind the much shorter cloud pass instead of waiting for AO.
            const bool overlap_probes = trace_shadows_on_graphics && water_visible && WantsSsao() && !secondary_render_root_active;
            bool clouds_prepared_early = false;
            bool denoise_shadows = false;
            if (overlap_probes)
            {
                m_pcb_pass_cpu.eye_index = 0;
                clouds_prepared_early = Pass_Clouds_Prepare(rhi_all_mips);
            }
            else
            {
                denoise_shadows = Pass_ComputeBatchB(!restir_async, trace_shadows_on_graphics);
            }
            if (!overlap_probes && WantsSsao() && !IsRestirActive() && !xr_stereo)
                RHI_CommandList::PrepareTextureForCompute(GetRenderTarget(Renderer_RenderTarget::ssao));
            RHI_Work batch_b = RHI_Device::Submit(
                RHI_Frame_List::ComputeB,
                nullptr,
                false,
                nullptr,
                gbuffer_copy.timeline ? gbuffer_copy.timeline.get() : phase1.timeline.get(),
                gbuffer_copy.timeline ? gbuffer_copy.value : phase1.value
            );
            m_ocean_async_in_flight = false;
            RHI_SyncPrimitive* compute_b_timeline = batch_b.timeline.get();
            uint64_t compute_b_value              = batch_b.value;

            if (restir_async)
            {
                RHI_CommandList* gi_commands = RHI_Device::GetQueue(RHI_Queue_Type::Compute)->NextCommandList();
                gi_commands->Begin();
                RHI_Device::Bind(gi_commands);
                Pass_ReSTIR_WithHistory(true);
                gi_commands->Submit(nullptr, false, nullptr, gbuffer_copy.timeline.get(), gbuffer_copy.value);
                const RHI_Work gi_work = gi_commands->GetWork();
                m_cross_queue_sync.gi_timeline       = gi_work.timeline.get();
                m_cross_queue_sync.gi_timeline_value = gi_work.value;
            }

            // ReSTIR traces visibility as part of each sampled light path.
            const bool shadow_maps_required = !IsRestirActive() && (m_frame_packet.valid ? m_frame_packet.has_lights : !light_entities().empty());
            RHI_Device::Bind(RHI_Frame_List::Graphics);
            if (shadow_maps_required)
            {
                Pass_GraphicsPhase2_ShadowsAndRT();
                if (rt_gi_async && !IsRayTracedShadowsActive())
                {
                    // Aether and deferred lighting read the atlas on different queues after the graphics signal.
                    RHI_CommandList::PrepareTextureForCompute(GetRenderTarget(Renderer_RenderTarget::shadow_atlas));
                }
            }

            RHI_Work rt_gi_work;
            const bool gi_after_clouds = rt_gi_async && !gi_after_reflections;
            auto submit_gi = [&](const RHI_Work& dependency)
            {
                RHI_CommandList* commands = RHI_Device::GetQueue(RHI_Queue_Type::Compute)->NextCommandList();
                commands->Begin();
                RHI_Device::Bind(commands);
                if (overlap_probes)
                {
                    Pass_RayTracedGI([&commands]()
                    {
                        // Ordered behind the cloud pass on the same queue.
                        commands->Submit(nullptr, false);
                        commands = RHI_Device::GetQueue(RHI_Queue_Type::Compute)->NextCommandList();
                        commands->Begin();
                        RHI_Device::Bind(commands);
                    });
                }
                else
                {
                    Pass_RayTracedGI();
                }
                commands->Submit(nullptr, false, nullptr, dependency.timeline.get(), dependency.value);
                rt_gi_work = commands->GetWork();
                RHI_Device::Bind(RHI_Frame_List::Graphics);
            };
            // The sky submission follows batch A on compute. Clouds read its
            // sky-view LUT even when no grass submission links the queues.
            const RHI_Work* cloud_dependency = &batch_a;
            if (early_work_recorded && !gi_after_reflections)
            {
                m_pcb_pass_cpu.eye_index = 0;
                if (overlap_probes)
                {
                    Pass_ScreenSpaceAmbientOcclusion();
                    Pass_ScreenSpaceShadows();
                    RHI_CommandList::PrepareTextureForCompute(GetRenderTarget(Renderer_RenderTarget::ssao));
                }
                else
                {
                    clouds_prepared_early = Pass_Clouds_Prepare(rhi_all_mips);
                }
                // ComputeB follows ocean_fog on the same queue. The first
                // graphics batch that can bind ocean resources waits here.
                if (ocean_fog.timeline)
                    cloud_dependency = &ocean_fog;
                else if (clouds_prepared_early && sky_work.timeline)
                    cloud_dependency = &sky_work;
                if (gi_after_clouds)
                {
                    // submit shadows + clouds_prepare so Pass_RayTracedGI on Async Compute starts immediately after ComputeB
                    // and overlaps Pass_Particles_Simulate + Pass_Ocean/Pass_Reflections_Trace + Pass_Fog + Pass_Light on Graphics
                    RHI_Work clouds_work = RHI_Device::Submit(
                        RHI_Frame_List::Graphics,
                        nullptr,
                        false,
                        nullptr,
                        cloud_dependency->timeline.get(),
                        cloud_dependency->value
                    );
                    submit_gi(clouds_work);
                }
                if (!secondary_render_root_active)
                {
                    Pass_Particles_Simulate();
                }
            }
            if (ocean_overlap_graphics)
            {
                Pass_Ocean();
            }

            if (!gi_after_reflections && (shadow_maps_required || early_work_recorded || ocean_overlap_graphics))
            {
                RHI_Device::Submit(
                    RHI_Frame_List::Graphics,
                    nullptr,
                    false,
                    nullptr,
                    gi_after_clouds ? nullptr : cloud_dependency->timeline.get(),
                    gi_after_clouds ? 0 : cloud_dependency->value
                );
                RHI_Device::Bind(RHI_Frame_List::Graphics);
            }

            // Graphics waits for the sky before sampling it in fog or reflections.
            if (gi_after_reflections)
                m_pcb_pass_cpu.eye_index = 0;
            bool reflections_shaded_early = false;
            bool overlap_post_sky         = false;
            if (fog_prepared_async && !fog_with_sky && !fog_after_scatter)
            {
                Pass_Fog(0);
                overlap_post_sky = true;
            }
            if (!IsRestirActive() && early_work_recorded && !water_visible && RHI_Device::Caps().ray_tracing)
            {
                Pass_Reflections_Trace(rhi_all_mips);
                if (fog_prepared_async && !gi_after_clouds)
                {
                    Pass_Reflections_Shade(rhi_all_mips);
                    reflections_shaded_early = true;
                }
                overlap_post_sky = true;
            }
            RHI_Work post_sky_work;
            if (overlap_post_sky || sky_work.timeline)
            {
                const RHI_Work& dependency = gi_after_reflections && !sky_work.timeline ? batch_a : sky_work;
                post_sky_work = RHI_Device::Submit(RHI_Frame_List::Graphics, nullptr, false, nullptr, dependency.timeline.get(), dependency.value);
                RHI_Device::Bind(RHI_Frame_List::Graphics);
                if (gi_after_reflections)
                {
                    // Only reflection shading needs to finish writing the cache before GI.
                    // Clouds and particles can overlap GI and still precede direct lighting.
                    submit_gi(post_sky_work);
                    clouds_prepared_early = Pass_Clouds_Prepare(rhi_all_mips);
                    if (!secondary_render_root_active)
                        Pass_Particles_Simulate();
                }
            }

            if (restir_async)
            {
                compute_b_timeline = m_cross_queue_sync.gi_timeline;
                compute_b_value    = m_cross_queue_sync.gi_timeline_value;
            }
            m_cross_queue_sync.pending_compute_timeline       = compute_b_timeline;
            m_cross_queue_sync.pending_compute_timeline_value = compute_b_value;
            RHI_Device::SetFrameWait(compute_b_timeline, compute_b_value);
            m_ocean_async_in_flight = false;

            // This batch waits for ComputeB. GI does not sample the shadow mask,
            // so it can run concurrently with SIGMA and the lighting passes.
            if (trace_shadows_on_graphics)
                denoise_shadows = Pass_RayTracedShadows();
            if (denoise_shadows)
                Pass_Denoise_RayTracedShadows();

            const uint32_t eye_count = xr_stereo ? Xr::eye_count : 1;
            for (uint32_t eye = 0; eye < eye_count; eye++)
            {
                const uint32_t eye_layer = xr_stereo ? eye : rhi_all_mips;
                m_pcb_pass_cpu.eye_index = xr_stereo ? eye : 0;
                if (!fog_prepared_async)
                    Pass_Fog(eye);
                ProduceFrame_PerEye(
                    eye,
                    eye_layer,
                    early_work_recorded,
                    clouds_prepared_early,
                    reflections_shaded_early,
                    water_visible,
                    rt_gi_async,
                    compute_b_timeline,
                    compute_b_value,
                    rt_gi_async ? rt_gi_work.timeline.get() : nullptr,
                    rt_gi_async ? rt_gi_work.value : 0
                );
            }

            if (xr_stereo)
            {
                Pass_ScreenshotXr();
                Pass_XrMirror();
            }

            if (auto_exposure_enabled)
            {
                RHI_CommandList::Blit(
                    GetRenderTarget(Renderer_RenderTarget::auto_exposure),
                    tex_exposure_previous,
                    false
                );
                // Next frame both queues read the exposure. Finish the copy's
                // layout transition here, before either reader can bind it.
                RHI_CommandList::PrepareTextureForCompute(tex_exposure_previous);
            }

            m_pcb_pass_cpu.eye_index = 0;
        }
        else
        {
            submit_sky();
            if (RHI_Device::IsRecording(RHI_Frame_List::ComputeB))
            {
                RHI_Device::Submit(RHI_Frame_List::ComputeB, nullptr, false);
            }
            RHI_Device::Bind(RHI_Frame_List::Graphics);
            RHI_CommandList::ClearTexture(rt_output, Color::standard_black);

            // a scene capture needs a camera, kept pending it would block every later request and grab the first frame of the next world
            if (!secondary_render_root_active)
            {
                lock_guard<mutex> lock(screenshot_mutex);
                if (screenshot.pending && !screenshot.ui)
                {
                    SP_LOG_WARNING("Screenshot dropped, there is no camera to render");
                    screenshot = {};
                    screenshot_save_failures++;
                }
            }
        }

        RHI_Device::Bind(RHI_Frame_List::Graphics);
        if (!secondary_render_root_active)
        {
            const uint32_t debug_view = static_cast<uint32_t>(cvar_debug_view.GetValue());
            if (debug_view > 0 && debug_view <= static_cast<uint32_t>(Renderer_RenderTarget::max))
            {
                RHI_Texture* debug_target = GetRenderTarget(static_cast<Renderer_RenderTarget>(debug_view - 1));
                if (debug_target && debug_target != rt_output && debug_target->GetType() == RHI_Texture_Type::Type2D && !debug_target->IsDepthStencilFormat())
                {
                    RHI_CommandList::Blit(debug_target, rt_output, false);
                }
            }

            Pass_Text(rt_output, true, state().clean_view);
        }

        if (!secondary_render_root_active)
        {
            Pass_ReSTIR_SwapGBufferHistory();
            m_frame_packet.scene_recorded = true;
        }
    }
}

namespace spartan::Renderer
{
    ViewState& view() { return *active_view; }
    Camera* GetViewCamera() { return active_view == &preview_view ? preview_view.camera : World::GetCamera(); }
    bool IsViewWireframe()
    {
        return active_view == &preview_view ? secondary_view_mode_active == Renderer_SecondaryViewMode::Wireframe : cvar_wireframe.GetValueAs<bool>();
    }
    const vector<Entity*>& GetViewLightEntities()
    {
        return light_entities();
    }

    bool IsStereoView()
    {
        return Xr::IsSessionRunning() && Xr::GetStereoMode() && !secondary_render_root_active;
    }
}
