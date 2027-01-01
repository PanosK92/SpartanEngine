/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =============================
#include "pch.h"
#include "geometry_buffer.h"
#include "window.h"
#include "../renderer_internal.h"
#include "../materials/material.h"
#include "../../geometry/mesh.h"
#include "../../geometry/geometry_generation.h"
#include "../../world/components/light.h"
#include "../../world/environment/particle_wake.h"
#include "../materials/surface_water.h"
#include "../../resource/resource_cache.h"
#include "../../resource/import/image_importer.h"
#include "../../display/display.h"
#include "../../rhi/texture.h"
#include "../../rhi/shader.h"
#include "../../rhi/sampler.h"
#include "../../rhi/buffer.h"
#include "../../rhi/device.h"
#include "../../rhi/sync_primitive.h"
#include "../../profiling/profiler.h"
#include "../../xr/xr.h"
#include "../../core/thread_pool.h"
#include "../../core/engine.h"
#include "../../core/timer.h"
#include <fstream>
#include "../../rhi/vendor_technology.h"
//========================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        template<typename E, typename A>
        auto& at(A& arr, E e) { return arr[static_cast<size_t>(e)]; }

        // renderer resources, the primary set also holds the world targets every view samples, the
        // secondary set only fills the per view slots and is sized to the secondary view
        using render_target_set = array<shared_ptr<RHI_Texture>, static_cast<uint32_t>(Renderer_RenderTarget::max)>;
        render_target_set render_targets;
        render_target_set secondary_render_targets;
        render_target_set* view_render_targets = &render_targets;
        uint64_t secondary_render_targets_signature = 0;

        // shared by every view, they hold the sky, the weather and the water of the one world
        bool is_world_render_target(const Renderer_RenderTarget type)
        {
            switch (type)
            {
                case Renderer_RenderTarget::lut_brdf_specular:
                case Renderer_RenderTarget::lut_atmosphere_transmittance:
                case Renderer_RenderTarget::lut_atmosphere_multiscatter:
                case Renderer_RenderTarget::lut_sky_view:
                case Renderer_RenderTarget::cloud_noise:
                case Renderer_RenderTarget::cloud_shadow:
                case Renderer_RenderTarget::blur:
                case Renderer_RenderTarget::cloud_environment:
                case Renderer_RenderTarget::cloud_environment_staging:
                case Renderer_RenderTarget::skysphere:
                case Renderer_RenderTarget::sky_sh:
                case Renderer_RenderTarget::screenshot_sdr:
                case Renderer_RenderTarget::screenshot_sdr_2:
                case Renderer_RenderTarget::wind_field:
                case Renderer_RenderTarget::car_rain_surface:
                case Renderer_RenderTarget::car_rain_micro:
                case Renderer_RenderTarget::car_rain_ids:
                case Renderer_RenderTarget::car_dirt_color:
                case Renderer_RenderTarget::car_dirt_state:
                case Renderer_RenderTarget::car_dirt_wear:
                case Renderer_RenderTarget::ocean_spectrum:
                case Renderer_RenderTarget::ocean_fft_a:
                case Renderer_RenderTarget::ocean_fft_b:
                case Renderer_RenderTarget::ocean_displacement:
                case Renderer_RenderTarget::ocean_displacement_previous:
                case Renderer_RenderTarget::ocean_normal:
                case Renderer_RenderTarget::frame_output_stereo:
                    return true;
                default:
                    return false;
            }
        }

        render_target_set& view_targets()
        {
            return *view_render_targets;
        }

        bool is_secondary_target_set()
        {
            return view_render_targets == &secondary_render_targets;
        }
        array<shared_ptr<RHI_Shader>,  static_cast<uint32_t>(Renderer_Shader::max)>       shaders;
        array<shared_ptr<RHI_Sampler>, static_cast<uint32_t>(Renderer_Sampler::Max)>      samplers;
        array<shared_ptr<RHI_Buffer>,  static_cast<uint32_t>(Renderer_Buffer::Max)>       buffers;

        void create_draw_buffers(const uint32_t frame_slots)
        {
            // Both tables are read-only SRVs partitioned by retired frame slot.
            // Use the same directly writable VRAM as indirect draws when available.
            const auto type = RHI_Device::Caps().gpu_upload_heap ? RHI_Buffer_Type::Instance : RHI_Buffer_Type::Storage;
            at(buffers, Renderer_Buffer::DrawData) = make_shared<RHI_Buffer>(
                type, sizeof(Sb_DrawData), renderer_max_draw_calls * frame_slots, nullptr, true, "draw_data");
            // ImGui reads its projection here before the first scene upload.
            RHI_Device::UpdateBindlessDrawData(at(buffers, Renderer_Buffer::DrawData).get());
            at(buffers, Renderer_Buffer::AABBs) = make_shared<RHI_Buffer>(
                type, sizeof(Sb_Aabb), renderer_max_aabbs * frame_slots, nullptr, true, "aabbs");
        }

        // asset resources
        array<shared_ptr<RHI_Texture>, static_cast<uint32_t>(Renderer_StandardTexture::Max)> standard_textures;
        array<shared_ptr<Mesh>, static_cast<uint32_t>(MeshType::Max)>                        standard_meshes;
        array<shared_ptr<Font>, static_cast<uint32_t>(Renderer_Font::Max)>                   fonts;
        shared_ptr<Material>                                                                 standard_material;

        // Four 16-byte reservoir textures across current, previous and spatial slots.
        const uint32_t restir_reservoir_slot_count = restir_reservoir_textures * 3;

        // visit every restir reservoir slot offset by index, fn signature is void(uint32_t i, Renderer_RenderTarget rt)
        template<typename F>
        void for_restir_reservoir_slot(F fn)
        {
            for (uint32_t i = 0; i < restir_reservoir_slot_count; i++)
                fn(i, static_cast<Renderer_RenderTarget>(static_cast<uint32_t>(Renderer_RenderTarget::restir_reservoir0) + i));
        }
    }

    void Renderer::CreateFrameResources(uint32_t i)
    {
        FrameResource& fr = m_frame_resources[i];
        // Start small. Unused preview slots allocate nothing; active slots grow before their first write.
        constexpr uint32_t indirect_draw_capacity = 1024;
        static_assert(renderer_max_indirect_draws <= 0x80000000u, "meshlet draw indices reserve the high bit for wind caching");
        constexpr uint32_t cull_task_capacity = 1024;
        fr.indirect_draw_args = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_IndirectDrawArgs)),
            4, nullptr, true,
            (string("indirect_draw_args_") + to_string(i)).c_str()
        );

        fr.cpu_indirect_draw_args = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_IndirectDrawArgs)),
            renderer_max_cpu_indirect_draws, nullptr, true,
            (string("cpu_indirect_draw_args_") + to_string(i)).c_str()
        );

        // Draw records and instance tasks are shader inputs only. Mapped
        // instance buffers avoid a staging copy for both streams.
        fr.indirect_draw_data = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Instance, static_cast<uint32_t>(sizeof(Sb_DrawData)),
            indirect_draw_capacity, nullptr, true,
            (string("indirect_draw_data_") + to_string(i)).c_str()
        );

        // slot 0 for vs triangle cull, slots 0 and 1 for mesh path (opaque, alpha), slots 2 and 3 their late ranges,
        // slots 4 to 7 the grids mesh draws read, slots 8 to 11 the batched impostor counts and grids
        fr.triangle_dispatch_args = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_IndirectDispatchArgs)),
            TRIANGLE_DISPATCH_ARGS_COUNT, nullptr, true,
            (string("triangle_dispatch_args_") + to_string(i)).c_str()
        );

        fr.cull_tasks = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Instance, static_cast<uint32_t>(sizeof(Sb_CullTask)),
            cull_task_capacity, nullptr, true,
            (string("cull_tasks_") + to_string(i)).c_str()
        );

        // single-slot indirect dispatch args for the meshlet cull pass, group_count_x is bumped atomically by the instance cull
        fr.instance_dispatch_args = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_IndirectDispatchArgs)),
            1, nullptr, true,
            (string("instance_dispatch_args_") + to_string(i)).c_str()
        );
    }

    void Renderer::EnsureCullingBufferCapacity(uint32_t draws, uint64_t instances, uint64_t meshlets, uint64_t impostors)
    {
        FrameResource& frame = m_frame_resources[m_frame_resource_index];
        const bool reduced = cvar_debug_renderdoc.GetValue() || m_frame_resource_index >= renderer_draw_data_buffer_count;
        const uint32_t max_instances = reduced ? 2 * 1024 * 1024 : renderer_max_instance_cull_entries;
        const uint32_t max_meshlets = reduced ? 1024 * 1024 : renderer_max_meshlet_instances;
        // Dense scatter can double the draw list when the first nearby clusters
        // refine. Reserve that headroom before driving reaches those clusters,
        // avoiding four consecutive mapped buffer allocations on the render path.
        if (!reduced && instances >= renderer_max_instance_cull_entries / 2u)
            draws = max(draws, 32u * 1024u);
        // Creating one takes about twenty milliseconds, so a worker prepares the next size while the current one still fits.
        auto create = [index = m_frame_resource_index](uint32_t capacity)
        {
            return make_shared<RHI_Buffer>(RHI_Buffer_Type::Instance, sizeof(Sb_DrawData), capacity,
                nullptr, true, (string("indirect_draw_data_") + to_string(index)).c_str());
        };
        auto adopt = [&](shared_ptr<RHI_Buffer> buffer)
        {
            frame.indirect_draw_data = move(buffer);
            BindFrameResource(m_frame_resource_index);
        };
        if (frame.indirect_draw_data_next.valid() && (draws > frame.indirect_draw_data->GetElementCount() ||
            frame.indirect_draw_data_next.wait_for(chrono::seconds(0)) == future_status::ready))
        {
            adopt(frame.indirect_draw_data_next.get());
            frame.indirect_draw_data_next = {};
        }
        const uint32_t current = frame.indirect_draw_data->GetElementCount();
        if (draws > current)
        {
            uint32_t capacity = current;
            while (capacity < draws) capacity *= 2;
            adopt(create(capacity));
        }
        else if (!reduced && !frame.indirect_draw_data_next.valid() && draws > current / 4 * 3 && current < renderer_max_indirect_draws)
        {
            auto task = make_shared<packaged_task<shared_ptr<RHI_Buffer>()>>([create, capacity = min(current + current / 2, renderer_max_indirect_draws)]() { return create(capacity); });
            frame.indirect_draw_data_next = task->get_future().share();
            ThreadPool::AddTask([task]() { (*task)(); });
        }

        // Both culls, visibility, material resolve and the debug draw run on the graphics queue.
        // Each view submits these reads before the next view's early cull overwrites the lists.
        // Async scatter and lighting never access them, so only the CPU uploads and readbacks rotate.
        const uint32_t survivors = static_cast<uint32_t>(min<uint64_t>(instances, max_instances));
        const uint32_t proxies = static_cast<uint32_t>(min<uint64_t>(impostors, max_instances));
        const uint32_t per_region = static_cast<uint32_t>(min<uint64_t>({ meshlets, max_meshlets, state().meshlet_region_capacity }));
        const uint32_t wind = static_cast<uint32_t>(min<uint64_t>(instances, TREE_WIND_CACHE_CAPACITY));
        EnsureBufferCapacity(Renderer_Buffer::SurvivingInstances, sizeof(Sb_SurvivingInstance), survivors, "surviving_instances");
        EnsureBufferCapacity(Renderer_Buffer::ImpostorInstances, sizeof(Sb_SurvivingInstance), proxies, "impostor_instances");
        EnsureBufferCapacity(Renderer_Buffer::MeshletInstances, sizeof(Sb_MeshletInstance), 2u * max(1024u, per_region), "meshlet_instances");
        EnsureBufferCapacity(Renderer_Buffer::TreeWindCache, sizeof(Sb_CachedTreeWind), wind, "tree_wind_cache");
    }

    RHI_Buffer* Renderer::ResizeGeometryInfoBuffer(const uint32_t capacity)
    {
        // Keep the mapped upload path used by both full and incremental updates.
        // The RHI retires the previous allocation after its GPU users finish.
        auto& buffer = at(buffers, Renderer_Buffer::GeometryInfo);
        buffer = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, sizeof(Sb_GeometryInfo), capacity, nullptr, true, "geometry_info");
        return buffer.get();
    }

    void Renderer::CreateBuffers()
    {
        // per frame in flight, one frame constant slot per view plus the primary's restore after a secondary view
        uint32_t element_count = renderer_frame_resource_count + renderer_draw_data_buffer_count;

        // initialization values
        uint32_t spd_counter_value = 0;
        array<Instance, renderer_max_instance_count> identity;
        identity.fill(Instance::GetIdentity());

        // materials and lights are written by commands in the frame's own stream, not through a mapping, so every
        // view reads the values it uploaded even while an earlier view or frame that uploaded others is in flight
        at(buffers, Renderer_Buffer::ConstantFrame)      = make_shared<RHI_Buffer>(RHI_Buffer_Type::Constant, sizeof(Cb_Frame),                           element_count,                          nullptr,            true, "frame");
        at(buffers, Renderer_Buffer::SpdCounter)         = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage,  static_cast<uint32_t>(sizeof(uint32_t)),    1,                                      &spd_counter_value, true, "spd_counter");
        at(buffers, Renderer_Buffer::SpdCounterCompute)  = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage,  static_cast<uint32_t>(sizeof(uint32_t)),    1,                                      &spd_counter_value, true, "spd_counter_compute");
        at(buffers, Renderer_Buffer::MaterialParameters) = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage,  static_cast<uint32_t>(sizeof(Sb_Material)), rhi_max_array_size,                     nullptr,            false, "materials");
        static_assert(rhi_max_array_size == CLUSTER_LIGHT_CAPACITY);
        at(buffers, Renderer_Buffer::LightParameters)    = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage,  static_cast<uint32_t>(sizeof(Sb_Light)),    rhi_max_array_size,                     nullptr,            false, "lights");
        at(buffers, Renderer_Buffer::DummyInstance)      = make_shared<RHI_Buffer>(RHI_Buffer_Type::Instance, sizeof(Instance),                           static_cast<uint32_t>(identity.size()), &identity,          true, "dummy_instance_buffer");
        // one record per tlas instance, scattered foliage enters per instance so this outgrows the entity count
        ResizeGeometryInfoBuffer(geometry_info_capacity);

        // one buffer for every frame, each writes its own offset region so the bindless descriptors never change under in-flight commands
        at(buffers, Renderer_Buffer::Decals) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(DecalParameters)),
            renderer_max_decals * renderer_frame_resource_count, nullptr, true, "decals");
        at(buffers, Renderer_Buffer::RainOcclusion) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(float)),
            RAIN_OCCLUSION_RESOLUTION * RAIN_OCCLUSION_RESOLUTION * renderer_frame_resource_count, nullptr, true, "rain_occlusion");
        static_assert(SurfaceWater::drops_max == CAR_RAIN_CAPACITY);
        at(buffers, Renderer_Buffer::CarRainDrops) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, 8 * sizeof(float), SurfaceWater::drops_max, nullptr, false, "car_rain_drops");
        at(buffers, Renderer_Buffer::CarDirtCommands) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, sizeof(SurfaceDirtCommand), SurfaceWater::dirt_commands_max * renderer_frame_resource_count,
            nullptr, true, "car_dirt_commands");
        static_assert(renderer_draw_data_buffer_count <= 4); // DrawData.flags bits 30-31
        at(buffers, Renderer_Buffer::CarDirtEntries) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, sizeof(Vector4), SurfaceWater::dirt_entries_max * renderer_draw_data_buffer_count,
            nullptr, true, "car_dirt_entries");
        at(buffers, Renderer_Buffer::LensDrops) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(LensDrop)), LENS_DROPS_MAX * 2, nullptr, false, "lens_drops");
        {
            vector<uint32_t> lens_state(LENS_STATE_SIZE, 0);
            at(buffers, Renderer_Buffer::LensState) = make_shared<RHI_Buffer>(
                RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)), LENS_STATE_SIZE, nullptr, false, "lens_state");
            at(buffers, Renderer_Buffer::LensState)->UploadSubRegion(lens_state.data(), 0, lens_state.size() * sizeof(uint32_t));
        }
        // The preview ring is added on first use.
        create_draw_buffers(renderer_draw_data_buffer_count);

        BindFrameResource(0);

        // The vertex-pulling fallback grows this on first use. Keep a valid binding for empty views.
        at(buffers, Renderer_Buffer::VisibleTriangles) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, sizeof(uint32_t), 2, nullptr, false, "visible_triangles");

        // where the early cull survivors end, only the gpu writes and reads it, between the two cull phases
        at(buffers, Renderer_Buffer::CullPhase) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            CULL_PHASE_COUNT, nullptr, false, "cull_phase"
        );

        // visibility buffer tile classification: 3 indirect dispatch args (opaque, alpha, impostor) + compacted tile coords
        at(buffers, Renderer_Buffer::VisibilityTileArgs) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_IndirectDispatchArgs)),
            VIS_CATEGORY_COUNT, nullptr, false, "visibility_tile_args"
        );
        at(buffers, Renderer_Buffer::VisibilityTiles) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            VIS_CATEGORY_COUNT * 65536, nullptr, false, "visibility_tiles"
        );

        // light tile classification: standard and special indirect dispatch args + compacted tile coords
        at(buffers, Renderer_Buffer::LightTileArgs) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_IndirectDispatchArgs)),
            2, nullptr, false, "light_tile_args"
        );
        at(buffers, Renderer_Buffer::LightTiles) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            2 * 65536, nullptr, false, "light_tiles"
        );

        // grid holds (first_index, count) per cluster, one grid serves both vr eyes since they diverge by well under a tile
        at(buffers, Renderer_Buffer::ClusterLightGrid) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t) * 2),
            CLUSTER_COUNT_TOTAL, nullptr, false, "cluster_light_grid"
        );
        at(buffers, Renderer_Buffer::ClusterLightIndices) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            CLUSTER_COUNT_TOTAL * CLUSTER_MAX_LIGHTS, nullptr, false, "cluster_light_indices"
        );

        // one overflow counter bumped when a cluster exceeds CLUSTER_MAX_LIGHTS, host visible for editor telemetry
        at(buffers, Renderer_Buffer::ClusterStats) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            1, nullptr, true, "cluster_stats"
        );

        // volumetric light index list, compact list of light slot indices with the volumetric flag set
        // built each frame on the cpu in UpdateLights, scanned per pixel by the volumetric fog loop
        at(buffers, Renderer_Buffer::VolumetricLightIndices) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            rhi_max_array_size, nullptr, false, "volumetric_light_indices"
        );

        const uint32_t unknown_wave_bounds[renderer_ocean_max_cascades] = { 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u };
        at(buffers, Renderer_Buffer::OceanWaveBounds) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, sizeof(uint32_t), renderer_ocean_max_cascades,
            nullptr, false, "ocean_wave_bounds");
        at(buffers, Renderer_Buffer::OceanWaveBounds)->UploadSubRegion(unknown_wave_bounds, 0, sizeof(unknown_wave_bounds));

        // gpu displacement cache for buoyancy
        at(buffers, Renderer_Buffer::OceanHeights) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage,
            static_cast<uint32_t>(sizeof(Vector4)),
            renderer_ocean_heights_resolution *
            renderer_ocean_heights_resolution *
            renderer_ocean_max_cascades,
            nullptr,
            false,
            "ocean_heights"
        );
        // zero before the first gpu write
        {
            RHI_Buffer* ocean_heights = at(buffers, Renderer_Buffer::OceanHeights).get();
            if (void* mapped = ocean_heights->GetMappedData())
            {
                memset(mapped, 0, ocean_heights->GetObjectSize());
            }
            else
            {
                vector<uint8_t> zeros(ocean_heights->GetObjectSize(), 0);
                ocean_heights->UploadSubRegion(zeros.data(), 0, zeros.size());
            }
        }
        static_assert(
            renderer_draw_data_buffer_count == 4
        );
        for (
            uint32_t i = 0;
            i < renderer_draw_data_buffer_count;
            i++
        )
        {
            Renderer_Buffer type = static_cast<Renderer_Buffer>(
                static_cast<uint32_t>(
                    Renderer_Buffer::OceanHeightsReadback0
                ) +
                i
            );
            at(buffers, type) = make_shared<RHI_Buffer>(
                RHI_Buffer_Type::Readback,
                static_cast<uint32_t>(sizeof(Vector4)),
                renderer_ocean_heights_resolution *
                renderer_ocean_heights_resolution *
                renderer_ocean_max_cascades,
                nullptr,
                true,
                "ocean_heights_readback"
            );
            if (void* mapped = at(buffers, type)->GetMappedData())
            {
                memset(
                    mapped,
                    0,
                    at(buffers, type)->GetObjectSize()
                );
            }
        }

        // conservative hi-z ocean & non-ocean water visibility flag + AABB list + frame-rotated readback
        {
            at(buffers, Renderer_Buffer::WaterVisibility) = make_shared<RHI_Buffer>(
                RHI_Buffer_Type::Storage,
                static_cast<uint32_t>(sizeof(uint32_t)),
                1,
                nullptr,
                false,
                "water_visibility"
            );
            at(buffers, Renderer_Buffer::WaterVisibilityBoxes) = make_shared<RHI_Buffer>(
                RHI_Buffer_Type::Storage,
                static_cast<uint32_t>(sizeof(Vector4)),
                2 * renderer_max_water_visibility_boxes,
                nullptr,
                false,
                "water_visibility_boxes"
            );
            for (uint32_t i = 0; i < renderer_draw_data_buffer_count; i++)
            {
                Renderer_Buffer type = static_cast<Renderer_Buffer>(static_cast<uint32_t>(Renderer_Buffer::WaterVisibilityReadback0) + i);
                at(buffers, type) = make_shared<RHI_Buffer>(
                    RHI_Buffer_Type::Readback,
                    static_cast<uint32_t>(sizeof(uint32_t)),
                    1,
                    nullptr,
                    true,
                    "water_visibility_readback"
                );
                if (void* mapped = at(buffers, type)->GetMappedData())
                {
                    *static_cast<uint32_t*>(mapped) = 1u;
                }
            }
        }

        // particle buffers
        const uint32_t particle_max = 200000;
        const uint32_t particle_counter_max = 256;
        uint32_t particle_counter_init[particle_counter_max] = {};
        // Simulation, emission and rendering own these buffers on the GPU.
        // Initialize dead slots explicitly, then keep all reads and atomics in device memory.
        at(buffers, Renderer_Buffer::ParticleBufferA) = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_Particle)),       particle_max, nullptr, false, "particle_buffer_a");
        at(buffers, Renderer_Buffer::ParticleCounter) = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)), particle_counter_max, nullptr, false, "particle_counter");
        vector<Sb_Particle> particles_initial(particle_max);
        at(buffers, Renderer_Buffer::ParticleBufferA)->UploadSubRegion(particles_initial.data(), 0, particles_initial.size() * sizeof(Sb_Particle));
        at(buffers, Renderer_Buffer::ParticleCounter)->UploadSubRegion(particle_counter_init, 0, sizeof(particle_counter_init));
        const uint32_t particle_emitter_max = 256; // upper bound on simultaneously rendered emitters
        at(buffers, Renderer_Buffer::ParticleEmitter) = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_EmitterParams)),  particle_emitter_max, nullptr,           true, "particle_emitter");
        at(buffers, Renderer_Buffer::ParticleWake)    = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_ParticleWake)),   particle_wake::capacity, nullptr,      true, "particle_wake");
        const uint32_t particle_volume_voxel_count = renderer_particle_volume_width * renderer_particle_volume_height * renderer_particle_volume_depth;
        // The resolve appends a near/far interval per column for skipping empty space at full resolution.
        const uint32_t particle_volume_bounds = 2 * renderer_particle_volume_width * renderer_particle_volume_height;
        at(buffers, Renderer_Buffer::ParticleVolumeDensity) = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)), particle_volume_voxel_count + particle_volume_bounds, nullptr, false, "particle_volume_density");
        // four channels (r, g, b, age) so colored dirt dust, dark brake soot, and white tire smoke coexist with per-parcel noise phase
        at(buffers, Renderer_Buffer::ParticleVolumeColor)   = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)), particle_volume_voxel_count * 4, nullptr, false, "particle_volume_color");

        // one pool shared by every gpu scatter slot, each slot and lod owns a contiguous range of it
        // GrassInstance keeps full float xyz, the shared packed format quantizes distant positions onto a visible lattice
        at(buffers, Renderer_Buffer::GrassInstances) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Instance, static_cast<uint32_t>(sizeof(Sb_GrassInstance)),
            renderer_max_gpu_scatter_instances, nullptr, false, "grass_instances"
        );
        at(buffers, Renderer_Buffer::GrassLodParameters) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, sizeof(Vector4), renderer_gpu_scatter_parameter_count, nullptr, false, "grass_lod_parameters"
        );
        at(buffers, Renderer_Buffer::GrassCount) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            renderer_max_gpu_scatter_args, nullptr, false, "grass_count"
        );
        at(buffers, Renderer_Buffer::GrassIndirectArgs) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_IndirectDrawArgs)),
            renderer_max_gpu_scatter_args, nullptr, false, "grass_indirect_args"
        );
        // the mesh shader grass draws, one entry per draw list like grass_indirect_args, then the mid distance blade of every
        // draw list after them, see grass_mesh_layout.hlsl
        at(buffers, Renderer_Buffer::GrassMeshGeometry) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t) * 4),
            renderer_max_gpu_scatter_args * 2, nullptr, false, "grass_mesh_geometry"
        );
        at(buffers, Renderer_Buffer::GrassMeshArgs) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t) * 4),
            renderer_max_gpu_scatter_args, nullptr, false, "grass_mesh_args"
        );
        at(buffers, Renderer_Buffer::GrassPrepareArgs) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t) * 4),
            renderer_max_gpu_scatter_args, nullptr, false, "grass_prepare_args"
        );
        // four uint4 per blade, blades past the capacity compute their state in the mesh shader
        at(buffers, Renderer_Buffer::GrassBladeState) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t) * 4),
            GRASS_BLADE_STATE_CAPACITY * 4, nullptr, false, "grass_blade_state"
        );
    }

    void Renderer::CreateSamplers()
    {
        auto create_sampler = [](Renderer_Sampler type, RHI_Filter filter_min, RHI_Filter filter_mag, RHI_Filter filter_mip,
            RHI_Sampler_Address_Mode address_mode, RHI_Comparison_Function comparison_func, float anisotropy, bool comparison_enabled, float mip_bias)
        {
            at(samplers, type) = make_shared<RHI_Sampler>(filter_min, filter_mag, filter_mip, address_mode, comparison_func, anisotropy, comparison_enabled, mip_bias);
        };

        // non anisotropic
        {
            static bool samplers_created = false;
            if (!samplers_created)
            {
                create_sampler(Renderer_Sampler::Compare_depth,         RHI_Filter::Linear,  RHI_Filter::Linear,  RHI_Filter::Nearest, RHI_Sampler_Address_Mode::ClampToZero, RHI_Comparison_Function::Greater, 0.0f, true,  0.0f); // reverse-z
                create_sampler(Renderer_Sampler::Point_clamp_edge,      RHI_Filter::Nearest, RHI_Filter::Nearest, RHI_Filter::Nearest, RHI_Sampler_Address_Mode::Clamp,       RHI_Comparison_Function::Never,   0.0f, false, 0.0f);
                create_sampler(Renderer_Sampler::Point_clamp_border,    RHI_Filter::Nearest, RHI_Filter::Nearest, RHI_Filter::Nearest, RHI_Sampler_Address_Mode::ClampToZero, RHI_Comparison_Function::Never,   0.0f, false, 0.0f);
                create_sampler(Renderer_Sampler::Point_wrap,            RHI_Filter::Nearest, RHI_Filter::Nearest, RHI_Filter::Nearest, RHI_Sampler_Address_Mode::Wrap,        RHI_Comparison_Function::Never,   0.0f, false, 0.0f);
                create_sampler(Renderer_Sampler::Bilinear_clamp_edge,   RHI_Filter::Linear,  RHI_Filter::Linear,  RHI_Filter::Nearest, RHI_Sampler_Address_Mode::Clamp,       RHI_Comparison_Function::Never,   0.0f, false, 0.0f);
                create_sampler(Renderer_Sampler::Bilinear_clamp_border, RHI_Filter::Linear,  RHI_Filter::Linear,  RHI_Filter::Nearest, RHI_Sampler_Address_Mode::ClampToZero, RHI_Comparison_Function::Never,   0.0f, false, 0.0f);
                create_sampler(Renderer_Sampler::Bilinear_wrap,         RHI_Filter::Linear,  RHI_Filter::Linear,  RHI_Filter::Nearest, RHI_Sampler_Address_Mode::Wrap,        RHI_Comparison_Function::Never,   0.0f, false, 0.0f);
                create_sampler(Renderer_Sampler::Trilinear_clamp,       RHI_Filter::Linear,  RHI_Filter::Linear,  RHI_Filter::Linear,  RHI_Sampler_Address_Mode::Clamp,       RHI_Comparison_Function::Never,   0.0f, false, 0.0f);

                samplers_created = true;
            }
        }

        // anisotropic (negative mip bias when upscaling to keep textures sharp)
        {
            float mip_bias_new = 0.0f;
            if (GetResolutionOutput().x > GetResolutionRender().x)
            {
                mip_bias_new = log2(GetResolutionRender().x / GetResolutionOutput().x) - 1.0f;
            }

            static float mip_bias = numeric_limits<float>::max();
            if (mip_bias_new != mip_bias)
            {
                mip_bias = mip_bias_new;
                create_sampler(Renderer_Sampler::Anisotropic_wrap, RHI_Filter::Linear, RHI_Filter::Linear, RHI_Filter::Linear, RHI_Sampler_Address_Mode::Wrap, RHI_Comparison_Function::Always, 16.0f, false, mip_bias);
            }
        }

        m_bindless_samplers_dirty = true;
    }

    namespace
    {
        bool should_use_half_res(const float cvar_value, const uint32_t height)
        {
            if (cvar_value > 0.5f)
            {
                return true;
            }
            if (cvar_value >= -0.5f)
            {
                return false;
            }
            // auto: keep 1080p/1440p at full resolution; use half resolution above 1440p (e.g. 4K -> 1080p)
            return height > 1440;
        }
    }

    static void create_restir_buffers()
    {
        // Initial allocation; larger scenes grow the pool instead of disabling emissive NEE.
        // device local, every ReSTIR vertex binary searches it, which over host memory cost
        // around 100 ms a frame once a world had tens of thousands of emissive triangles
        at(buffers, Renderer_Buffer::EmissiveTriangles) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(Sb_EmissiveTriangle)),
            restir_emissive_tri_initial_capacity, nullptr, false, "emissive_triangles"
        );

        // RestirLightTileEntry: selection/hit words, analytic coordinates, sky direction/PDF.
        at(buffers, Renderer_Buffer::RestirLightTiles) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(9 * sizeof(uint32_t)),
            128 * 1024, nullptr, false, "restir_light_tiles"
        );

        // float2 cell mass/CDF plus one float2 marginal entry per row. Zero initialization
        // keeps the uniform fallback valid while the asynchronous pipelines compile.
        vector<float> environment_cdf_zero(2 * 512 * (1024 + 1), 0.0f);
        at(buffers, Renderer_Buffer::RestirEnvironmentCdf) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(2 * sizeof(float)),
            512 * (1024 + 1), nullptr, false, "restir_environment_cdf"
        );
        at(buffers, Renderer_Buffer::RestirEnvironmentCdf)->UploadSubRegion(
            environment_cdf_zero.data(), 0, environment_cdf_zero.size() * sizeof(float));

        // three concatenated tileable pairing tables, uploaded once when the restir reservoirs initialize
        at(buffers, Renderer_Buffer::RestirPairing) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            restir_pairing_element_count, nullptr, true, "restir_pairing"
        );

        // the current tlas slot of every instance the reservoir history refers to, as many entries as the geometry
        // info table, device local, written in the compute stream by UpdateAccelerationStructures
        at(buffers, Renderer_Buffer::RestirInstanceRemap) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            rhi_max_array_size * 4, nullptr, false, "restir_instance_remap"
        );

        // the same for emissive pool indices, grows with the pool, written by BuildEmissiveTriangleNeePool
        at(buffers, Renderer_Buffer::RestirPoolRemap) = make_shared<RHI_Buffer>(
            RHI_Buffer_Type::Storage, static_cast<uint32_t>(sizeof(uint32_t)),
            restir_emissive_tri_initial_capacity, nullptr, false, "restir_pool_remap"
        );
    }

    void Renderer::UpdateOptionalRenderTargets()
    {
        uint32_t width         = static_cast<uint32_t>(GetResolutionRender().x);
        uint32_t height        = static_cast<uint32_t>(GetResolutionRender().y);
        uint32_t height_auto   = max(height, static_cast<uint32_t>(GetResolutionOutput().y));
        uint32_t flags         = RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing;

        const bool ssao_half      = should_use_half_res(cvar_ssao_half_res.GetValue(), height);
        const uint32_t ssao_width = ssao_half ? max(width / 2, 1u) : width;
        const uint32_t ssao_height = ssao_half ? max(height / 2, 1u) : height;

        // ssao
        bool need_ssao = WantsSsao();
        if (need_ssao)
        {
            if (auto& tex_ssao = at(view_targets(), Renderer_RenderTarget::ssao))
            {
                if (tex_ssao->GetWidth() != ssao_width || tex_ssao->GetHeight() != ssao_height)
                {
                    if (Renderer::view().frame.frame > 1)
                    {
                        RHI_Device::QueueWaitAll(true);
                    }
                    at(view_targets(), Renderer_RenderTarget::ssao)                = nullptr;
                    at(view_targets(), Renderer_RenderTarget::ssao_history_0)      = nullptr;
                    at(view_targets(), Renderer_RenderTarget::ssao_history_1)      = nullptr;
                    at(view_targets(), Renderer_RenderTarget::ssao_history_meta_0) = nullptr;
                    at(view_targets(), Renderer_RenderTarget::ssao_history_meta_1) = nullptr;
                    at(view_targets(), Renderer_RenderTarget::ssao_raw)            = nullptr;
                    at(view_targets(), Renderer_RenderTarget::ssao_packed)         = nullptr;
                    m_pass_state.ssao_history.Reset();
                }
            }
            if (!at(view_targets(), Renderer_RenderTarget::ssao))
            {
                at(view_targets(), Renderer_RenderTarget::ssao) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D,
                    ssao_width,
                    ssao_height,
                    1,
                    1,
                    RHI_Format::R16G16B16A16_Float,
                    flags,
                    "ssao"
                );
            }
            if (!at(view_targets(), Renderer_RenderTarget::ssao_history_0))
            {
                at(view_targets(), Renderer_RenderTarget::ssao_history_0) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D,
                    ssao_width,
                    ssao_height,
                    1,
                    1,
                    RHI_Format::R16G16B16A16_Float,
                    flags,
                    "ssao_history_0"
                );
                at(view_targets(), Renderer_RenderTarget::ssao_history_1) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D,
                    ssao_width,
                    ssao_height,
                    1,
                    1,
                    RHI_Format::R16G16B16A16_Float,
                    flags,
                    "ssao_history_1"
                );
                // view depth, accumulated frame count, second moment and variance of the history
                at(view_targets(), Renderer_RenderTarget::ssao_history_meta_0) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D,
                    ssao_width,
                    ssao_height,
                    1,
                    1,
                    RHI_Format::R16G16B16A16_Float,
                    flags,
                    "ssao_history_meta_0"
                );
                at(view_targets(), Renderer_RenderTarget::ssao_history_meta_1) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D,
                    ssao_width,
                    ssao_height,
                    1,
                    1,
                    RHI_Format::R16G16B16A16_Float,
                    flags,
                    "ssao_history_meta_1"
                );
                // this frame's cortao result before temporal accumulation
                at(view_targets(), Renderer_RenderTarget::ssao_raw) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D,
                    ssao_width,
                    ssao_height,
                    1,
                    1,
                    RHI_Format::R16G16B16A16_Float,
                    flags,
                    "ssao_raw"
                );
                m_pass_state.ssao_history.Reset();
            }
            if (!at(view_targets(), Renderer_RenderTarget::ssao_packed))
            {
                // cortao packed linear depth and normal, it samples at most 8 mips
                uint32_t mip_count = 1;
                while (mip_count < 8 && (max(ssao_width, ssao_height) >> mip_count) > 0)
                {
                    mip_count++;
                }
                at(view_targets(), Renderer_RenderTarget::ssao_packed) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D,
                    ssao_width,
                    ssao_height,
                    1,
                    mip_count,
                    RHI_Format::R32_Float,
                    flags | RHI_Texture_PerMipViews,
                    "ssao_packed"
                );
            }
        }
        else if (at(view_targets(), Renderer_RenderTarget::ssao))
        {
            at(view_targets(), Renderer_RenderTarget::ssao)           = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_history_0) = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_history_1)      = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_history_meta_0) = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_history_meta_1) = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_raw)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_packed)         = nullptr;
            m_pass_state.ssao_history.Reset();
        }
        
        const bool rt_supported        = RHI_Device::Caps().ray_tracing;
        const bool can_trace           = rt_supported && !is_secondary_target_set();
        const bool need_restir         = can_trace && !IsStereoView() && !IsPathTracingActive() && cvar_restir_pt.GetValueAs<bool>();
        const bool deferred            = can_trace && !need_restir && !IsPathTracingActive();
        const bool need_rt_reflections = deferred && cvar_ray_traced_reflections.GetValue() == 1.0f;
        const bool need_rt_gi          = deferred && !IsStereoView() && cvar_ray_traced_gi.GetValue() == 1.0f;

        // Secondary views borrow the primary view's buffers. Never change ownership here for a secondary view.
        if (can_trace)
        {
            if (need_restir && !GetBuffer(Renderer_Buffer::RestirLightTiles))
            {
                create_restir_buffers();
            }
            else if (!need_restir && GetBuffer(Renderer_Buffer::RestirLightTiles))
            {
                at(buffers, Renderer_Buffer::EmissiveTriangles).reset();
                at(buffers, Renderer_Buffer::RestirLightTiles).reset();
                at(buffers, Renderer_Buffer::RestirEnvironmentCdf).reset();
                at(buffers, Renderer_Buffer::RestirPairing).reset();
                at(buffers, Renderer_Buffer::RestirInstanceRemap).reset();
                at(buffers, Renderer_Buffer::RestirPoolRemap).reset();
                m_pass_state.restir.Reset();
                ReleaseRestirCpuResources();
                RHI_VendorTechnology::Denoise_ReleaseGi();
            }

            if (!need_rt_gi)
            {
                at(buffers, Renderer_Buffer::RtGiProbeData).reset();
                at(buffers, Renderer_Buffer::RtGiProbeDataPrev).reset();
                at(buffers, Renderer_Buffer::RtGiProbeAdaptiveGrid).reset();
            }

            // Forward glass and reflection shaders still declare the cache when tracing is off.
            // Keep a valid one-word binding until Aether or ordinary RT reflections need the grid.
            auto& cache = at(buffers, Renderer_Buffer::RadianceCache);
            const uint32_t elements = need_rt_gi || need_rt_reflections ? (1u << 19) * 6u : 1u;
            if (!cache || cache->GetElementCount() != elements)
            {
                cache = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, sizeof(uint32_t), elements, nullptr, false,
                    elements == 1 ? "empty_radiance_binding" : "radiance_cache");
                vector<uint32_t> zeros(elements, 0u);
                cache->UploadSubRegion(zeros.data(), 0, zeros.size() * sizeof(uint32_t));
            }
        }

        // screen space reflections, only for gpus without ray tracing, last frame's lit scene and the closest depth pyramid they march
        const bool need_ssr = !rt_supported && cvar_ray_traced_reflections.GetValue() == 1.0f &&
                              !is_secondary_target_set() && !IsStereoView() && !IsPathTracingActive();
        if (need_ssr && !at(view_targets(), Renderer_RenderTarget::reflections_scene))
        {
            // the march climbs six levels above the depth buffer
            at(view_targets(), Renderer_RenderTarget::reflections_depth) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, max(width / 2, 64u), max(height / 2, 64u), 1, 6, RHI_Format::R32_Float, flags | RHI_Texture_PerMipViews, "reflections_depth");
            at(view_targets(), Renderer_RenderTarget::reflections_scene) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "reflections_scene");
            m_pass_state.reflections_scene_frame = 0;
        }
        else if (!need_ssr && at(view_targets(), Renderer_RenderTarget::reflections_scene))
        {
            at(view_targets(), Renderer_RenderTarget::reflections_depth) = nullptr;
            at(view_targets(), Renderer_RenderTarget::reflections_scene) = nullptr;
            m_pass_state.reflections_scene_frame = 0;
        }

        // Both initial creation and live quality changes come through here. Only
        // replace targets that changed size so shadow history survives a reflection resize.
        using Target = Renderer_RenderTarget;
        auto& targets = view_targets();
        auto ensure = [&](Target slot, uint32_t w, uint32_t h, RHI_Format format, const char* name, uint32_t layers = 1u)
        {
            auto& texture = at(targets, slot);
            if (texture && texture->GetWidth() == w && texture->GetHeight() == h)
                return false;

            auto type = layers == 1 ? RHI_Texture_Type::Type2D : RHI_Texture_Type::Type2DArray;
            texture = make_shared<RHI_Texture>(type, w, h, layers, 1, format, flags, name);
            return true;
        };

        const bool half_axes = !is_secondary_target_set() && should_use_half_res(cvar_rt_half_res.GetValue(), height);
        const uint32_t auto_width  = half_axes ? max(width / 2, 1u) : width;
        const uint32_t auto_height = half_axes ? max(height / 2, 1u) : height;

        // Quality names refer to pixel count. Scaling each axis by sqrt(1/2)
        // preserves the aspect ratio at Half. Checkerboarding is applied later.
        auto quality_size = [](Renderer_RayTracingQuality quality, uint32_t size, uint32_t automatic)
        {
            switch (quality)
            {
                case Renderer_RayTracingQuality::Quarter: return max(size / 2, 1u);
                case Renderer_RayTracingQuality::Half:    return max(1u, static_cast<uint32_t>(roundf(size * 0.70710678f)));
                case Renderer_RayTracingQuality::Full:    return size;
                default:                                 return automatic;
            }
        };

        // Ray Reconstruction needs a ray in every pixel
        const bool every_pixel    = !is_secondary_target_set() && RHI_VendorTechnology::RayReconstruction_IsActive();
        const auto shadow_quality = every_pixel ? Renderer_RayTracingQuality::Full : is_secondary_target_set() ? Renderer_RayTracingQuality::Auto : cvar_shadow_quality.GetValueAs<Renderer_RayTracingQuality>();
        const uint32_t sw = rt_supported ? quality_size(shadow_quality, width, auto_width) : 1u;
        const uint32_t sh = rt_supported ? quality_size(shadow_quality, height, auto_height) : 1u;
        const auto rgba = RHI_Format::R16G16B16A16_Float;
        if (ensure(Target::ray_traced_shadows, sw, sh, rgba, "ray_traced_shadows"))
        {
            ensure(Target::ray_traced_shadows_local, sw, sh, rgba, "ray_traced_shadows_local", nrd_local_shadow_max);
            m_pass_state.cleared_rt_shadows = false;
        }

        const auto reflection_quality = every_pixel ? Renderer_RayTracingQuality::Full : need_rt_reflections ? cvar_reflection_quality.GetValueAs<Renderer_RayTracingQuality>() : Renderer_RayTracingQuality::Auto;
        const uint32_t rw = quality_size(reflection_quality, width, auto_width);
        const uint32_t rh = quality_size(reflection_quality, height, auto_height);
        const bool resized = ensure(Target::reflections, rw, rh, rgba, "reflections");
        if (resized)
        {
            m_pass_state.cleared_reflections    = false;
            m_pass_state.cleared_rt_reflections = false;
        }

        if (need_rt_reflections)
        {
            ensure(Target::gbuffer_reflections_position, rw, rh, RHI_Format::R32G32B32A32_Float, "gbuffer_reflections_position");
            ensure(Target::gbuffer_reflections_normal,   rw, rh, rgba, "gbuffer_reflections_normal");
            ensure(Target::gbuffer_reflections_albedo,   rw, rh, RHI_Format::R8G8B8A8_Unorm, "gbuffer_reflections_albedo");
            ensure(Target::gbuffer_reflections_emissive, rw, rh, rgba, "gbuffer_reflections_emissive");
        }
        else
        {
            at(targets, Target::gbuffer_reflections_position).reset();
            at(targets, Target::gbuffer_reflections_normal).reset();
            at(targets, Target::gbuffer_reflections_albedo).reset();
            at(targets, Target::gbuffer_reflections_emissive).reset();
        }

        if (!is_secondary_target_set())
        {
            if (resized || (!need_rt_reflections && !need_ssr))
                m_pass_state.reflection_filter = {};

            // FidelityFX also uses these three targets for reconstruction and history.
            ensure(Target::nrd_screen_viewz,      rw, rh, RHI_Format::R32_Float, "nrd_screen_viewz");
            ensure(Target::nrd_in_spec_radiance,  rw, rh, rgba, "nrd_in_spec_radiance");
            ensure(Target::nrd_out_spec_radiance, rw, rh, rgba, "nrd_out_spec_radiance");
        }

        if (can_trace && RHI_VendorTechnology::Denoise_IsSupported(Denoise_Signal::Shadows))
        {
            ensure(Target::nrd_screen_mv,               rw, rh, rgba, "nrd_screen_mv");
            ensure(Target::nrd_screen_normal_roughness, rw, rh, RHI_Format::R10G10B10A2_Unorm, "nrd_screen_normal_roughness");
            ensure(Target::nrd_in_penumbra,             sw, sh, RHI_Format::R32_Float, "nrd_in_penumbra");
            ensure(Target::nrd_out_shadow,              sw, sh, rgba, "nrd_out_shadow");
            ensure(Target::nrd_out_shadow_local,        sw, sh, rgba, "nrd_out_shadow_local");
            ensure(Target::sun_shadow_history,          sw, sh, rgba, "sun_shadow_history");

            // SIGMA finishes before reflection denoising. Share its scratch textures
            // only when the two denoisers operate at the same resolution.
            auto guide = [&](Target shadow, Target reflection, const char* name)
            {
                if (sw == rw && sh == rh)
                    at(targets, shadow) = at(targets, reflection);
                else
                    ensure(shadow, sw, sh, at(targets, reflection)->GetFormat(), name);
            };
            guide(Target::nrd_shadow_mv,               Target::nrd_screen_mv,               "nrd_shadow_mv");
            guide(Target::nrd_shadow_normal_roughness, Target::nrd_screen_normal_roughness, "nrd_shadow_normal_roughness");
            guide(Target::nrd_shadow_viewz,            Target::nrd_screen_viewz,            "nrd_shadow_viewz");
            guide(Target::nrd_shadow_translucency,     Target::nrd_in_spec_radiance,        "nrd_shadow_translucency");
        }

        // restir, allocate or free both the reservoirs and the output ring together so the feature is fully on or fully off
        float restir_scale        = cvar_restir_pt_scale.GetValue();
        static float last_restir_scale = -1.0f;
        bool restir_scale_changed = need_restir && at(view_targets(), Renderer_RenderTarget::restir_reservoir0) && (last_restir_scale != restir_scale);

        auto release_restir_resources = [&]()
        {
            for_restir_reservoir_slot([&](uint32_t, Renderer_RenderTarget rt) { at(view_targets(), rt) = nullptr; });
            at(view_targets(), Renderer_RenderTarget::restir_shift0)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_shift1)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_shift2)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_output)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_velocity_previous)       = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_specular_output)          = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_specular_nrd_in)          = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_specular_nrd_out)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_duplication)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_primary_hit)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_primary_surface)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_primary_hit_previous)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_primary_surface_previous)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_denoised)                 = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_denoised_previous)        = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_mv)                       = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_normal_roughness)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_viewz)                    = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_diff_radiance)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_out_diff_radiance)           = nullptr;
        };

        auto allocate_restir_resources = [&]()
        {
            uint32_t restir_width  = max(static_cast<uint32_t>(width * restir_scale), renderer_resolution_restir_min);
            uint32_t restir_height = max(static_cast<uint32_t>(height * restir_scale), renderer_resolution_restir_min);
            uint32_t restir_flags  = flags | RHI_Texture_ConcurrentSharing;
            at(view_targets(), Renderer_RenderTarget::gbuffer_velocity_previous) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R16G16B16A16_Float, flags | RHI_Texture_Rtv, "gbuffer_velocity_previous");
            at(view_targets(), Renderer_RenderTarget::restir_specular_output) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_specular_output");
            at(view_targets(), Renderer_RenderTarget::restir_specular_nrd_in) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R16G16B16A16_Float, restir_flags, "restir_specular_nrd_in");
            at(view_targets(), Renderer_RenderTarget::restir_specular_nrd_out) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R16G16B16A16_Float, restir_flags, "restir_specular_nrd_out");

            static const char* reservoir_names[] =
            {
                "restir_reservoir0",         "restir_reservoir1",         "restir_reservoir2",         "restir_reservoir3",
                "restir_reservoir_prev0",    "restir_reservoir_prev1",    "restir_reservoir_prev2",    "restir_reservoir_prev3",
                "restir_reservoir_spatial0", "restir_reservoir_spatial1", "restir_reservoir_spatial2", "restir_reservoir_spatial3",
            };
            for_restir_reservoir_slot([&](uint32_t i, Renderer_RenderTarget rt)
            {
                at(view_targets(), rt) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, reservoir_names[i]);
            });
            // paired spatial reuse shift results, rgb = f_dst, a = jacobian, lin 2026 3
            at(view_targets(), Renderer_RenderTarget::restir_shift0)                   = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_shift0");
            at(view_targets(), Renderer_RenderTarget::restir_shift1)                   = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_shift1");
            at(view_targets(), Renderer_RenderTarget::restir_shift2)                   = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_shift2");
            at(view_targets(), Renderer_RenderTarget::restir_output)                   = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_output");
            // Triangle identity history follows the tracing grid, independently of reservoir selection.
            at(view_targets(), Renderer_RenderTarget::restir_primary_hit) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_primary_hit");
            at(view_targets(), Renderer_RenderTarget::restir_primary_surface) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_primary_surface");
            at(view_targets(), Renderer_RenderTarget::restir_primary_hit_previous) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_primary_hit_previous");
            at(view_targets(), Renderer_RenderTarget::restir_primary_surface_previous) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_primary_surface_previous");
            // Preserve all 289 duplication counts before the nonlinear M-cap; R8_UNORM rounds the score.
            at(view_targets(), Renderer_RenderTarget::restir_duplication)              = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32_Float,          restir_flags, "restir_duplication");
            // Reconstruct lighting before remodulating full-resolution material detail.
            // Tracing, reservoirs and NRD remain at restir_scale.
            at(view_targets(), Renderer_RenderTarget::restir_denoised)                 = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_denoised");
            at(view_targets(), Renderer_RenderTarget::restir_denoised_previous)                 = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R32G32B32A32_Float, restir_flags, "restir_denoised_previous");
            at(view_targets(), Renderer_RenderTarget::nrd_in_mv)                       = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R16G16B16A16_Float, restir_flags, "nrd_in_mv");
            at(view_targets(), Renderer_RenderTarget::nrd_in_normal_roughness)         = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R10G10B10A2_Unorm, restir_flags, "nrd_in_normal_roughness");
            at(view_targets(), Renderer_RenderTarget::nrd_in_viewz)                    = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R32_Float,         restir_flags, "nrd_in_viewz");
            at(view_targets(), Renderer_RenderTarget::nrd_in_diff_radiance)            = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R16G16B16A16_Float, restir_flags, "nrd_in_diff_radiance");
            at(view_targets(), Renderer_RenderTarget::nrd_out_diff_radiance)           = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, restir_width, restir_height, 1, 1, RHI_Format::R16G16B16A16_Float, restir_flags, "nrd_out_diff_radiance");

            last_restir_scale = restir_scale;
        };

        if (restir_scale_changed)
        {
            release_restir_resources();
            allocate_restir_resources();
            m_pass_state.restir.reservoirs_initialized = false;
        }
        else if (need_restir && !at(view_targets(), Renderer_RenderTarget::restir_reservoir0))
        {
            allocate_restir_resources();
            m_pass_state.restir.reservoirs_initialized = false;
        }
        else if (!need_restir && at(view_targets(), Renderer_RenderTarget::restir_reservoir0))
        {
            release_restir_resources();
            last_restir_scale = -1.0f;
            m_pass_state.restir.reservoirs_initialized = false;
        }

        // Sync reuse needs opaque depth/normal history, unaffected by transparent
        // draws. Async tracing additionally needs copies of the other G-buffer channels.
        {
            RHI_Texture* gbuffer_color = at(view_targets(), Renderer_RenderTarget::gbuffer_color).get();
            const bool need_copies     = need_restir && gbuffer_color && gbuffer_color->GetArrayLength() == 1;
            const bool need_full_copy  = cvar_restir_pt_async.GetValueAs<bool>() && RHI_Device::IsAsyncComputeConcurrent();
            RHI_Texture* copy_normal   = at(view_targets(), Renderer_RenderTarget::restir_gbuffer_normal_0).get();
            const bool have_full_copy  = at(view_targets(), Renderer_RenderTarget::restir_gbuffer_color_0) != nullptr;
            const bool copies_stale    = copy_normal && (!need_copies || need_full_copy != have_full_copy ||
                copy_normal->GetWidth() != gbuffer_color->GetWidth() || copy_normal->GetHeight() != gbuffer_color->GetHeight());
            if (copies_stale)
            {
                for (uint32_t i = static_cast<uint32_t>(Renderer_RenderTarget::restir_gbuffer_color_0); i <= static_cast<uint32_t>(Renderer_RenderTarget::restir_gbuffer_depth_1); i++)
                {
                    at(view_targets(), static_cast<Renderer_RenderTarget>(i)) = nullptr;
                }
                m_pass_state.restir.gbuffer_copy_frames = 0;
            }
            if (need_copies && !at(view_targets(), Renderer_RenderTarget::restir_gbuffer_normal_0))
            {
                const uint32_t gbuffer_width  = gbuffer_color->GetWidth();
                const uint32_t gbuffer_height = gbuffer_color->GetHeight();
                const uint32_t gbuffer_flags  = RHI_Texture_Rtv | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing;
                const RHI_Format formats[]    = { RHI_Format::R8G8B8A8_Unorm, RHI_Format::R32G32_Uint, RHI_Format::R32_Uint, RHI_Format::R11G11B10_Float, RHI_Format::R16G16B16A16_Float, RHI_Format::D32_Float };
                static const char* names[]    =
                {
                    "restir_gbuffer_color_0", "restir_gbuffer_normal_0", "restir_gbuffer_material_0", "restir_gbuffer_emissive_0", "restir_gbuffer_velocity_0", "restir_gbuffer_depth_0",
                    "restir_gbuffer_color_1", "restir_gbuffer_normal_1", "restir_gbuffer_material_1", "restir_gbuffer_emissive_1", "restir_gbuffer_velocity_1", "restir_gbuffer_depth_1"
                };
                for (uint32_t i = 0; i < 12; i++)
                {
                    if (!need_full_copy && i % 6 != 1 && i % 6 != 5)
                        continue;
                    const Renderer_RenderTarget target = static_cast<Renderer_RenderTarget>(static_cast<uint32_t>(Renderer_RenderTarget::restir_gbuffer_color_0) + i);
                    at(view_targets(), target) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, gbuffer_width, gbuffer_height, 1, 1, formats[i % 6], gbuffer_flags, names[i]);
                }
                m_pass_state.restir.gbuffer_copy_frames = 0;
            }
        }

        // ray traced global illumination (screen probes + hi-z + shared radiance cache)
        {
            const uint32_t grid_w    = max((width + 15u) / 16u, 1u);
            const uint32_t grid_h    = max((height + 15u) / 16u, 1u);
            const uint32_t uniform_probes  = grid_w * grid_h;
            const uint32_t adaptive_probes = max(uniform_probes / 4u, 64u);
            const uint32_t total_probes    = uniform_probes + adaptive_probes;
            const uint32_t atlas_probes_x  = grid_w;
            const uint32_t atlas_probes_y  = (total_probes + atlas_probes_x - 1u) / atlas_probes_x;
            const uint32_t atlas_w         = atlas_probes_x * 8u;
            const uint32_t atlas_h         = atlas_probes_y * 8u;

            auto release_rt_gi = [&]()
            {
                at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance)          = nullptr;
                at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance_prev)     = nullptr;
                at(view_targets(), Renderer_RenderTarget::rt_gi_probe_coverage)          = nullptr;
                at(view_targets(), Renderer_RenderTarget::rt_gi_probe_coverage_prev)     = nullptr;
                at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance_filtered) = nullptr;
                at(view_targets(), Renderer_RenderTarget::rt_gi_probe_irradiance)        = nullptr;
                at(view_targets(), Renderer_RenderTarget::rt_gi_raw)                 = nullptr;
                at(view_targets(), Renderer_RenderTarget::rt_gi_sky_visibility)      = nullptr;
                at(view_targets(), Renderer_RenderTarget::rt_gi_history_0)           = nullptr;
                at(view_targets(), Renderer_RenderTarget::rt_gi_history_1)           = nullptr;
                m_pass_state.rt_gi_history.Reset();
            };

            if (need_rt_gi)
            {
                RHI_Texture* existing_raw   = at(view_targets(), Renderer_RenderTarget::rt_gi_raw).get();
                RHI_Texture* existing_atlas = at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance).get();
                if (existing_raw && (existing_raw->GetWidth() != width || existing_raw->GetHeight() != height ||
                    !existing_atlas || existing_atlas->GetWidth() != atlas_w || existing_atlas->GetHeight() != atlas_h))
                {
                    if (Renderer::view().frame.frame > 1)
                    {
                        RHI_Device::QueueWaitAll(true);
                    }
                    release_rt_gi();
                }

                if (!at(view_targets(), Renderer_RenderTarget::rt_gi_raw))
                {
                    at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance)          = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, atlas_w, atlas_h, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "rt_gi_probe_radiance");
                    at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance_prev)     = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, atlas_w, atlas_h, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "rt_gi_probe_radiance_prev");
                    at(view_targets(), Renderer_RenderTarget::rt_gi_probe_coverage)          = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, atlas_w, atlas_h, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "rt_gi_probe_coverage");
                    at(view_targets(), Renderer_RenderTarget::rt_gi_probe_coverage_prev)     = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, atlas_w, atlas_h, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "rt_gi_probe_coverage_prev");
                    at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance_filtered) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, atlas_w, atlas_h, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "rt_gi_probe_radiance_filtered");
                    at(view_targets(), Renderer_RenderTarget::rt_gi_probe_irradiance)        = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, atlas_w, atlas_h, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "rt_gi_probe_irradiance");
                    at(view_targets(), Renderer_RenderTarget::rt_gi_raw)                 = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "rt_gi_raw");
                    at(view_targets(), Renderer_RenderTarget::rt_gi_sky_visibility)      = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R8_Unorm, flags, "rt_gi_sky_visibility");
                    at(view_targets(), Renderer_RenderTarget::rt_gi_history_0)           = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "rt_gi_history_0");
                    at(view_targets(), Renderer_RenderTarget::rt_gi_history_1)           = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "rt_gi_history_1");
                    m_pass_state.rt_gi_history.Reset();
                }

                // ensure probe metadata (ping-ponged for temporal probe filtering) and 8x8 adaptive lookup buffers fit the current grid
                EnsureBufferCapacity(Renderer_Buffer::RtGiProbeData, sizeof(uint32_t) * 8u, total_probes, "rt_gi_probe_data");
                EnsureBufferCapacity(Renderer_Buffer::RtGiProbeDataPrev, sizeof(uint32_t) * 8u, total_probes, "rt_gi_probe_data_prev");
                // Allocator, current and previous 8x8 lookup grids, the share of each block, then two grid dimension stamps.
                const uint32_t adaptive_grid_entries = 1u + 2u * (grid_w * 2u) * (grid_h * 2u) + 3u;
                EnsureBufferCapacity(Renderer_Buffer::RtGiProbeAdaptiveGrid, sizeof(uint32_t), adaptive_grid_entries, "rt_gi_probe_adaptive_grid");
            }
            else if (at(view_targets(), Renderer_RenderTarget::rt_gi_raw))
            {
                release_rt_gi();
            }
        }
    }

    void Renderer::EnsureEmissiveTriangleCapacity(uint32_t count)
    {
        auto& buffer = at(buffers, Renderer_Buffer::EmissiveTriangles);
        if (buffer && buffer->GetElementCount() >= count)
            return;

        // Buffer destruction defers the old allocation until its GPU users finish.
        // Keep geometric growth so small changes in emitter topology do not reallocate.
        uint32_t capacity = buffer ? buffer->GetElementCount() : restir_emissive_tri_initial_capacity;
        while (capacity < count)
            capacity *= 2;
        buffer = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, sizeof(Sb_EmissiveTriangle),
            capacity, nullptr, false, "emissive_triangles");
        SP_LOG_INFO("ReSTIR emissive sampler: %u triangles, capacity %u", count, capacity);
    }

    RHI_Buffer* Renderer::EnsureBufferCapacity(const Renderer_Buffer type, const uint32_t stride, const uint32_t count, const char* name)
    {
        auto& buffer = at(buffers, type);
        if (buffer && buffer->GetElementCount() >= count)
            return buffer.get();

        // the old allocation is released once its gpu users finish, grow geometrically to avoid reallocating every frame
        uint32_t capacity = buffer ? buffer->GetElementCount() : 1024u;
        while (capacity < count)
            capacity *= 2;
        buffer = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, stride, capacity, nullptr, false, name);
        return buffer.get();
    }

    void Renderer::CreateRenderTargets(const bool create_render, const bool create_output, const bool create_dynamic)
    {
        // release old render targets before allocating replacements
        if (create_render)
        {
            at(view_targets(), Renderer_RenderTarget::frame_render)                = nullptr;
            at(view_targets(), Renderer_RenderTarget::frame_render_opaque)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_color)               = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_normal)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_normal_previous)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_material)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_emissive)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_velocity)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_velocity_previous)   = nullptr;
            at(view_targets(), Renderer_RenderTarget::dlss_reactivity)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::dlss_reactivity_previous)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth)               = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth_previous)      = nullptr;
            at(view_targets(), Renderer_RenderTarget::visibility_buffer)           = nullptr;
            at(view_targets(), Renderer_RenderTarget::light_diffuse)               = nullptr;
            at(view_targets(), Renderer_RenderTarget::light_specular)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::light_diffuse_scattered)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::particle_volume)             = nullptr;
            at(view_targets(), Renderer_RenderTarget::particle_volume_history)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::particle_volume_age)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::particle_volume_age_history) = nullptr;
            at(view_targets(), Renderer_RenderTarget::cloud_raw)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::cloud_raw_distance)          = nullptr;
            at(view_targets(), Renderer_RenderTarget::cloud_resolved_0)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::cloud_resolved_distance_0)   = nullptr;
            at(view_targets(), Renderer_RenderTarget::cloud_resolved_1)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::cloud_resolved_distance_1)   = nullptr;
            at(view_targets(), Renderer_RenderTarget::cloud_velocity)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth_hiz)           = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth_hiz_early)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::sss)                         = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao)                        = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_history_0)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_history_1)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_history_meta_0)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_history_meta_1)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_raw)                    = nullptr;
            at(view_targets(), Renderer_RenderTarget::ssao_packed)                 = nullptr;
            at(view_targets(), Renderer_RenderTarget::reflections)                 = nullptr;
            at(view_targets(), Renderer_RenderTarget::reflections_depth)           = nullptr;
            at(view_targets(), Renderer_RenderTarget::reflections_scene)           = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_reflections_position)= nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_reflections_normal)  = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_reflections_albedo)  = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_reflections_emissive) = nullptr;
            at(view_targets(), Renderer_RenderTarget::ray_traced_shadows)             = nullptr;
            at(view_targets(), Renderer_RenderTarget::ray_traced_shadows_local)       = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance)           = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance_prev)      = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_probe_coverage)           = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_probe_coverage_prev)      = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_probe_radiance_filtered)  = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_probe_irradiance)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_raw)                      = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_sky_visibility)           = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_history_0)                = nullptr;
            at(view_targets(), Renderer_RenderTarget::rt_gi_history_1)                = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_output)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_specular_output)          = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_specular_nrd_in)          = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_specular_nrd_out)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_shift0)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_shift1)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_shift2)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_duplication)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_primary_hit)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_primary_surface)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_primary_hit_previous)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_primary_surface_previous)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_denoised)                 = nullptr;
            at(view_targets(), Renderer_RenderTarget::restir_denoised_previous)        = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_mv)                       = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_normal_roughness)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_viewz)                    = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_diff_radiance)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_out_diff_radiance)           = nullptr;
            for (uint32_t i = static_cast<uint32_t>(Renderer_RenderTarget::restir_gbuffer_color_0); i <= static_cast<uint32_t>(Renderer_RenderTarget::restir_gbuffer_depth_1); i++)
            {
                at(view_targets(), static_cast<Renderer_RenderTarget>(i)) = nullptr;
            }
            m_pass_state.restir.gbuffer_copy_frames = 0;
            at(view_targets(), Renderer_RenderTarget::nrd_screen_mv)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_screen_normal_roughness)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_screen_viewz)                = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_spec_radiance)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_out_spec_radiance)           = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_shadow_mv)                   = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_shadow_normal_roughness)     = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_shadow_viewz)                = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_shadow_translucency)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_in_penumbra)                 = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_out_shadow)                  = nullptr;
            at(view_targets(), Renderer_RenderTarget::nrd_out_shadow_local)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::sun_shadow_history)              = nullptr;
            for_restir_reservoir_slot([](uint32_t, Renderer_RenderTarget rt) { at(view_targets(), rt) = nullptr; });
            at(view_targets(), Renderer_RenderTarget::shading_rate)                 = nullptr;
            at(view_targets(), Renderer_RenderTarget::debug_output)                 = nullptr;
        }
        if (create_output)
        {
            at(view_targets(), Renderer_RenderTarget::frame_output)                = nullptr;
            at(view_targets(), Renderer_RenderTarget::frame_output_2)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::screenshot_sdr)              = nullptr;
            at(view_targets(), Renderer_RenderTarget::screenshot_sdr_2)            = nullptr;
            at(view_targets(), Renderer_RenderTarget::taau_history)                = nullptr;
            at(view_targets(), Renderer_RenderTarget::frame_output_stereo)         = nullptr;
            at(view_targets(), Renderer_RenderTarget::bloom)                       = nullptr;
            at(view_targets(), Renderer_RenderTarget::lens_rain_layer)             = nullptr;
            for (Renderer_RenderTarget rt : { Renderer_RenderTarget::dof_color, Renderer_RenderTarget::dof_coc, Renderer_RenderTarget::dof_tile, Renderer_RenderTarget::dof_tile_dilated, Renderer_RenderTarget::dof_background, Renderer_RenderTarget::dof_foreground, Renderer_RenderTarget::photo_glass, Renderer_RenderTarget::photo_glass_depth, Renderer_RenderTarget::photo_surface, Renderer_RenderTarget::photo_history })
            {
                at(view_targets(), rt) = nullptr;
            }
            at(view_targets(), Renderer_RenderTarget::outline)                     = nullptr;
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth_opaque_output) = nullptr;
        }

        uint32_t width_render  = static_cast<uint32_t>(GetResolutionRender().x);
        uint32_t height_render = static_cast<uint32_t>(GetResolutionRender().y);
        uint32_t width_output  = static_cast<uint32_t>(GetResolutionOutput().x);
        uint32_t height_output = static_cast<uint32_t>(GetResolutionOutput().y);

        auto compute_mip_count = [](const uint32_t width, const uint32_t height, const uint32_t smallest_dimension)
        {
            uint32_t max_dimension = max(width, height);
            uint32_t mip_count     = 1;
            while (max_dimension >= smallest_dimension)
            {
                max_dimension /= 2;
                mip_count++;
            }
            return mip_count;
        };

        // avoid combining uav + rtv on frequently accessed targets (forces suboptimal layouts on amd)

        // vr stereo: render and present at the eye swapchain aspect (beamng ground truth).
        // using the desktop window aspect here then stretching into the hmd causes stereo distortion.
        bool xr_stereo           = Xr::IsSessionRunning() && Xr::GetStereoMode() && !is_secondary_target_set();
        if (xr_stereo && Xr::GetRecommendedWidth() > 0 && Xr::GetRecommendedHeight() > 0)
        {
            // GetResolutionScale() is 1 in stereo, the cvar is applied here once
            const float scale = cvar_resolution_scale.GetValue();
            width_output      = Xr::GetRecommendedWidth();
            height_output     = Xr::GetRecommendedHeight();
            width_render      = GetScaledDimension(width_output, scale);
            height_render     = GetScaledDimension(height_output, scale);
        }
        RHI_Texture_Type rt_type = xr_stereo ? RHI_Texture_Type::Type2DArray : RHI_Texture_Type::Type2D;
        uint32_t rt_layers       = xr_stereo ? Xr::eye_count : 1;

        // grouped builders, each owns one cohesive slice of allocations
        auto create_gbuffer = [&]()
        {
            // concurrent sharing, the compute batch writes it and the graphics queue reads it from the blit onward
            at(view_targets(), Renderer_RenderTarget::frame_render)        = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "frame_render");
            at(view_targets(), Renderer_RenderTarget::frame_render_opaque) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, "frame_render_opaque");
            at(view_targets(), Renderer_RenderTarget::particle_volume)             = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, renderer_particle_volume_width, renderer_particle_volume_height, renderer_particle_volume_depth, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "particle_volume");
            // the splat only deposits a fixed size subset of the live particles each frame, so a single
            // frame of the grid is a sparse decimated sample of the medium, accumulating it against a
            // reprojected history is what turns that subset into a dense field without splatting more
            at(view_targets(), Renderer_RenderTarget::particle_volume_history)     = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, renderer_particle_volume_width, renderer_particle_volume_height, renderer_particle_volume_depth, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "particle_volume_history");
            at(view_targets(), Renderer_RenderTarget::particle_volume_age)         = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, renderer_particle_volume_width, renderer_particle_volume_height, renderer_particle_volume_depth, 1, RHI_Format::R8_Unorm,           RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "particle_volume_age");
            at(view_targets(), Renderer_RenderTarget::particle_volume_age_history) = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, renderer_particle_volume_width, renderer_particle_volume_height, renderer_particle_volume_depth, 1, RHI_Format::R8_Unorm,           RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "particle_volume_age_history");
            m_pass_state.particle_volume_history.Reset();

            // debug output sits at render resolution so debug raster passes can share gbuffer_depth for read-equal tests
            at(view_targets(), Renderer_RenderTarget::debug_output) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, "debug_output");

            // gbuffer, concurrent sharing so async compute (ssao, sss) can read while graphics writes;
            // uav lets the visibility material resolve compute pass populate the g-buffer directly
            uint32_t flags = RHI_Texture_Rtv | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing;
            uint32_t gbuffer_color_flags = flags | RHI_Texture_Uav | RHI_Texture_ExactFormat;
            at(view_targets(), Renderer_RenderTarget::gbuffer_color)    = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::R8G8B8A8_Unorm,     gbuffer_color_flags, "gbuffer_color");
            // normal and material are bit packed, see gbuffer_pack_normal and gbuffer_pack_material in common.hlsl
            at(view_targets(), Renderer_RenderTarget::gbuffer_normal)   = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::R32G32_Uint,           gbuffer_color_flags, "gbuffer_normal");
            at(view_targets(), Renderer_RenderTarget::gbuffer_material) = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::R32_Uint,           gbuffer_color_flags, "gbuffer_material");
            at(view_targets(), Renderer_RenderTarget::gbuffer_emissive) = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::R11G11B10_Float, gbuffer_color_flags, "gbuffer_emissive");
            // rgba: xy = ndc velocity, z = radial motion blur mask, w = signed previous surface depth
            at(view_targets(), Renderer_RenderTarget::gbuffer_velocity) = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::R16G16B16A16_Float, gbuffer_color_flags, "gbuffer_velocity");
            at(view_targets(), Renderer_RenderTarget::visibility_buffer) = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::R32_Uint, gbuffer_color_flags, "visibility_buffer");
            at(view_targets(), Renderer_RenderTarget::dlss_reactivity)          = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, 1, RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, "dlss_reactivity");
            at(view_targets(), Renderer_RenderTarget::dlss_reactivity_previous) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, 1, RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, "dlss_reactivity_previous");
            m_pass_state.reactivity_history.Reset();
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth)    = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::D32_Float,          flags, "gbuffer_depth");
            // restir's temporal gate tests disocclusion against the prior depth, the current frame's depth ghosts moving objects
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth_previous) = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::D32_Float, flags, "gbuffer_depth_previous");
            m_pass_state.depth_history_cleared = false;
            // previous frame normals for the same gate, sampling the current normal buffer at
            // prev_uv reads a different surface whenever anything moved
            at(view_targets(), Renderer_RenderTarget::gbuffer_normal_previous) = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::R32G32_Uint, gbuffer_color_flags, "gbuffer_normal_previous");

            // hi-z pyramids, amd depth format restrictions force a separate r32 texture for uav and a manual blit
            // full mip chain so the cull shader can pick a level where the bounds fit in ~1-2 texels
            uint32_t hiz_mip_count = static_cast<uint32_t>(floor(log2(static_cast<float>(max(width_render, height_render))))) + 1;
            const uint32_t hiz_flags = RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_PerMipViews;
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth_hiz)       = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, hiz_mip_count, RHI_Format::R32_Float, hiz_flags, "depth_hiz");
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth_hiz_early) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, hiz_mip_count, RHI_Format::R32_Float, hiz_flags, "depth_hiz_early");
            m_pass_state.hiz_history_valid = false;
        };

        auto create_clouds = [&]()
        {
            const uint32_t width_cloud  = max((width_render + 1) / 2, 1u);
            const uint32_t height_cloud = max((height_render + 1) / 2, 1u);
            const uint32_t flags        = RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit;
            at(view_targets(), Renderer_RenderTarget::cloud_raw)                 = make_shared<RHI_Texture>(rt_type, width_cloud, height_cloud, rt_layers, 1, RHI_Format::R16G16B16A16_Float, flags, "cloud_raw");
            at(view_targets(), Renderer_RenderTarget::cloud_raw_distance)        = make_shared<RHI_Texture>(rt_type, width_cloud, height_cloud, rt_layers, 1, RHI_Format::R32_Float, flags, "cloud_raw_distance");
            at(view_targets(), Renderer_RenderTarget::cloud_resolved_0)          = make_shared<RHI_Texture>(rt_type, width_cloud, height_cloud, rt_layers, 1, RHI_Format::R16G16B16A16_Float, flags, "cloud_resolved_0");
            at(view_targets(), Renderer_RenderTarget::cloud_resolved_distance_0) = make_shared<RHI_Texture>(rt_type, width_cloud, height_cloud, rt_layers, 1, RHI_Format::R32_Float, flags, "cloud_resolved_distance_0");
            at(view_targets(), Renderer_RenderTarget::cloud_resolved_1)          = make_shared<RHI_Texture>(rt_type, width_cloud, height_cloud, rt_layers, 1, RHI_Format::R16G16B16A16_Float, flags, "cloud_resolved_1");
            at(view_targets(), Renderer_RenderTarget::cloud_resolved_distance_1) = make_shared<RHI_Texture>(rt_type, width_cloud, height_cloud, rt_layers, 1, RHI_Format::R32_Float, flags, "cloud_resolved_distance_1");
            at(view_targets(), Renderer_RenderTarget::cloud_velocity)            = make_shared<RHI_Texture>(rt_type, width_render, height_render, rt_layers, 1, RHI_Format::R16G16B16A16_Float, flags | RHI_Texture_Rtv, "cloud_velocity");
            m_pass_state.cloud_history.Reset();
        };

        auto create_lighting_buffers = [&]()
        {
            // light_* textures are produced by the compute lighting batch, concurrent sharing keeps
            // them safe if any future graphics pass samples them without ownership transfer
            // 16-bit, the buffers are radiometric so night lighting sits around 1e-4 and below, r11g11b10 has a 6 bit mantissa
            // (5 for blue) and stops at 6e-5, under that it steps by 1e-6, which showed as banded, hue shifted gradients
            uint32_t flags = RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing;
            at(view_targets(), Renderer_RenderTarget::light_diffuse)    = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "light_diffuse");
            at(view_targets(), Renderer_RenderTarget::light_specular)   = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "light_specular");
            // the diffuse light after it has travelled under the surface, written only while a diffusion profile is on screen
            at(view_targets(), Renderer_RenderTarget::light_diffuse_scattered) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_render, height_render, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "light_diffuse_scattered");

            at(view_targets(), Renderer_RenderTarget::sss)                      = make_shared<RHI_Texture>(RHI_Texture_Type::Type2DArray, width_render, height_render, 4, 1, RHI_Format::R16_Float,          RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "sss");
        };

        // gated by cvar_restir_pt so disabling restir frees the output ring as well as the reservoir slots managed by UpdateOptionalRenderTargets
        auto create_shadow_atlas_and_misc = [&]()
        {
            if (RHI_Device::Caps().vrs)
            {
                // vrs texture dimensions must match the gpu's reported texel size
                uint32_t texel_size_x = max(RHI_Device::Caps().max_shading_rate_texel_size_x, 1u);
                uint32_t texel_size_y = max(RHI_Device::Caps().max_shading_rate_texel_size_y, 1u);
                uint32_t vrs_width    = (width_render + texel_size_x - 1) / texel_size_x;
                uint32_t vrs_height   = (height_render + texel_size_y - 1) / texel_size_y;
                at(view_targets(), Renderer_RenderTarget::shading_rate) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, vrs_width, vrs_height, 1, 1, RHI_Format::R8_Uint, RHI_Texture_Srv | RHI_Texture_Uav | RHI_Texture_Rtv | RHI_Texture_Vrs | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "shading_rate");
            }

            // Lighting always binds the atlas. UpdateShadowAtlas allocates its full size only for raster shadow slices.
            auto& atlas = at(view_targets(), Renderer_RenderTarget::shadow_atlas);
            if (!atlas)
            {
                atlas = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 1, 1, 1, 1, RHI_Format::D32_Float, RHI_Texture_Rtv | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "shadow_atlas");
            }
        };

        auto create_output_targets = [&]()
        {
            uint32_t mip_count = compute_mip_count(width_output, height_output, 16);
            at(view_targets(), Renderer_RenderTarget::frame_output)   = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_output, height_output, 1, mip_count, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit | RHI_Texture_PerMipViews | RHI_Texture_ConcurrentSharing, "frame_output");
            at(view_targets(), Renderer_RenderTarget::frame_output_2) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_output, height_output, 1, 1,         RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, "frame_output_2");
            // quarter resolution, what the text overlay panels blur behind them
            at(view_targets(), Renderer_RenderTarget::overlay_backdrop) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, max(width_output / 4, 1u), max(height_output / 4, 1u), 1, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, "overlay_backdrop");

            // stereo output, 2-layer array for xr swapchain blit (only when vr is active)
            if (xr_stereo)
            {
                at(view_targets(), Renderer_RenderTarget::frame_output_stereo) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2DArray, width_output, height_output, Xr::eye_count, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit, "frame_output_stereo");
            }

            // Size the pyramid from its own half-resolution base, including tiny
            // previews and non-power-of-two outputs. Keep the last short edge >= 8.
            const uint32_t bloom_width = max(1u, width_output / 2);
            const uint32_t bloom_height = max(1u, height_output / 2);
            uint32_t bloom_mips = 1;
            for (uint32_t edge = min(bloom_width, bloom_height); edge >= 16; edge /= 2)
                bloom_mips++;
            at(view_targets(), Renderer_RenderTarget::bloom) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, bloom_width, bloom_height, 1, bloom_mips, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_PerMipViews, "bloom");
            at(view_targets(), Renderer_RenderTarget::gbuffer_depth_opaque_output) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width_output, height_output, 1, 1,         RHI_Format::D32_Float,          RHI_Texture_Srv | RHI_Texture_Rtv | RHI_Texture_ClearBlit,   "depth_opaque_output");
        };

        auto create_atmosphere_luts = [&]()
        {
            at(render_targets, Renderer_RenderTarget::lut_brdf_specular)            = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, renderer_resolution_brdf_lut, renderer_resolution_brdf_lut,  1, 1, RHI_Format::R16G16_Float,       RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ConcurrentSharing, "lut_brdf_specular");
            at(render_targets, Renderer_RenderTarget::lut_atmosphere_transmittance) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 256, 64,    1, 1,                                                  RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ConcurrentSharing, "lut_atmosphere_transmittance");
            at(render_targets, Renderer_RenderTarget::lut_atmosphere_multiscatter)  = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 32,  32,    1, 1,                                                  RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ConcurrentSharing, "lut_atmosphere_multiscatter");
            // sky view lut, two vertically packed 192x108 halves, sun sky on top rows, moonlit sky below
            at(render_targets, Renderer_RenderTarget::lut_sky_view)                 = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 192, 216,   1, 1,                                                  RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ConcurrentSharing, "lut_sky_view");
            // 16-bit, the density remaps amplify by up to the inverse coverage so 8-bit steps showed as contour stripes on cloud bulbs
            at(render_targets, Renderer_RenderTarget::cloud_noise)                  = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, 128, 128,  128, 1,                                                RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ConcurrentSharing, "cloud_noise");
            // cumulus transmittance toward the sun, projected on the cloud base plane, read by lighting and fog
            // float4 so the shared gaussian blur can soften it in place, mips kill distant screen-space moire
            at(render_targets, Renderer_RenderTarget::cloud_shadow)                 = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 128, 128, 1, compute_mip_count(128, 128, 16), RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_PerMipViews | RHI_Texture_ConcurrentSharing, "cloud_shadow");
            // the cloud pass can run asynchronously, so keep its scratch independent of the post-process targets
            at(render_targets, Renderer_RenderTarget::blur)                         = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 128, 128, 1, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv, "cloud_shadow_scratch");
            at(render_targets, Renderer_RenderTarget::cloud_environment)            = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, renderer_resolution_cloud_environment_w, renderer_resolution_cloud_environment_h, 1, compute_mip_count(renderer_resolution_cloud_environment_w, renderer_resolution_cloud_environment_h, 16), RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_PerMipViews | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "cloud_environment");
            at(render_targets, Renderer_RenderTarget::cloud_environment_staging)    = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, renderer_resolution_cloud_environment_w, renderer_resolution_cloud_environment_h, 1, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "cloud_environment_staging");

            const uint32_t lowest_dimension                 = 16; // lowest mip is 16x16, preserving directional detail for diffuse IBL (1x1 loses directionality)
            // 16-bit, the night sky is a smooth gradient around 1e-4 radiometric, r11g11b10 gave its blue about 24 levels from zenith to horizon, which showed as contour bands
            at(render_targets, Renderer_RenderTarget::skysphere) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, renderer_resolution_skysphere_w, renderer_resolution_skysphere_h, 1, compute_mip_count(renderer_resolution_skysphere_w, renderer_resolution_skysphere_h, lowest_dimension), RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_PerMipViews | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing, "skysphere");
            // l2 sh coeffs for directional diffuse ibl, 9 float4s in a 9x1 texture
            at(render_targets, Renderer_RenderTarget::sky_sh) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D,
                9,
                1,
                1,
                1,
                RHI_Format::R32G32B32A32_Float,
                RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing,
                "sky_sh"
            );

        };

        auto create_wind = [&]()
        {
            // wind field, baked once per frame, sampled by all wind-driven geometry
            at(render_targets, Renderer_RenderTarget::wind_field) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 256, 256, 1, 1, RHI_Format::R16G16B16A16_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ConcurrentSharing, "wind_field");

            // the car's water atlas, a placeholder until a car is baked, then sized to it
            CreateCarRainTargets(4, 4, nullptr);
        };

        auto create_ocean = [&]()
        {
            // fft ocean cascades, one array slice per cascade, recomputed each frame while a water component is active
            const uint32_t n      = renderer_ocean_resolution;
            const uint32_t slices = renderer_ocean_max_cascades;
            const uint32_t flags  = RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ConcurrentSharing;

            at(render_targets, Renderer_RenderTarget::ocean_spectrum) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2DArray, n, n, slices, 1,
                RHI_Format::R32G32B32A32_Float, flags, "ocean_spectrum"
            );
            at(render_targets, Renderer_RenderTarget::ocean_fft_a) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2DArray, n, n, slices, 1,
                RHI_Format::R32G32B32A32_Float, flags, "ocean_fft_a"
            );
            at(render_targets, Renderer_RenderTarget::ocean_fft_b) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2DArray, n, n, slices, 1,
                RHI_Format::R32G32B32A32_Float, flags, "ocean_fft_b"
            );
            at(render_targets, Renderer_RenderTarget::ocean_displacement) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2DArray, n, n, slices, 1,
                RHI_Format::R16G16B16A16_Float, flags, "ocean_displacement"
            );
            at(render_targets, Renderer_RenderTarget::ocean_displacement_previous) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2DArray, n, n, slices, 1,
                RHI_Format::R16G16B16A16_Float, flags, "ocean_displacement_previous"
            );
            at(render_targets, Renderer_RenderTarget::ocean_normal) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2DArray, n, n, slices, 1,
                RHI_Format::R16G16B16A16_Float, flags, "ocean_normal"
            );
        };

        if (create_render)
        {
            create_gbuffer();
            create_clouds();
            create_lighting_buffers();
            UpdateOptionalRenderTargets(); // ssao, rt reflections, restir (reservoirs and output ring)
            create_shadow_atlas_and_misc();
        }

        if (create_output)
        {
            create_output_targets();
        }

        // fixed dimension targets, allocated once and reused across resolution changes
        if (!at(render_targets, Renderer_RenderTarget::lut_brdf_specular))
        {
            create_atmosphere_luts();
            create_wind();
            create_ocean();
        }

        if (!at(view_targets(), Renderer_RenderTarget::fog_scatter))
        {
            const uint32_t fog_flags = RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit | RHI_Texture_ConcurrentSharing;
            const auto create_fog = [&](Renderer_RenderTarget target, const char* name, bool integrated)
            {
                // A half-float interface fraction shifts the water boundary
                // by metres in far cells, producing moving horizon bands.
                RHI_Format format = target == Renderer_RenderTarget::fog_extinction ? RHI_Format::R32G32_Float : RHI_Format::R16G16B16A16_Float;
                // the sources hold radiance scattered per metre and the integral sums it, at night that is 1e-8 to 1e-5, a half
                // float steps by 6e-8 down there so a cell held a handful of levels and the fog came out as bands along the horizon
                if (target == Renderer_RenderTarget::fog_scatter || target == Renderer_RenderTarget::fog_scatter_history || target == Renderer_RenderTarget::fog_water_source || target == Renderer_RenderTarget::fog_water_history || target == Renderer_RenderTarget::fog_integrated)
                {
                    format = RHI_Format::R32G32B32A32_Float;
                }
                at(view_targets(), target) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type3D, renderer_fog_volume_width, renderer_fog_volume_height,
                    renderer_fog_volume_depth + (integrated ? 1u : 0u), 1, format, fog_flags, name);
            };
            create_fog(Renderer_RenderTarget::fog_scatter, "fog_scatter", false);
            create_fog(Renderer_RenderTarget::fog_scatter_history, "fog_scatter_history", false);
            create_fog(Renderer_RenderTarget::fog_extinction, "fog_extinction", false);
            create_fog(Renderer_RenderTarget::fog_water_source, "fog_water_source", false);
            create_fog(Renderer_RenderTarget::fog_water_history, "fog_water_history", false);
            create_fog(Renderer_RenderTarget::fog_integrated, "fog_integrated", true);
            create_fog(Renderer_RenderTarget::fog_transmittance, "fog_transmittance", true);
            at(view_targets(), Renderer_RenderTarget::fog_sky_visibility) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type3D, renderer_fog_sky_width, renderer_fog_sky_height, renderer_fog_sky_depth, 1,
                RHI_Format::R8_Unorm, fog_flags, "fog_sky_visibility");
            at(view_targets(), Renderer_RenderTarget::fog_sky_probe) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D, 4, 1, 1, 1, RHI_Format::R32G32B32A32_Float, fog_flags, "fog_sky_probe");
            m_pass_state.fog_history.Reset();
        }

        if (!at(view_targets(), Renderer_RenderTarget::auto_exposure))
        {
            // Applied multiplier, long-term reference and adapted log luminance. Lighting reads only texel zero.
            at(view_targets(), Renderer_RenderTarget::auto_exposure)          = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 3, 1, 1, 1, RHI_Format::R32_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit, "auto_exposure_1");
            at(view_targets(), Renderer_RenderTarget::auto_exposure_previous) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 3, 1, 1, 1, RHI_Format::R32_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit, "auto_exposure_2");
            at(view_targets(), Renderer_RenderTarget::local_exposure) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type3D, exposure_grid::width, exposure_grid::height, exposure_grid::slices, 1,
                RHI_Format::R16_Float, RHI_Texture_Uav | RHI_Texture_Srv, "local_exposure");
            at(view_targets(), Renderer_RenderTarget::dof_focus)              = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 1, 1, 1, 1, RHI_Format::R32_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit, "dof_focus_1");
            at(view_targets(), Renderer_RenderTarget::dof_focus_previous)     = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 1, 1, 1, 1, RHI_Format::R32_Float, RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit, "dof_focus_2");
        }

    }

    void Renderer::EnsureScreenshotTargets()
    {
        // stereo captures both eyes side by side at half resolution, the output resolution is one eye there
        const uint32_t width  = static_cast<uint32_t>(GetResolutionOutput().x);
        const uint32_t height = static_cast<uint32_t>(GetResolutionOutput().y) / (IsStereoView() ? 2 : 1);
        const uint32_t flags  =
            RHI_Texture_Uav |
            RHI_Texture_Srv |
            RHI_Texture_Rtv |
            RHI_Texture_ClearBlit;

        auto ensure = [&](Renderer_RenderTarget id, const char* name)
        {
            RHI_Texture* existing = at(render_targets, id).get();
            if (
                existing &&
                existing->GetWidth() == width &&
                existing->GetHeight() == height
            )
            {
                return;
            }

            at(render_targets, id) = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D,
                width,
                height,
                1,
                1,
                RHI_Format::R16G16B16A16_Float,
                flags,
                name
            );
        };

        ensure(Renderer_RenderTarget::screenshot_sdr, "screenshot_sdr");
        ensure(Renderer_RenderTarget::screenshot_sdr_2, "screenshot_sdr_2");
    }

    namespace
    {
        void compile_shader(
            Renderer_Shader id, RHI_Shader_Type type, const string& path,
            bool async             = true,
            RHI_Vertex_Type vtype  = RHI_Vertex_Type::Max,
            const char* define     = nullptr,
            bool ray_tracing       = false,
            const char* define2    = nullptr
        )
        {
            auto& slot = shaders[static_cast<uint8_t>(id)];
            slot = make_shared<RHI_Shader>();
            if (define)
            {
                slot->AddDefine(define);
            }
            if (ray_tracing)
            {
                slot->AddDefine("RAY_TRACING_ENABLED");
                if (RHI_Device::Caps().ray_tracing_clusters)
                    slot->AddDefine("RT_CLUSTER_GEOMETRY");
            }
            if (define2)
            {
                slot->AddDefine(define2);
            }
            slot->Compile(type, path, async, vtype);
        }

        struct DistantShadowShader
        {
            Renderer_Shader id;
            RHI_Shader_Type stage;
            const char* file;
        };

        constexpr DistantShadowShader distant_shadow_shaders[] =
        {
            { Renderer_Shader::shadows_ray_generation_distant_r,  RHI_Shader_Type::RayGeneration, "ray_traced_shadows.hlsl" },
            { Renderer_Shader::ray_traced_shadows_fill_distant_c, RHI_Shader_Type::Compute,       "ray_traced_shadows_fill.hlsl" },
        };

        array<bool, static_cast<size_t>(Renderer::ShaderGroup::Count)> shader_groups_requested = {};
        array<bool, static_cast<size_t>(Renderer::ShaderGroup::Count)> shader_groups_ready     = {};

        Renderer::ShaderGroup get_shader_group(const Renderer_Shader id)
        {
            const auto is_between = [id](const Renderer_Shader first, const Renderer_Shader last) { return id >= first && id <= last; };

            if (is_between(Renderer_Shader::restir_pt_ray_generation_r, Renderer_Shader::restir_pt_repair_c))
                return Renderer::ShaderGroup::Restir;
            if (is_between(Renderer_Shader::path_tracing_c, Renderer_Shader::path_tracing_nrd_resolve_c))
                return Renderer::ShaderGroup::PathTracing;
            if (is_between(Renderer_Shader::split_rc_reset_c, Renderer_Shader::split_rc_diagnostic_c))
                return Renderer::ShaderGroup::SplitRc;
            if (is_between(Renderer_Shader::virtual_shadow_reset_c, Renderer_Shader::virtual_shadow_light_standard_c))
                return Renderer::ShaderGroup::VirtualShadows;
            if (is_between(Renderer_Shader::meshlet_visualize_m, Renderer_Shader::meshlet_visualize_p))
                return Renderer::ShaderGroup::MeshletVisualize;

            switch (id)
            {
                case Renderer_Shader::gbuffer_indirect_v:
                case Renderer_Shader::gbuffer_indirect_p:
                case Renderer_Shader::gbuffer_impostor_p:
                case Renderer_Shader::gbuffer_alpha_p:
                case Renderer_Shader::depth_prepass_indirect_v:
                case Renderer_Shader::depth_prepass_indirect_alpha_test_p:
                case Renderer_Shader::depth_prepass_mesh_alpha_p:
                case Renderer_Shader::impostor_mesh_m:
                case Renderer_Shader::impostor_mesh_depth_m:
                    return Renderer::ShaderGroup::LegacyRaster;
                default:
                    return Renderer::ShaderGroup::Core;
            }
        }
    }

    // Request the extra ray query only for scenes that use a second shadow TLAS.
    // Start compiling while the initial set of bottom-level structures is built.
    void Renderer::RequestDistantShadowShaders()
    {
        if (GetShader(distant_shadow_shaders[0].id))
            return;

        const string dir = ResourceCache::GetResourceDirectory(ResourceDirectory::Shaders) + "/";
        for (const auto& e : distant_shadow_shaders)
            compile_shader(e.id, e.stage, dir + e.file, true, RHI_Vertex_Type::Max, "RT_DISTANT_SHADOWS", true);
    }

    void Renderer::CreateShaders()
    {
        RequestShaders(ShaderGroup::Core);

        // these have to cover every shader, whatever the settings are
        if (Engine::HasArgument("--bake-shaders") || Engine::IsStartupSmokeTest())
        {
            for (size_t i = 0; i < shader_groups_requested.size(); i++)
            {
                RequestShaders(static_cast<ShaderGroup>(i));
            }
            if (RHI_Device::Caps().inline_ray_tracing && Engine::HasArgument("--bake-shaders"))
                RequestDistantShadowShaders();
        }
    }

    void Renderer::TickShaderGroups()
    {
        if (cvar_restir_pt.GetValueAs<bool>())
            RequestShaders(ShaderGroup::Restir);
        if (cvar_path_tracing.GetValueAs<bool>())
            RequestShaders(ShaderGroup::PathTracing);
        if (WantsSplitRc())
            RequestShaders(ShaderGroup::SplitRc);
        if (cvar_meshlet_visualize.GetValueAs<uint32_t>() != 0)
            RequestShaders(ShaderGroup::MeshletVisualize);
        // The visibility buffer needs mesh shaders and one view, a headset can connect at any time.
        if (!cvar_visibility_buffer.GetValue() || !cvar_mesh_shaders.GetValueAs<bool>() || !RHI_Device::Caps().mesh_shaders || Xr::IsAvailable())
            RequestShaders(ShaderGroup::LegacyRaster);

        for (size_t group = 0; group < shader_groups_ready.size(); group++)
        {
            if (shader_groups_ready[group] || !shader_groups_requested[group])
                continue;

            bool ready = true;
            for (size_t i = 0; i < shaders.size() && ready; i++)
            {
                const bool is_in_group = get_shader_group(static_cast<Renderer_Shader>(i)) == static_cast<ShaderGroup>(group);
                ready                  = !is_in_group || !shaders[i] || shaders[i]->IsCompiled(); // empty when the device lacks a feature
            }
            shader_groups_ready[group] = ready;
        }
    }

    bool Renderer::IsShaderGroupReady(const ShaderGroup group)
    {
        return shader_groups_ready[static_cast<size_t>(group)];
    }

    void Renderer::RequestShaders(const ShaderGroup group)
    {
        if (exchange(shader_groups_requested[static_cast<size_t>(group)], true))
            return;

        const string sd = ResourceCache::GetResourceDirectory(ResourceDirectory::Shaders) + "/";

        // shader compile table, set rt_only / ms_only for shaders that need optional device features
        struct ShaderEntry
        {
            Renderer_Shader id;
            RHI_Shader_Type stage;
            const char*     file;
            RHI_Vertex_Type vtype   = RHI_Vertex_Type::Max;
            const char*     define  = nullptr;
            bool            async   = true;
            bool            rt_only = false;
            const char*     define2 = nullptr;
            bool            ms_only = false;
        };

        const bool rt = RHI_Device::Caps().ray_tracing;
        const bool ms = RHI_Device::Caps().mesh_shaders;

        const ShaderEntry table[] =
        {
            // Start these first. World loading can need them before the first render pass.
            { Renderer_Shader::texture_compress_bc1_c,                RHI_Shader_Type::Compute, "texture_compress_bc1.hlsl" },
            { Renderer_Shader::texture_compress_bc3_c,                RHI_Shader_Type::Compute, "texture_compress_bc3.hlsl" },
            { Renderer_Shader::texture_compress_bc4_c,                RHI_Shader_Type::Compute, "texture_compress_bc4.hlsl" },
            { Renderer_Shader::texture_compress_bc5_c,                RHI_Shader_Type::Compute, "texture_compress_bc5.hlsl" },
            { Renderer_Shader::texture_compress_bc7_c,                RHI_Shader_Type::Compute, "texture_compress_bc7.hlsl" },

            // debug
            { Renderer_Shader::line_v,                                RHI_Shader_Type::Vertex,  "line.hlsl",                                  RHI_Vertex_Type::PosCol       },
            { Renderer_Shader::line_p,                                RHI_Shader_Type::Pixel,   "line.hlsl"                                                                  },
            { Renderer_Shader::grid_v,                                RHI_Shader_Type::Vertex,  "grid.hlsl",                                  RHI_Vertex_Type::PosUvNorTan  },
            { Renderer_Shader::grid_p,                                RHI_Shader_Type::Pixel,   "grid.hlsl"                                                                  },
            { Renderer_Shader::outline_v,                             RHI_Shader_Type::Vertex,  "outline.hlsl",                               RHI_Vertex_Type::PosUvNorTan  },
            { Renderer_Shader::outline_p,                             RHI_Shader_Type::Pixel,   "outline.hlsl"                                                               },
            { Renderer_Shader::outline_c,                             RHI_Shader_Type::Compute, "outline.hlsl"                                                               },

            // depth
            { Renderer_Shader::depth_light_v,                         RHI_Shader_Type::Vertex,  "depth_light.hlsl",                           RHI_Vertex_Type::PosUvNorTan  },
            { Renderer_Shader::depth_light_alpha_color_p,             RHI_Shader_Type::Pixel,   "depth_light.hlsl"                                                           },
            { Renderer_Shader::depth_light_gpu_v,                     RHI_Shader_Type::Vertex,  "depth_light.hlsl",                           RHI_Vertex_Type::PosUvNorTan, "SHADOW_GPU_DRIVEN" },
            { Renderer_Shader::shadow_cull_clear_c,                   RHI_Shader_Type::Compute, "shadow_cull.hlsl",                           RHI_Vertex_Type::Max,         "SHADOW_CULL_CLEAR" },
            { Renderer_Shader::shadow_cull_c,                         RHI_Shader_Type::Compute, "shadow_cull.hlsl"                                                                                 },
            { Renderer_Shader::shadow_cull_args_c,                    RHI_Shader_Type::Compute, "shadow_cull.hlsl",                           RHI_Vertex_Type::Max,         "SHADOW_CULL_ARGS"  },
            { Renderer_Shader::virtual_shadow_reset_c,                RHI_Shader_Type::Compute, "virtual_shadow_pages.hlsl",                  RHI_Vertex_Type::Max, "VSM_RESET" },
            { Renderer_Shader::virtual_shadow_mark_c,                 RHI_Shader_Type::Compute, "virtual_shadow_pages.hlsl",                  RHI_Vertex_Type::Max, "VSM_MARK" },
            { Renderer_Shader::virtual_shadow_cull_c,                 RHI_Shader_Type::Compute, "virtual_shadow_pages.hlsl",                  RHI_Vertex_Type::Max, "VSM_CULL" },
            { Renderer_Shader::virtual_shadow_allocate_c,             RHI_Shader_Type::Compute, "virtual_shadow_pages.hlsl",                  RHI_Vertex_Type::Max, "VSM_ALLOCATE" },
            { Renderer_Shader::virtual_shadow_args_c,                 RHI_Shader_Type::Compute, "virtual_shadow_pages.hlsl",                  RHI_Vertex_Type::Max, "VSM_ARGS" },
            { Renderer_Shader::virtual_shadow_clear_v,                RHI_Shader_Type::Vertex,  "virtual_shadow_clear.hlsl" },
            { Renderer_Shader::virtual_shadow_depth_v,                RHI_Shader_Type::Vertex,  "depth_light.hlsl",                           RHI_Vertex_Type::PosUvNorTan, "VIRTUAL_SHADOW" },
            { Renderer_Shader::virtual_shadow_light_c,                RHI_Shader_Type::Compute, "light.hlsl",                                 RHI_Vertex_Type::Max, "VIRTUAL_SHADOW" },
            { Renderer_Shader::virtual_shadow_light_standard_c,       RHI_Shader_Type::Compute, "light.hlsl",                                 RHI_Vertex_Type::Max, "VIRTUAL_SHADOW", true, false, "LIGHT_STANDARD" },
            { Renderer_Shader::tessellated_cull_c,                    RHI_Shader_Type::Compute, "tessellated_cull.hlsl"                                                                                 },

            // g-buffer
            { Renderer_Shader::gbuffer_v,                             RHI_Shader_Type::Vertex,  "g_buffer_vertex.hlsl",                       RHI_Vertex_Type::PosUvNorTan   },
            { Renderer_Shader::gbuffer_p,                             RHI_Shader_Type::Pixel,   "g_buffer.hlsl"                                                              },
            { Renderer_Shader::skid_marks_p,                          RHI_Shader_Type::Pixel,   "skid_marks.hlsl"                                                            },
            { Renderer_Shader::photo_glass_p,                         RHI_Shader_Type::Pixel,   "photo_glass.hlsl"                                                           },
            { Renderer_Shader::transparent_p,                         RHI_Shader_Type::Pixel,   "transparent.hlsl"                                                           },

            // tessellation
            { Renderer_Shader::tessellation_h,                        RHI_Shader_Type::Hull,    "common_tessellation.hlsl"                                                   },
            { Renderer_Shader::tessellation_d,                        RHI_Shader_Type::Domain,  "common_tessellation.hlsl"                                                   },

            // light
            { Renderer_Shader::light_integration_c,                   RHI_Shader_Type::Compute, "light_integration.hlsl"                                                    },
            { Renderer_Shader::light_c,                               RHI_Shader_Type::Compute, "light.hlsl"                                                                  },
            { Renderer_Shader::light_standard_c,                      RHI_Shader_Type::Compute, "light.hlsl",                                 RHI_Vertex_Type::Max, "LIGHT_STANDARD" },
            { Renderer_Shader::light_standard_lean_c,                 RHI_Shader_Type::Compute, "light.hlsl",                                 RHI_Vertex_Type::Max, "LIGHT_FRAME_LEAN", true, true },
            { Renderer_Shader::light_standard_masked_c,               RHI_Shader_Type::Compute, "light.hlsl",                                 RHI_Vertex_Type::Max, "LIGHT_FRAME_LEAN", true, true, "LIGHT_MASKS_ONLY" },
            { Renderer_Shader::light_classify_c,                      RHI_Shader_Type::Compute, "light.hlsl",                                 RHI_Vertex_Type::Max, "LIGHT_CLASSIFY" },
            { Renderer_Shader::light_cluster_assign_c,                RHI_Shader_Type::Compute, "light_cluster_assign.hlsl"                                                  },
            { Renderer_Shader::light_cluster_visualize_c,             RHI_Shader_Type::Compute, "light_cluster_visualize.hlsl"                                               },
            { Renderer_Shader::light_flare_v,                         RHI_Shader_Type::Vertex,  "light_flare.hlsl"                                                           },
            { Renderer_Shader::light_flare_p,                         RHI_Shader_Type::Pixel,   "light_flare.hlsl"                                                           },
            { Renderer_Shader::distant_lamp_v,                        RHI_Shader_Type::Vertex,  "distant_lamp.hlsl"                                                          },
            { Renderer_Shader::distant_lamp_p,                        RHI_Shader_Type::Pixel,   "distant_lamp.hlsl"                                                          },
            { Renderer_Shader::distant_car_v,                         RHI_Shader_Type::Vertex,  "distant_car.hlsl"                                                           },
            { Renderer_Shader::distant_car_p,                         RHI_Shader_Type::Pixel,   "distant_car.hlsl"                                                           },
            { Renderer_Shader::light_composition_c,                   RHI_Shader_Type::Compute, "light_composition.hlsl"                                                     },
            { Renderer_Shader::light_subsurface_c,                    RHI_Shader_Type::Compute, "light_subsurface.hlsl"                                                      },
            { Renderer_Shader::fog_sky_visibility_c,                  RHI_Shader_Type::Compute, "fog_froxel.hlsl",                            RHI_Vertex_Type::Max, "FOG_SKY_VISIBILITY" },
            { Renderer_Shader::fog_inject_c,                          RHI_Shader_Type::Compute, "fog_froxel.hlsl",                            RHI_Vertex_Type::Max, "FOG_INJECT"    },
            { Renderer_Shader::fog_integrate_c,                       RHI_Shader_Type::Compute, "fog_froxel.hlsl",                            RHI_Vertex_Type::Max, "FOG_INTEGRATE" },
            { Renderer_Shader::fog_composite_c,                       RHI_Shader_Type::Compute, "fog_froxel.hlsl",                            RHI_Vertex_Type::Max, "FOG_COMPOSITE" },
            { Renderer_Shader::light_image_based_c,                   RHI_Shader_Type::Compute, "light_image_based.hlsl"                                                     },

            // blur
            { Renderer_Shader::blur_c,                                RHI_Shader_Type::Compute, "blur.hlsl"                                                                 },
            { Renderer_Shader::blur_lens_c,                           RHI_Shader_Type::Compute, "blur.hlsl",                                  RHI_Vertex_Type::Max, "BLUR_LENS" },

            // bloom
            { Renderer_Shader::bloom_downsample_c,                    RHI_Shader_Type::Compute, "bloom.hlsl"                                                                },
            { Renderer_Shader::bloom_upsample_c,                      RHI_Shader_Type::Compute, "bloom.hlsl",                                 RHI_Vertex_Type::Max, "BLOOM_UPSAMPLE" },

            // amd fidelityfx
            { Renderer_Shader::ffx_cas_c,                             RHI_Shader_Type::Compute, "amd_fidelity_fx/cas.hlsl"                                                   },
            { Renderer_Shader::ffx_spd_average_c,                     RHI_Shader_Type::Compute, "amd_fidelity_fx/spd.hlsl"                                                   },
            { Renderer_Shader::ffx_spd_min_c,                         RHI_Shader_Type::Compute, "amd_fidelity_fx/spd.hlsl",                   RHI_Vertex_Type::Max, "SPD_MIN" },
            { Renderer_Shader::downsample_one_c,                      RHI_Shader_Type::Compute, "downsample_one.hlsl"                                                        },

            // sky
            { Renderer_Shader::skysphere_c,                           RHI_Shader_Type::Compute, "sky/skysphere.hlsl"                                                         },
            { Renderer_Shader::skysphere_sh_project_c,                RHI_Shader_Type::Compute, "sky/skysphere_sh_project.hlsl"                                               },
            { Renderer_Shader::skysphere_transmittance_lut_c,         RHI_Shader_Type::Compute, "sky/skysphere.hlsl",                         RHI_Vertex_Type::Max, "TRANSMITTANCE_LUT" },
            { Renderer_Shader::skysphere_multiscatter_lut_c,          RHI_Shader_Type::Compute, "sky/skysphere.hlsl",                         RHI_Vertex_Type::Max, "MULTISCATTER_LUT"  },
            { Renderer_Shader::skysphere_sky_view_lut_c,              RHI_Shader_Type::Compute, "sky/skysphere.hlsl",                         RHI_Vertex_Type::Max, "SKY_VIEW_LUT"      },
            { Renderer_Shader::clouds_noise_c,                        RHI_Shader_Type::Compute, "sky/clouds.hlsl",                            RHI_Vertex_Type::Max, "CLOUD_NOISE"       },
            { Renderer_Shader::clouds_shadow_c,                       RHI_Shader_Type::Compute, "sky/clouds.hlsl",                            RHI_Vertex_Type::Max, "CLOUD_SHADOW"      },
            { Renderer_Shader::clouds_render_c,                       RHI_Shader_Type::Compute, "sky/clouds.hlsl",                            RHI_Vertex_Type::Max, "CLOUD_RENDER"      },
            { Renderer_Shader::clouds_temporal_c,                     RHI_Shader_Type::Compute, "sky/clouds.hlsl",                            RHI_Vertex_Type::Max, "CLOUD_TEMPORAL"    },
            { Renderer_Shader::clouds_composite_c,                    RHI_Shader_Type::Compute, "sky/clouds.hlsl",                            RHI_Vertex_Type::Max, "CLOUD_COMPOSITE"   },
            { Renderer_Shader::clouds_environment_c,                  RHI_Shader_Type::Compute, "sky/clouds.hlsl",                            RHI_Vertex_Type::Max, "CLOUD_ENVIRONMENT" },

            // post-process
            { Renderer_Shader::fxaa_c,                                RHI_Shader_Type::Compute, "fxaa/fxaa.hlsl"                                                             },
            { Renderer_Shader::taau_c,                                RHI_Shader_Type::Compute, "taau.hlsl"                                                                  },
            { Renderer_Shader::dlss_reactivity_c,                      RHI_Shader_Type::Compute, "dlss_reactivity.hlsl"                                                     },
            { Renderer_Shader::upscaler_exposure_c,                   RHI_Shader_Type::Compute, "upscaler_exposure.hlsl"                                                     },
            { Renderer_Shader::ray_reconstruction_guides_c,           RHI_Shader_Type::Compute, "ray_reconstruction_guides.hlsl"                                             },
            { Renderer_Shader::ray_reconstruction_reflections_c,      RHI_Shader_Type::Compute, "ray_reconstruction_reflections.hlsl"                                        },
            // synchronous so the shader compilation progress can be drawn while everything else compiles
            { Renderer_Shader::font_v,                                RHI_Shader_Type::Vertex,  "font.hlsl",                                  RHI_Vertex_Type::Pos2dUvCol8, nullptr, false },
            { Renderer_Shader::font_p,                                RHI_Shader_Type::Pixel,   "font.hlsl",                                  RHI_Vertex_Type::Max,         nullptr, false },
            { Renderer_Shader::film_grain_c,                          RHI_Shader_Type::Compute, "film_grain.hlsl"                                                            },
            { Renderer_Shader::chromatic_aberration_c,                RHI_Shader_Type::Compute, "chromatic_aberration.hlsl"                                                  },
            { Renderer_Shader::vhs_c,                                 RHI_Shader_Type::Compute, "vhs.hlsl"                                                                   },
            { Renderer_Shader::cinematic_c,                           RHI_Shader_Type::Compute, "cinematic.hlsl"                                                             },
            { Renderer_Shader::lens_rain_c,                           RHI_Shader_Type::Compute, "lens_rain.hlsl"                                                             },
            { Renderer_Shader::lens_rain_composite_c,                 RHI_Shader_Type::Compute, "lens_rain.hlsl",                             RHI_Vertex_Type::Max, "COMPOSITE" },
            { Renderer_Shader::lens_drops_c,                          RHI_Shader_Type::Compute, "lens_drops.hlsl"                                                              },

            { Renderer_Shader::output_c,                              RHI_Shader_Type::Compute, "output.hlsl"                                                                },
            { Renderer_Shader::motion_blur_c,                         RHI_Shader_Type::Compute, "motion_blur.hlsl"                                                           },
            { Renderer_Shader::photo_surface_c,                       RHI_Shader_Type::Compute, "photo_motion.hlsl",                          RHI_Vertex_Type::Max, "PHOTO_SURFACE" },
            { Renderer_Shader::photo_motion_c,                        RHI_Shader_Type::Compute, "photo_motion.hlsl"                                                          },
            { Renderer_Shader::ssao_c,                                RHI_Shader_Type::Compute, "ssao.hlsl"                                                                  },
            { Renderer_Shader::ssao_prepass_c,                        RHI_Shader_Type::Compute, "ssao.hlsl",                                  RHI_Vertex_Type::Max, "SSAO_PREPASS" },
            { Renderer_Shader::ssao_temporal_c,                       RHI_Shader_Type::Compute, "ssao.hlsl",                                  RHI_Vertex_Type::Max, "SSAO_TEMPORAL" },
            { Renderer_Shader::ssao_denoise_c,                        RHI_Shader_Type::Compute, "ssao.hlsl",                                  RHI_Vertex_Type::Max, "SSAO_DENOISE" },
            { Renderer_Shader::sss_c_bend,                            RHI_Shader_Type::Compute, "screen_space_shadows/bend_sss.hlsl"                                         },
            { Renderer_Shader::depth_of_field_focus_c,                RHI_Shader_Type::Compute, "depth_of_field.hlsl", RHI_Vertex_Type::Max, "DOF_FOCUS" },
            { Renderer_Shader::depth_of_field_prefilter_c,            RHI_Shader_Type::Compute, "depth_of_field.hlsl", RHI_Vertex_Type::Max, "DOF_PREFILTER" },
            { Renderer_Shader::depth_of_field_mip_c,                  RHI_Shader_Type::Compute, "depth_of_field.hlsl", RHI_Vertex_Type::Max, "DOF_MIP" },
            { Renderer_Shader::depth_of_field_tile_c,                 RHI_Shader_Type::Compute, "depth_of_field.hlsl", RHI_Vertex_Type::Max, "DOF_TILE" },
            { Renderer_Shader::depth_of_field_gather_c,               RHI_Shader_Type::Compute, "depth_of_field.hlsl", RHI_Vertex_Type::Max, "DOF_GATHER" },
            { Renderer_Shader::depth_of_field_c,                      RHI_Shader_Type::Compute, "depth_of_field.hlsl"                                                        },
            { Renderer_Shader::variable_rate_shading_c,               RHI_Shader_Type::Compute, "variable_rate_shading.hlsl"                                                 },
            { Renderer_Shader::blit_c,                                RHI_Shader_Type::Compute, "blit.hlsl"                                                                  },
            { Renderer_Shader::xr_mirror_c,                           RHI_Shader_Type::Compute, "blit.hlsl",                                  RHI_Vertex_Type::Max, "XR_MIRROR" },
            { Renderer_Shader::video_nv12_c,                          RHI_Shader_Type::Compute, "blit.hlsl",                                  RHI_Vertex_Type::Max, "VIDEO_NV12" },
            // indirect draw
            { Renderer_Shader::instance_cull_c,                       RHI_Shader_Type::Compute, "instance_cull.hlsl"                                                         },
            { Renderer_Shader::indirect_cull_c,                       RHI_Shader_Type::Compute, "indirect_cull.hlsl"                                                         },
            { Renderer_Shader::indirect_cull_triangle_c,              RHI_Shader_Type::Compute, "indirect_cull_triangle.hlsl"                                                },
            { Renderer_Shader::water_visibility_c,                    RHI_Shader_Type::Compute, "water_visibility.hlsl"                                                      },
            { Renderer_Shader::cull_phase_c,                          RHI_Shader_Type::Compute, "cull_phase.hlsl"                                                            },
            { Renderer_Shader::gbuffer_indirect_v,                    RHI_Shader_Type::Vertex,  "g_buffer_vertex.hlsl",                       RHI_Vertex_Type::Max, "INDIRECT_DRAW" },
            { Renderer_Shader::gbuffer_indirect_p,                    RHI_Shader_Type::Pixel,   "g_buffer.hlsl",                              RHI_Vertex_Type::Max, "INDIRECT_DRAW"        },
            { Renderer_Shader::gbuffer_impostor_p,                    RHI_Shader_Type::Pixel,   "g_buffer.hlsl",                              RHI_Vertex_Type::Max, "INDIRECT_DRAW", true, false, "IMPOSTOR_SPECIALIZED" },
            { Renderer_Shader::gbuffer_alpha_p,                       RHI_Shader_Type::Pixel,   "g_buffer.hlsl",                              RHI_Vertex_Type::Max, "INDIRECT_DRAW", true, false, "ALPHA_SPECIALIZED" },
            { Renderer_Shader::depth_prepass_indirect_v,              RHI_Shader_Type::Vertex,  "depth_prepass.hlsl",                         RHI_Vertex_Type::Max, "INDIRECT_DRAW"        },
            { Renderer_Shader::depth_prepass_indirect_alpha_test_p,   RHI_Shader_Type::Pixel,   "depth_prepass.hlsl"                                                         },
            { Renderer_Shader::depth_prepass_mesh_alpha_p,            RHI_Shader_Type::Pixel,   "depth_prepass.hlsl",                         RHI_Vertex_Type::Max, "DEPTH_MESH_ALPHA", true, false, nullptr, true },
            { Renderer_Shader::meshlet_mesh_m,                        RHI_Shader_Type::MeshShader,    "meshlet_mesh.hlsl",                          RHI_Vertex_Type::Max, nullptr, true, false, nullptr, true },
            { Renderer_Shader::grass_mesh_m,                          RHI_Shader_Type::MeshShader,    "grass_mesh.hlsl",                            RHI_Vertex_Type::Max, nullptr, true, false, nullptr, true },
            { Renderer_Shader::meshlet_mesh_depth_m,                  RHI_Shader_Type::MeshShader,    "meshlet_mesh_depth.hlsl",                    RHI_Vertex_Type::Max, nullptr, true, false, nullptr, true },
            { Renderer_Shader::meshlet_mesh_depth_alpha_m,            RHI_Shader_Type::MeshShader,    "meshlet_mesh_depth.hlsl",                    RHI_Vertex_Type::Max, "DEPTH_ALPHA", true, false, nullptr, true },
            { Renderer_Shader::meshlet_mesh_visibility_m,             RHI_Shader_Type::MeshShader,    "meshlet_mesh_depth.hlsl",                    RHI_Vertex_Type::Max, "VISIBILITY_PASS", true, false, nullptr, true },
            { Renderer_Shader::meshlet_mesh_visibility_alpha_m,       RHI_Shader_Type::MeshShader,    "meshlet_mesh_depth.hlsl",                    RHI_Vertex_Type::Max, "VISIBILITY_ALPHA", true, false, nullptr, true },
            { Renderer_Shader::impostor_mesh_m,                       RHI_Shader_Type::MeshShader,    "impostor_mesh.hlsl",                         RHI_Vertex_Type::Max, nullptr, true, false, nullptr, true },
            { Renderer_Shader::impostor_mesh_depth_m,                 RHI_Shader_Type::MeshShader,    "impostor_mesh.hlsl",                         RHI_Vertex_Type::Max, "DEPTH_ONLY", true, false, nullptr, true },
            { Renderer_Shader::impostor_mesh_visibility_m,            RHI_Shader_Type::MeshShader,    "impostor_mesh.hlsl",                         RHI_Vertex_Type::Max, "VISIBILITY_PASS", true, false, nullptr, true },
            { Renderer_Shader::visibility_opaque_p,                   RHI_Shader_Type::Pixel,   "depth_prepass.hlsl",                         RHI_Vertex_Type::Max, "VISIBILITY_OPAQUE", true, false, nullptr, true },
            { Renderer_Shader::visibility_alpha_p,                    RHI_Shader_Type::Pixel,   "depth_prepass.hlsl",                         RHI_Vertex_Type::Max, "VISIBILITY_ALPHA", true, false, nullptr, true },
            { Renderer_Shader::visibility_classify_c,                 RHI_Shader_Type::Compute,       "visibility_classify.hlsl",                   RHI_Vertex_Type::Max, nullptr, true, false, nullptr, true },
            { Renderer_Shader::visibility_resolve_opaque_c,           RHI_Shader_Type::Compute,       "visibility_resolve.hlsl",                    RHI_Vertex_Type::Max, nullptr, true, false, nullptr, true },
            { Renderer_Shader::visibility_resolve_opaque_standard_c,  RHI_Shader_Type::Compute,       "visibility_resolve.hlsl",                    RHI_Vertex_Type::Max, "MATERIAL_BIN_STANDARD", true, false, nullptr, true },
            { Renderer_Shader::visibility_resolve_opaque_terrain_c,   RHI_Shader_Type::Compute,       "visibility_resolve.hlsl",                    RHI_Vertex_Type::Max, "MATERIAL_BIN_TERRAIN", true, false, nullptr, true },
            { Renderer_Shader::visibility_resolve_opaque_road_c,      RHI_Shader_Type::Compute,       "visibility_resolve.hlsl",                    RHI_Vertex_Type::Max, "MATERIAL_BIN_ROAD", true, false, nullptr, true },
            { Renderer_Shader::visibility_resolve_alpha_c,            RHI_Shader_Type::Compute,       "visibility_resolve.hlsl",                    RHI_Vertex_Type::Max, "ALPHA_SPECIALIZED", true, false, nullptr, true },
            { Renderer_Shader::visibility_resolve_impostor_c,         RHI_Shader_Type::Compute,       "visibility_resolve.hlsl",                    RHI_Vertex_Type::Max, "IMPOSTOR_SPECIALIZED", true, false, nullptr, true },
            { Renderer_Shader::meshlet_visualize_m,                   RHI_Shader_Type::MeshShader, "meshlet_mesh.hlsl", RHI_Vertex_Type::Max, "MESHLET_VISUALIZE", true, false, nullptr, true },
            { Renderer_Shader::meshlet_visualize_v,                   RHI_Shader_Type::Vertex,  "meshlet_visualize.hlsl"                                                     },
            { Renderer_Shader::meshlet_visualize_p,                   RHI_Shader_Type::Pixel,   "meshlet_visualize.hlsl"                                                     },

            // misc
            { Renderer_Shader::icon_v,                                RHI_Shader_Type::Vertex,  "icon.hlsl",                                  RHI_Vertex_Type::PosUv         },
            { Renderer_Shader::icon_p,                                RHI_Shader_Type::Pixel,   "icon.hlsl"                                                                  },
            { Renderer_Shader::dithering_c,                           RHI_Shader_Type::Compute, "dithering.hlsl"                                                             },
            { Renderer_Shader::reflections_apply_c,                   RHI_Shader_Type::Compute, "reflections_apply.hlsl"                                                     },
            { Renderer_Shader::reflections_ssr_c,                     RHI_Shader_Type::Compute, "reflections_ssr.hlsl"                                                       },
            { Renderer_Shader::reflections_ssr_snapshot_c,            RHI_Shader_Type::Compute, "reflections_ssr.hlsl",                       RHI_Vertex_Type::Max, "SSR_SNAPSHOT" },
            { Renderer_Shader::auto_exposure_c,                       RHI_Shader_Type::Compute, "auto_exposure.hlsl"                                                         },
            { Renderer_Shader::local_exposure_c,                      RHI_Shader_Type::Compute, "local_exposure.hlsl"                                                        },
            { Renderer_Shader::preview_studio_c,                      RHI_Shader_Type::Compute, "preview_studio.hlsl"                                                        },

            // ray tracing, only compiled when supported
            { Renderer_Shader::reflections_ray_generation_r,          RHI_Shader_Type::RayGeneration, "reflections_trace.hlsl",               RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::ray_miss_r,                            RHI_Shader_Type::RayMiss,       "ray_hit.hlsl",                         RHI_Vertex_Type::Max, nullptr, true, true },
            { Renderer_Shader::ray_hit_r,                             RHI_Shader_Type::RayHit,        "ray_hit.hlsl",                         RHI_Vertex_Type::Max, nullptr, true, true },
            { Renderer_Shader::reflections_shade_c,                   RHI_Shader_Type::Compute,       "reflections_shade.hlsl",               RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::shadows_ray_generation_r,              RHI_Shader_Type::RayGeneration, "ray_traced_shadows.hlsl",              RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::ray_traced_shadows_fill_c,             RHI_Shader_Type::Compute,       "ray_traced_shadows_fill.hlsl",         RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::nrd_pack_shadows_c,                    RHI_Shader_Type::Compute,       "nrd_pack_shadows.hlsl",                RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::nrd_unpack_shadows_c,                  RHI_Shader_Type::Compute,       "nrd_unpack_shadows.hlsl",              RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::path_tracing_sky_c,                  RHI_Shader_Type::Compute,       "path_tracing.hlsl",                    RHI_Vertex_Type::Max, "PATH_TRACING_SKY_ONLY",       true,  true },
            { Renderer_Shader::path_tracing_c,                      RHI_Shader_Type::Compute,       "path_tracing.hlsl",                    RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::path_tracing_guided_c,                   RHI_Shader_Type::Compute,       "path_tracing.hlsl",                    RHI_Vertex_Type::Max, "PATH_TRACING_GUIDES",         true,  true },
            { Renderer_Shader::path_tracing_nrd_resolve_c,              RHI_Shader_Type::Compute,       "path_tracing_nrd_resolve.hlsl",        RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::rt_gi_probe_place_c,                   RHI_Shader_Type::Compute,       "rt_gi_probe_place.hlsl",               RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::rt_gi_probe_trace_c,                   RHI_Shader_Type::Compute,       "rt_gi_probe_trace.hlsl",               RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::rt_gi_probe_filter_c,                  RHI_Shader_Type::Compute,       "rt_gi_probe_filter.hlsl",              RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::rt_gi_integrate_c,                     RHI_Shader_Type::Compute,       "rt_gi_integrate.hlsl",                 RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::rt_gi_temporal_c,                      RHI_Shader_Type::Compute,       "rt_gi_temporal.hlsl",                  RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::rt_gi_denoise_c,                       RHI_Shader_Type::Compute,       "rt_gi_denoise.hlsl",                   RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::split_rc_reset_c,                         RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_RESET",                true,  true },
            { Renderer_Shader::split_rc_clear_c,                         RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_CLEAR",                true,  true },
            { Renderer_Shader::split_rc_rebuild_c,                       RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_REBUILD",              true,  true },
            { Renderer_Shader::split_rc_gather_c,                        RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_GATHER",               true,  true },
            { Renderer_Shader::split_rc_fill_c,                          RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_FILL",                 true,  true },
            { Renderer_Shader::split_rc_mark_c,                          RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_MARK",                 true,  true },
            { Renderer_Shader::split_rc_parent_c,                        RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_PARENT",               true,  true },
            { Renderer_Shader::split_rc_count_c,                         RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_COUNT",                true,  true },
            { Renderer_Shader::split_rc_sum_c,                           RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_SUM",                  true,  true },
            { Renderer_Shader::split_rc_offsets_c,                       RHI_Shader_Type::Compute,       "split_rc_probes.hlsl",               RHI_Vertex_Type::Max, "RC_OFFSETS",              true,  true },
            { Renderer_Shader::split_rc_secondary_c,                     RHI_Shader_Type::Compute,       "split_rc_trace.hlsl",                RHI_Vertex_Type::Max, "RC_SECONDARY",            true,  true },
            { Renderer_Shader::split_rc_trace_secondary_c,               RHI_Shader_Type::Compute,       "split_rc_trace.hlsl",                RHI_Vertex_Type::Max, "RC_TRACE_SECONDARY",      true,  true },
            { Renderer_Shader::split_rc_trace_c,                         RHI_Shader_Type::Compute,       "split_rc_trace.hlsl",                RHI_Vertex_Type::Max, "RC_TRACE",                true,  true },
            { Renderer_Shader::split_rc_merge_c,                         RHI_Shader_Type::Compute,       "split_rc_merge.hlsl",                RHI_Vertex_Type::Max, "RC_MERGE",                true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_atlas_c,                         RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_ATLAS",                true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_contact_c,                       RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_CONTACT",              true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_contact_grid_c,                  RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_CONTACT_GRID",         true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_contact_resolve_c,               RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_CONTACT_RESOLVE",      true,  true },
            { Renderer_Shader::split_rc_contact_edge_c,                  RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_CONTACT_EDGE",         true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_ggx_grid_c,                      RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_GGX_GRID",             true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_ggx_resolve_c,                   RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_GGX_RESOLVE",          true,  true },
            { Renderer_Shader::split_rc_ggx_edge_c,                      RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_GGX_EDGE",             true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_ggx_grid_no_contact_c,           RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_GGX_GRID_NO_CONTACT",  true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_ggx_edge_no_contact_c,           RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_GGX_EDGE_NO_CONTACT",  true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_preview_c,                       RHI_Shader_Type::Compute,       "split_rc_gather.hlsl",               RHI_Vertex_Type::Max, "RC_PREVIEW",              true,  true, "SP_WAVE32" },
            { Renderer_Shader::split_rc_diagnostic_c,                    RHI_Shader_Type::Compute,       "split_rc_diagnostic.hlsl",           RHI_Vertex_Type::Max, "RC_DIAGNOSTIC",           true,  true },
            { Renderer_Shader::restir_pt_ray_generation_r,            RHI_Shader_Type::RayGeneration, "restir_pt.hlsl",                       RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::restir_pt_temporal_c,                  RHI_Shader_Type::Compute,       "restir_pt_temporal.hlsl",              RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::restir_pt_spatial_shift_c,             RHI_Shader_Type::Compute,       "restir_pt_spatial_shift.hlsl",         RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::restir_pt_spatial_c,                   RHI_Shader_Type::Compute,       "restir_pt_spatial.hlsl",               RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::restir_pt_light_tiles_c,               RHI_Shader_Type::Compute,       "restir_pt_light_tiles.hlsl",           RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::restir_pt_environment_rows_c,          RHI_Shader_Type::Compute,       "restir_pt_environment.hlsl",           RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::restir_pt_environment_marginal_c,      RHI_Shader_Type::Compute,       "restir_pt_environment.hlsl",           RHI_Vertex_Type::Max, "ENV_MARGINAL",                true,  true },
            { Renderer_Shader::restir_pt_duplication_c,               RHI_Shader_Type::Compute,       "restir_pt_duplication.hlsl",           RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::restir_pt_nrd_pack_c,                  RHI_Shader_Type::Compute,       "restir_pt_nrd_pack.hlsl",            RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::restir_pt_nrd_unpack_c,                RHI_Shader_Type::Compute,       "restir_pt_nrd_unpack.hlsl",          RHI_Vertex_Type::Max, nullptr,                       true,  true },
            { Renderer_Shader::restir_pt_repair_c,                    RHI_Shader_Type::Compute,       "restir_pt_repair.hlsl",              RHI_Vertex_Type::Max, nullptr,                       true,  true },

            // wind field
            { Renderer_Shader::wind_field_c,                          RHI_Shader_Type::Compute, "wind_field.hlsl"                                                                                    },

            // water on the occupied car
            { Renderer_Shader::car_rain_clear_c,                      RHI_Shader_Type::Compute, "car_rain.hlsl",                              RHI_Vertex_Type::Max, "CLEAR"                          },
            { Renderer_Shader::car_rain_simulate_c,                   RHI_Shader_Type::Compute, "car_rain.hlsl",                              RHI_Vertex_Type::Max, "SIMULATE"                       },
            { Renderer_Shader::car_rain_wipe_c,                       RHI_Shader_Type::Compute, "car_rain.hlsl",                              RHI_Vertex_Type::Max, "RAIN_WIPE"                      },
            { Renderer_Shader::car_rain_spawn_c,                      RHI_Shader_Type::Compute, "car_rain.hlsl",                              RHI_Vertex_Type::Max, "SPAWN"                          },
            { Renderer_Shader::car_rain_spatial_c,                    RHI_Shader_Type::Compute, "car_rain.hlsl",                              RHI_Vertex_Type::Max, "RAIN_SPATIAL" },
            { Renderer_Shader::car_dirt_erode_c,                      RHI_Shader_Type::Compute, "car_dirt.hlsl",                              RHI_Vertex_Type::Max, "CAR_ERODE"                      },
            { Renderer_Shader::car_dirt_deposit_c,                    RHI_Shader_Type::Compute, "car_dirt.hlsl",                              RHI_Vertex_Type::Max, "CAR_DEPOSIT"                    },

            // fft ocean
            { Renderer_Shader::ocean_spectrum_init_c,                 RHI_Shader_Type::Compute, "ocean/ocean_spectrum.hlsl",                  RHI_Vertex_Type::Max, "INIT"                           },
            { Renderer_Shader::ocean_spectrum_update_c,               RHI_Shader_Type::Compute, "ocean/ocean_spectrum.hlsl",                  RHI_Vertex_Type::Max, "UPDATE"                         },
            { Renderer_Shader::ocean_fft_c,                           RHI_Shader_Type::Compute, "ocean/ocean_fft.hlsl"                                                       },
            { Renderer_Shader::ocean_assemble_c,                      RHI_Shader_Type::Compute, "ocean/ocean_assemble.hlsl"                                                                          },

            // gpu-driven particles
            { Renderer_Shader::particle_emit_c,                       RHI_Shader_Type::Compute, "particles.hlsl",                             RHI_Vertex_Type::Max, "EMIT"                           },
            { Renderer_Shader::particle_simulate_c,                   RHI_Shader_Type::Compute, "particles.hlsl",                             RHI_Vertex_Type::Max, "SIMULATE"                       },
            { Renderer_Shader::particle_render_v,                     RHI_Shader_Type::Vertex,  "particles.hlsl",                             RHI_Vertex_Type::Max, "RENDER"                         },
            { Renderer_Shader::particle_render_p,                     RHI_Shader_Type::Pixel,   "particles.hlsl",                             RHI_Vertex_Type::Max, "RENDER"                         },
            { Renderer_Shader::particle_vapor_p,                      RHI_Shader_Type::Pixel,   "particles.hlsl",                             RHI_Vertex_Type::Max, "RENDER", true, false, "LIT_VAPOR" },
            { Renderer_Shader::particle_vapor_rate_c,                 RHI_Shader_Type::Compute, "variable_rate_shading.hlsl",                 RHI_Vertex_Type::Max, "VAPOR_RATE"                     },
            { Renderer_Shader::particle_volume_clear_c,                RHI_Shader_Type::Compute, "particles_volumetric.hlsl",                  RHI_Vertex_Type::Max, "VOLUME_CLEAR"                   },
            { Renderer_Shader::particle_volume_splat_c,                RHI_Shader_Type::Compute, "particles_volumetric.hlsl",                  RHI_Vertex_Type::Max, "VOLUME_SPLAT"                   },
            { Renderer_Shader::particle_volume_resolve_c,              RHI_Shader_Type::Compute, "particles_volumetric.hlsl",                  RHI_Vertex_Type::Max, "VOLUME_RESOLVE"                 },
            { Renderer_Shader::particle_volume_composite_c,            RHI_Shader_Type::Compute, "particles_volumetric.hlsl",                  RHI_Vertex_Type::Max, "VOLUME_COMPOSITE"               },
            { Renderer_Shader::particle_fluid_advect_c,               RHI_Shader_Type::Compute, "particles_fluid.hlsl",                       RHI_Vertex_Type::Max, "FLUID_ADVECT"                   },
            { Renderer_Shader::particle_fluid_vorticity_c,            RHI_Shader_Type::Compute, "particles_fluid.hlsl",                       RHI_Vertex_Type::Max, "FLUID_VORTICITY"                },
            { Renderer_Shader::particle_fluid_confine_c,              RHI_Shader_Type::Compute, "particles_fluid.hlsl",                       RHI_Vertex_Type::Max, "FLUID_CONFINE"                  },
            { Renderer_Shader::particle_fluid_divergence_c,           RHI_Shader_Type::Compute, "particles_fluid.hlsl",                       RHI_Vertex_Type::Max, "FLUID_DIVERGENCE"               },
            { Renderer_Shader::particle_fluid_pressure_c,             RHI_Shader_Type::Compute, "particles_fluid.hlsl",                       RHI_Vertex_Type::Max, "FLUID_PRESSURE"                 },
            { Renderer_Shader::particle_fluid_project_c,              RHI_Shader_Type::Compute, "particles_fluid.hlsl",                       RHI_Vertex_Type::Max, "FLUID_PROJECT"                  },

            // gpu procedural grass
            { Renderer_Shader::grass_populate_c,                      RHI_Shader_Type::Compute, "grass_populate.hlsl"                                                                              },
            { Renderer_Shader::grass_interaction_c,                   RHI_Shader_Type::Compute, "grass_interaction.hlsl"                                                                           },
            { Renderer_Shader::vegetation_interaction_c,              RHI_Shader_Type::Compute, "vegetation_interaction.hlsl"                                                                      },
            { Renderer_Shader::grass_indirect_args_c,                 RHI_Shader_Type::Compute, "grass_indirect_args.hlsl"                                                                         },
            { Renderer_Shader::grass_blade_prepare_c,                 RHI_Shader_Type::Compute, "grass_blade_prepare.hlsl",                   RHI_Vertex_Type::Max, nullptr, true, false, nullptr, true },
            { Renderer_Shader::grass_gbuffer_v,                       RHI_Shader_Type::Vertex,  "grass_vertex.hlsl",                          RHI_Vertex_Type::PosUvNorTan   },
            { Renderer_Shader::grass_blade_v,                         RHI_Shader_Type::Vertex,  "grass_vertex.hlsl",                          RHI_Vertex_Type::PosUvNorTan, "GRASS_SPECIALIZED" },
            { Renderer_Shader::grass_gbuffer_p,                       RHI_Shader_Type::Pixel,   "g_buffer.hlsl",                              RHI_Vertex_Type::Max, "GRASS_SPECIALIZED" },

        };

        const auto reflection_shaders = RHI_VendorTechnology::Reflections_GetShaders();
        static_assert(size(table) + size(distant_shadow_shaders) + reflection_shaders.size() == static_cast<size_t>(Renderer_Shader::max));
        for (const auto& shader : reflection_shaders)
        {
            if (shader.file && group == ShaderGroup::Core)
                compile_shader(shader.slot, RHI_Shader_Type::Compute, sd + shader.file, true, RHI_Vertex_Type::Max, shader.define, rt);
        }

        for (const ShaderEntry& e : table)
        {
            if (get_shader_group(e.id) != group)
            {
                continue;
            }
            if (e.id >= Renderer_Shader::virtual_shadow_reset_c && e.id <= Renderer_Shader::virtual_shadow_light_standard_c &&
                !RHI_Device::Caps().shader_clip_distance)
            {
                continue;
            }
            if (e.id >= Renderer_Shader::split_rc_reset_c && e.id <= Renderer_Shader::split_rc_diagnostic_c && !SupportsSplitRc())
            {
                continue;
            }
            if (e.rt_only && !rt)
            {
                continue;
            }
            // Ray tracing replaces the screen space reflections.
            if (rt && (e.id == Renderer_Shader::reflections_ssr_c || e.id == Renderer_Shader::reflections_ssr_snapshot_c))
            {
                continue;
            }
            if (e.ms_only && !ms)
            {
                continue;
            }
            // The GPU shadow list uses firstInstance to address its visible instances.
            if (!RHI_Device::Caps().shader_base_instance &&
                (e.id == Renderer_Shader::depth_light_gpu_v || e.id == Renderer_Shader::shadow_cull_clear_c ||
                 e.id == Renderer_Shader::shadow_cull_c || e.id == Renderer_Shader::shadow_cull_args_c))
            {
                continue;
            }
            if ((e.stage == RHI_Shader_Type::Hull || e.stage == RHI_Shader_Type::Domain) && !RHI_Device::Caps().tessellation)
            {
                continue;
            }
            // the tlas declaration in common_resources.hlsl is gated behind this define so that modules
            // built for devices without ray tracing never carry the spir-v ray query capability
            const bool needs_ray_tracing_define =
                e.rt_only ||
                e.id == Renderer_Shader::particle_simulate_c ||
                e.id == Renderer_Shader::particle_fluid_advect_c ||
                e.id == Renderer_Shader::particle_render_v ||
                e.id == Renderer_Shader::particle_render_p ||
                e.id == Renderer_Shader::particle_vapor_p ||
                e.id == Renderer_Shader::particle_volume_composite_c ||
                e.id == Renderer_Shader::fog_sky_visibility_c ||
                e.id == Renderer_Shader::fog_inject_c ||
                e.id == Renderer_Shader::light_c ||
                e.id == Renderer_Shader::light_standard_c ||
                e.id == Renderer_Shader::reflections_apply_c ||
                e.id == Renderer_Shader::transparent_p;
            compile_shader(e.id, e.stage, sd + e.file, e.async, e.vtype, e.define, rt && needs_ray_tracing_define, e.define2);
        }
    }

    void Renderer::CreateFonts()
    {
        const string dir_font = ResourceCache::GetResourceDirectory(ResourceDirectory::Fonts) + "/";

        const float dpi_scale = Window::GetDpiScale();
        auto size = [dpi_scale](const float points)
        {
            return static_cast<uint32_t>(points * dpi_scale + 0.5f);
        };

        const Color white = Color(0.9f, 0.9f, 0.9f, 1.0f);
        fonts[static_cast<uint32_t>(Renderer_Font::Standard)]     = make_shared<Font>(dir_font + "OpenSans/OpenSans-Medium.ttf", size(10.0f), white);

        // the performance overlay sits on its own panel, so its fonts skip the outline and stay crisp
        fonts[static_cast<uint32_t>(Renderer_Font::OverlaySmall)] = make_shared<Font>(dir_font + "Inter/Inter-Regular.ttf",  size(8.0f),  white, Font_Outline_None);
        fonts[static_cast<uint32_t>(Renderer_Font::Overlay)]      = make_shared<Font>(dir_font + "Inter/Inter-SemiBold.ttf", size(10.0f), white, Font_Outline_None);
        fonts[static_cast<uint32_t>(Renderer_Font::OverlayLarge)] = make_shared<Font>(dir_font + "Inter/Inter-SemiBold.ttf", size(22.0f), white, Font_Outline_None);

        // sequencer titles draw into the output image and scale with its height, the atlases are rasterized
        // at twice their 1080p size (points, 96 dpi) so they only ever scale down and stay sharp up to 4k
        fonts[static_cast<uint32_t>(Renderer_Font::CinematicSmall)]    = make_shared<Font>(dir_font + "Inter/Inter-Regular.ttf",  60,  Color::standard_white, Font_Outline_None);
        fonts[static_cast<uint32_t>(Renderer_Font::CinematicLarge)]    = make_shared<Font>(dir_font + "Inter/Inter-SemiBold.ttf", 126, Color::standard_white, Font_Outline_None);
        fonts[static_cast<uint32_t>(Renderer_Font::CinematicLabel)]    = make_shared<Font>(dir_font + "Inter/Inter-SemiBold.ttf", 36,  Color::standard_white, Font_Outline_None);
        fonts[static_cast<uint32_t>(Renderer_Font::CinematicHeadline)] = make_shared<Font>(dir_font + "Inter/Inter-SemiBold.ttf", 81,  Color::standard_white, Font_Outline_None);
    }

    void Renderer::CreateStandardMeshes()
    {
        using VertexVec = vector<RHI_Vertex_PosTexNorTan>;
        using IndexVec  = vector<uint32_t>;

        struct MeshDef
        {
            MeshType type;
            void (*generate)(VertexVec*, IndexVec*);
            const char* name;
        };

        // wrappers to bind default arguments for functions with extra parameters
        auto gen_sphere   = [](VertexVec* v, IndexVec* i) { geometry_generation::generate_sphere(v, i, 1.0f, 96, 48);   };
        auto gen_cylinder = [](VertexVec* v, IndexVec* i) { geometry_generation::generate_cylinder(v, i); };
        auto gen_cone     = [](VertexVec* v, IndexVec* i) { geometry_generation::generate_cone(v, i);     };

        const MeshDef defs[] =
        {
            { MeshType::Cube,     geometry_generation::generate_cube, "standard_cube"     },
            { MeshType::Quad,     geometry_generation::generate_quad, "standard_quad"     },
            { MeshType::Sphere,   +gen_sphere,                        "standard_sphere"   },
            { MeshType::Cylinder, +gen_cylinder,                      "standard_cylinder" },
            { MeshType::Cone,     +gen_cone,                          "standard_cone"     },
        };

        const string project_directory = ResourceCache::GetProjectDirectory();
        for (const MeshDef& def : defs)
        {
            shared_ptr<Mesh> mesh = make_shared<Mesh>();
            VertexVec vertices;
            IndexVec indices;

            def.generate(&vertices, &indices);
            mesh->SetResourceFilePath(project_directory + def.name + EXTENSION_MESH);
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
            mesh->AddGeometry(vertices, indices);
            mesh->SetType(def.type);
            mesh->CreateGpuBuffers();

            standard_meshes[static_cast<uint8_t>(def.type)] = mesh;
        }

    }

    void Renderer::ResetWorldGeometry()
    {
        // The global geometry arena is append-only within a world. Keeping it
        // across loads retains every old road, terrain tile and instance, until
        // packed meshlet offsets overflow. Only renderer-owned primitives survive
        // world teardown; rebuild them against the empty arena.
        RHI_Device::QueueWaitAll();
        standard_meshes.fill(nullptr);
        GeometryBuffer::Shutdown();
        CreateStandardMeshes();
    }

    void Renderer::CreateStandardTextures()
    {
        const string dir_texture = ResourceCache::GetResourceDirectory(ResourceDirectory::Textures) + "/";
        const string dir_icon    = ResourceCache::GetResourceDirectory(ResourceDirectory::Icons) + "/";
        const string dir_shaders = ResourceCache::GetResourceDirectory(ResourceDirectory::Shaders) + "/";

        struct TexDef
        {
            Renderer_StandardTexture id;
            string path;
        };

        const TexDef file_textures[] =
        {
            { Renderer_StandardTexture::Noise_perlin,             dir_texture + "noise_perlin.png"       },
            { Renderer_StandardTexture::Noise_blue,               dir_texture + "noise_blue_0.png"       },
            { Renderer_StandardTexture::Gizmo_light_directional,  dir_icon + "light_directional.png"     },
            { Renderer_StandardTexture::Gizmo_light_point,        dir_icon + "light_point.png"           },
            { Renderer_StandardTexture::Gizmo_light_spot,         dir_icon + "light_spot.png"            },
            { Renderer_StandardTexture::Gizmo_audio_source,       dir_icon + "audio.png"                 },
            { Renderer_StandardTexture::Gizmo_camera,             dir_icon + "camera.png"                },
            { Renderer_StandardTexture::Gizmo_particle,           dir_icon + "particle.png"              },
            { Renderer_StandardTexture::Gizmo_physics,            dir_icon + "physics.png"               },
            { Renderer_StandardTexture::Gizmo_volume,             dir_icon + "volume.png"                },
            { Renderer_StandardTexture::Gizmo_script,             dir_icon + "script.png"                },
            { Renderer_StandardTexture::Gizmo_spline,             dir_icon + "spline.png"                },
            { Renderer_StandardTexture::Gizmo_spline_follower,    dir_icon + "spline_follower.png"       },
            { Renderer_StandardTexture::Gizmo_terrain,            dir_icon + "terrain.png"               },
            { Renderer_StandardTexture::Gizmo_skid_marks,         dir_icon + "skid_marks.png"            },
            { Renderer_StandardTexture::Gizmo_water,              dir_icon + "water.png"                 },
            { Renderer_StandardTexture::Gizmo_traffic,            dir_icon + "traffic.png"               },
            { Renderer_StandardTexture::Gizmo_pedestrians,        dir_icon + "pedestrians.png"           },
            { Renderer_StandardTexture::Gizmo_spawn_point,        dir_icon + "spawn_point.png"           },
            { Renderer_StandardTexture::Gizmo_car_reset,          dir_icon + "car_reset.png"             },
            { Renderer_StandardTexture::Gizmo_text_3d,            dir_icon + "text_3d.png"               },
            { Renderer_StandardTexture::Gizmo_animator,           dir_icon + "animator.png"              },
            { Renderer_StandardTexture::Gizmo_ragdoll,            dir_icon + "ragdoll.png"               },
            { Renderer_StandardTexture::Checkerboard,             dir_texture + "no_texture.png"         },
        };

        // decode and upload file textures in parallel, ImmediateExecution is mutexed per queue
        const uint32_t tex_count = static_cast<uint32_t>(sizeof(file_textures) / sizeof(file_textures[0]));
        ThreadPool::ParallelLoop([&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                at(standard_textures, file_textures[i].id) = make_shared<RHI_Texture>(file_textures[i].path);
            }
        }, tex_count);

        // solid 1x1 textures
        {
            auto create_solid_texture = [](const char* name, std::byte r, std::byte g, std::byte b, std::byte a)
            {
                std::vector<RHI_Texture_Mip>   mips   = { RHI_Texture_Mip{std::vector<std::byte>{r, g, b, a}} };
                std::vector<RHI_Texture_Slice> slices  = { RHI_Texture_Slice{mips} };
                return make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, 1, 1, 1, 1, RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Srv | RHI_Texture_Uav, name, slices);
            };

            at(standard_textures, Renderer_StandardTexture::Black) = create_solid_texture("black_texture", std::byte{0},   std::byte{0},   std::byte{0},   std::byte{255});
            at(standard_textures, Renderer_StandardTexture::White) = create_solid_texture("white_texture", std::byte{255}, std::byte{255}, std::byte{255}, std::byte{255});
        }

        // Optional project scans. Keep the layer order in sync with common_car_dirt.hlsl.
        // Both maps use all four channels, including AO and height in alpha. The RHI
        // builds separate mip chains per slice and the shader decodes sRGB on color only.
        {
            constexpr array<const char*, 3> layers = { "dirt", "mud", "grass" };
            constexpr uint32_t size = 512;
            const string directory = string(ResourceCache::GetProjectDirectory()) + "surfaces/car_dirt/";
            auto load_array = [&](const char* name, const char* suffix, const array<uint8_t, 4>& neutral)
            {
                vector<RHI_Texture_Slice> slices(layers.size());
                ThreadPool::ParallelLoop([&](uint32_t start, uint32_t end)
                {
                    for (uint32_t i = start; i < end; ++i)
                    {
                        uint32_t w, h;
                        vector<uint8_t> pixels;
                        if (ImageImporter::LoadSdrRgba8(directory + layers[i] + suffix, w, h, pixels) && w == size && h == size)
                        {
                            auto& bytes = slices[i].mips.emplace_back().bytes;
                            bytes.resize(pixels.size());
                            memcpy(bytes.data(), pixels.data(), pixels.size());
                        }
                    }
                }, static_cast<uint32_t>(layers.size()));

                // A partial set cannot form a texture array. Keep all three layer indices valid.
                uint32_t extent = size;
                if (any_of(slices.begin(), slices.end(), [](const auto& slice) { return slice.mips.empty(); }))
                {
                    extent = 1;
                    RHI_Texture_Mip pixel;
                    pixel.bytes.resize(4);
                    memcpy(pixel.bytes.data(), neutral.data(), 4);
                    for (auto& slice : slices)
                        slice.mips = { pixel };
                }
                auto texture = make_shared<RHI_Texture>(RHI_Texture_Type::Type2DArray, extent, extent, static_cast<uint32_t>(layers.size()), 1,
                    RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Srv, name, move(slices));
                texture->ClearData();
                return texture;
            };
            at(standard_textures, Renderer_StandardTexture::Car_dirt_albedo) = load_array("car_dirt_albedo", "_color.png",  { 117, 117, 117, 255 });
            at(standard_textures, Renderer_StandardTexture::Car_dirt_detail) = load_array("car_dirt_detail", "_detail.png", { 128, 128, 204, 128 });
        }

        // yale bright star catalog, sorted into an angular grid for the night sky draw
        {
            const string stars_path = dir_shaders + "sky/stars.bin";
            ifstream file(stars_path, ios::binary);
            struct StarRaw
            {
                float dir_x, dir_y, dir_z;
                float col_r, col_g, col_b;
                float radius;
            };

            uint32_t magic = 0;
            uint32_t version = 0;
            uint32_t star_count = 0;
            vector<StarRaw> stars;
            if (file.is_open())
            {
                file.read(reinterpret_cast<char*>(&magic), sizeof(magic));
                file.read(reinterpret_cast<char*>(&version), sizeof(version));
                file.read(reinterpret_cast<char*>(&star_count), sizeof(star_count));
                if (magic == 0x52545353 && version == 1 && star_count > 0 && star_count < 100000)
                {
                    stars.resize(star_count);
                    file.read(reinterpret_cast<char*>(stars.data()), static_cast<streamsize>(star_count * sizeof(StarRaw)));
                }
            }

            constexpr uint32_t grid_w = 256;
            constexpr uint32_t grid_h = 128;
            vector<vector<uint32_t>> cells(grid_w * grid_h);
            auto direction_to_uv = [](float x, float y, float z) -> pair<float, float>
            {
                float u = 0.5f + atan2f(z, x) / (2.0f * pi);
                float v = 0.5f - asinf(clamp(y, -1.0f, 1.0f)) / pi;
                u = u - floorf(u);
                return { u, v };
            };

            for (uint32_t i = 0; i < static_cast<uint32_t>(stars.size()); i++)
            {
                const StarRaw& s = stars[i];
                auto [u, v] = direction_to_uv(s.dir_x, s.dir_y, s.dir_z);
                uint32_t cx = min(grid_w - 1u, static_cast<uint32_t>(u * grid_w));
                uint32_t cy = min(grid_h - 1u, static_cast<uint32_t>(v * grid_h));
                cells[cy * grid_w + cx].push_back(i);
            }

            vector<StarRaw> sorted;
            sorted.reserve(stars.size());
            vector<uint32_t> cell_offset(grid_w * grid_h, 0);
            vector<uint32_t> cell_count(grid_w * grid_h, 0);
            uint32_t running = 0;
            for (uint32_t c = 0; c < grid_w * grid_h; c++)
            {
                cell_offset[c] = running;
                cell_count[c]  = static_cast<uint32_t>(cells[c].size());
                for (uint32_t idx : cells[c])
                {
                    sorted.push_back(stars[idx]);
                }
                running += cell_count[c];
            }

            const uint32_t count = max(1u, static_cast<uint32_t>(sorted.size()));
            vector<std::byte> star_bytes(static_cast<size_t>(count) * 2u * 16u, std::byte{0});
            for (uint32_t i = 0; i < static_cast<uint32_t>(sorted.size()); i++)
            {
                const StarRaw& s = sorted[i];
                float row0[4] = { s.dir_x, s.dir_y, s.dir_z, s.radius };
                float row1[4] = { s.col_r, s.col_g, s.col_b, 0.0f };
                memcpy(star_bytes.data() + (static_cast<size_t>(i) * 16u), row0, 16);
                memcpy(star_bytes.data() + (static_cast<size_t>(count + i) * 16u), row1, 16);
            }

            vector<std::byte> grid_bytes(static_cast<size_t>(grid_w * grid_h) * 16u, std::byte{0});
            for (uint32_t c = 0; c < grid_w * grid_h; c++)
            {
                float cell[4];
                uint32_t offset = cell_offset[c];
                uint32_t count  = cell_count[c];
                memcpy(&cell[0], &offset, 4);
                memcpy(&cell[1], &count, 4);
                cell[2] = 0.0f;
                cell[3] = 0.0f;
                memcpy(grid_bytes.data() + static_cast<size_t>(c) * 16u, cell, 16);
            }

            {
                vector<RHI_Texture_Mip> mips = { RHI_Texture_Mip{ move(star_bytes) } };
                vector<RHI_Texture_Slice> slices = { RHI_Texture_Slice{ move(mips) } };
                at(standard_textures, Renderer_StandardTexture::Sky_stars) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D, count, sorted.empty() ? 1u : 2u, 1, 1,
                    RHI_Format::R32G32B32A32_Float, RHI_Texture_Srv, "sky_stars", slices);
            }
            {
                vector<RHI_Texture_Mip> mips = { RHI_Texture_Mip{ move(grid_bytes) } };
                vector<RHI_Texture_Slice> slices = { RHI_Texture_Slice{ move(mips) } };
                at(standard_textures, Renderer_StandardTexture::Sky_star_grid) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D, grid_w, grid_h, 1, 1,
                    RHI_Format::R32G32B32A32_Float, RHI_Texture_Srv, "sky_star_grid", slices);
            }

            if (!sorted.empty())
            {
                SP_LOG_INFO("loaded %u catalog stars for the night sky", static_cast<uint32_t>(sorted.size()));
            }
            else
            {
                SP_LOG_WARNING("night sky catalog missing or empty (%s)", stars_path.c_str());
            }
        }

        // cortao ambient occlusion tables for 16 rays, both hold raw integer bits behind unorm formats
        {
            auto load_table = [&dir_shaders](const char* file_name, size_t size)
            {
                vector<std::byte> bytes(size, std::byte{0});
                const string path = dir_shaders + "cortao/" + file_name;
                ifstream file(path, ios::binary);
                if (!file.is_open() || !file.read(reinterpret_cast<char*>(bytes.data()), static_cast<streamsize>(size)))
                {
                    SP_LOG_ERROR("cortao lookup table missing or truncated (%s), ambient occlusion will be absent", path.c_str());
                    fill(bytes.begin(), bytes.end(), std::byte{0});
                }
                return bytes;
            };

            // occluder ray masks per tangent space direction and radius, 24x24x16 r16
            {
                vector<RHI_Texture_Mip> mips     = { RHI_Texture_Mip{ load_table("occluder_lut_24x24x16_16_rays.bin", 24u * 24u * 16u * 2u) } };
                vector<RHI_Texture_Slice> slices = { RHI_Texture_Slice{ move(mips) } };
                at(standard_textures, Renderer_StandardTexture::Cortao_occluder_lut) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type3D, 24, 24, 16, 1,
                    RHI_Format::R16_Unorm, RHI_Texture_Srv, "cortao_occluder_lut", slices);
            }

            // tangent space bent normal xy as snorm bytes for each of the 65536 ray masks
            {
                vector<RHI_Texture_Mip> mips     = { RHI_Texture_Mip{ load_table("bent_normal_lut_16_rays.bin", 256u * 256u * 2u) } };
                vector<RHI_Texture_Slice> slices = { RHI_Texture_Slice{ move(mips) } };
                at(standard_textures, Renderer_StandardTexture::Cortao_bent_normal_lut) = make_shared<RHI_Texture>(
                    RHI_Texture_Type::Type2D, 256, 256, 1, 1,
                    RHI_Format::R8G8_Unorm, RHI_Texture_Srv, "cortao_bent_normal_lut", slices);
            }
        }
    }

    void Renderer::CreateStandardMaterials()
    {
        const string data_dir = string(ResourceCache::GetDataDirectory()) + "/";
        FileSystem::CreateDirectory_(data_dir);

        standard_material = make_shared<Material>();
        standard_material->SetPersistent(false);
        standard_material->SetResourceName("standard" + string(EXTENSION_MATERIAL));
        standard_material->SetProperty(MaterialProperty::TextureTilingX, 1.0f);
        standard_material->SetProperty(MaterialProperty::TextureTilingY, 1.0f);
        standard_material->SetProperty(MaterialProperty::ColorR,         1.0f);
        standard_material->SetProperty(MaterialProperty::ColorG,         1.0f);
        standard_material->SetProperty(MaterialProperty::ColorB,         1.0f);
        standard_material->SetProperty(MaterialProperty::ColorA,         1.0f);
        standard_material->SetProperty(MaterialProperty::WorldSpaceUv,   1.0f);
        standard_material->SetTexture(MaterialTextureType::Color,        Renderer::GetStandardTexture(Renderer_StandardTexture::Checkerboard));
    }

    void Renderer::DestroyResources()
    {
        // Pass-owned resources (including grass interaction fields/buffers) must
        // release their GPU allocations while the device and deletion queue live.
        m_pass_state.Reset();
        render_targets.fill(nullptr);
        shaders.fill(nullptr);
        samplers.fill(nullptr);
        standard_textures.fill(nullptr);
        standard_meshes.fill(nullptr);
        buffers.fill(nullptr);

        m_frame_resources.fill(FrameResource{});

        fonts.fill(nullptr);
        standard_material = nullptr;
    }

    void Renderer::CreateCarRainTargets(uint32_t width, uint32_t height, const float* surface)
    {
        const size_t texels = static_cast<size_t>(width) * height;

        vector<RHI_Texture_Slice> surface_slices(1);
        surface_slices[0].mips.resize(1);
        surface_slices[0].mips[0].bytes.resize(texels * sizeof(float));
        if (surface)
        {
            memcpy(surface_slices[0].mips[0].bytes.data(), surface, texels * sizeof(float));
        }
        else
        {
            vector<float> none(texels, 1.0e30f);
            memcpy(surface_slices[0].mips[0].bytes.data(), none.data(), texels * sizeof(float));
        }

        at(render_targets, Renderer_RenderTarget::car_rain_surface) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, RHI_Format::R32_Float, RHI_Texture_Srv, "car_rain_surface", move(surface_slices));
        // The reset kernel clears these in place, including independent soil and paint resets.
        auto create = [=](Renderer_RenderTarget target, RHI_Format format, const char* name)
        {
            at(render_targets, target) = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, width, height, 1, 1, format, RHI_Texture_Uav | RHI_Texture_Srv, name);
        };
#if defined(API_GRAPHICS_WEBGPU)
        // webgpu can not read and write a two channel float texture in place
        create(Renderer_RenderTarget::car_rain_micro, RHI_Format::R32G32B32A32_Float, "car_rain_micro");
#else
        create(Renderer_RenderTarget::car_rain_micro, RHI_Format::R32G32_Float, "car_rain_micro");
#endif
        create(Renderer_RenderTarget::car_rain_ids,   RHI_Format::R32_Uint, "car_rain_ids");
        create(Renderer_RenderTarget::car_dirt_color, RHI_Format::R32_Uint, "car_dirt_color");
        create(Renderer_RenderTarget::car_dirt_state, RHI_Format::R32_Uint, "car_dirt_state");
        create(Renderer_RenderTarget::car_dirt_wear,  RHI_Format::R32_Uint, "car_dirt_wear");
    }

    array<shared_ptr<RHI_Texture>, static_cast<uint32_t>(Renderer_RenderTarget::max)>& Renderer::GetRenderTargets()
    {
        return view_targets();
    }

    array<shared_ptr<RHI_Shader>, static_cast<uint32_t>(Renderer_Shader::max)>& Renderer::GetShaders()
    {
        return shaders;
    }

    array<shared_ptr<RHI_Buffer>, static_cast<uint32_t>(Renderer_Buffer::Max)>& Renderer::GetStructuredBuffers()
    {
        return buffers;
    }

    array<shared_ptr<RHI_Sampler>, static_cast<uint32_t>(Renderer_Sampler::Max)>& Renderer::GetSamplers()
    {
        static_assert(static_cast<uint32_t>(Renderer_Sampler::Max) == rhi_max_sampler_count);
        return samplers;
    }

    array<RHI_Texture*, rhi_max_array_size>& Renderer::GetBindlessMaterialTextures()
    {
        return m_bindless_textures;
    }

    RHI_Texture* Renderer::GetRenderTarget(const Renderer_RenderTarget type)
    {
        if (is_world_render_target(type))
        {
            return render_targets[static_cast<uint8_t>(type)].get();
        }
        return view_targets()[static_cast<uint8_t>(type)].get();
    }

    void Renderer::SetViewRenderTargets(const bool secondary)
    {
        view_render_targets = secondary ? &secondary_render_targets : &render_targets;
    }

    bool Renderer::EnsureSecondaryRenderTargets()
    {
        SP_ASSERT(is_secondary_target_set());

        // the set follows the size and the cvars that decide which optional targets exist
        const uint64_t signature =
            (static_cast<uint64_t>(m_resolution_render.x) << 0)  |
            (static_cast<uint64_t>(m_resolution_render.y) << 16) |
            (static_cast<uint64_t>(WantsSsao()) << 32);
        if (secondary_render_targets_signature == signature && at(secondary_render_targets, Renderer_RenderTarget::frame_output))
        {
            return false;
        }

        // Both views upload their draw records after this point. Older submissions retain their own
        // descriptor tables and buffers. Keep the expanded rings even if the preview later closes.
        if (GetBuffer(Renderer_Buffer::DrawData)->GetElementCount() < renderer_max_draw_calls * renderer_frame_resource_count)
        {
            create_draw_buffers(renderer_frame_resource_count);
            RHI_Device::UpdateBindlessAABBs(GetBuffer(Renderer_Buffer::AABBs));
        }

        // targets still referenced by in flight frames are released by the deletion queue once those finish
        CreateRenderTargets(true, true, true);
        for (const shared_ptr<RHI_Texture>& target : secondary_render_targets)
        {
            if (target)
            {
                target->InvalidateGpuState();
            }
        }
        secondary_render_targets_signature = signature;
        SP_LOG_INFO("secondary view render targets created at %ux%u", static_cast<uint32_t>(m_resolution_render.x), static_cast<uint32_t>(m_resolution_render.y));
        return true;
    }

    void Renderer::ReleaseSecondaryRenderTargets()
    {
        if (!at(secondary_render_targets, Renderer_RenderTarget::frame_output))
        {
            return;
        }

        for (shared_ptr<RHI_Texture>& target : secondary_render_targets)
        {
            target = nullptr;
        }
        secondary_render_targets_signature = 0;
        SP_LOG_INFO("secondary view render targets released");
    }

    bool Renderer::HasSecondaryRenderTargets()
    {
        return at(secondary_render_targets, Renderer_RenderTarget::frame_output) != nullptr;
    }

    RHI_Shader* Renderer::GetShader(const Renderer_Shader type)
    {
        return shaders[static_cast<uint8_t>(type)].get();
    }

    RHI_Buffer* Renderer::GetBuffer(const Renderer_Buffer type)
    {
        return buffers[static_cast<uint8_t>(type)].get();
    }

    void Renderer::SetFrameCompletion(RHI_SyncPrimitive* timeline, uint64_t value)
    {
        // The editor submits the renderer's graphics work after drawing its UI.
        // Record that submission so every frame slot waits before CPU uploads.
        FrameResource& fr = m_frame_resources[m_frame_resource_index];
        fr.completion_timeline = timeline;
        fr.completion_value = value;
    }

    void Renderer::RotateFrameBuffers()
    {
        m_frame_resource_index =
            (
                m_frame_resource_index +
                1
            ) %
            renderer_draw_data_buffer_count;
        FrameResource& fr =
            m_frame_resources[m_frame_resource_index];

        if (
            fr.completion_timeline &&
            fr.completion_value != 0
        )
        {
            ScopedTimeBlock time_block(
                "frame_slot_wait"
            );
            fr.completion_timeline->Wait(
                numeric_limits<uint64_t>::max(),
                fr.completion_value
            );
            fr.completion_timeline = nullptr;
            fr.completion_value    = 0;

            // Retiring this slot already guarantees the small readback has completed.
            if (fr.geometry_pending)
            {
                const auto* counts = static_cast<const Sb_IndirectDispatchArgs*>(fr.geometry_readback->GetMappedData());
                if (counts && fr.meshlet_limit)
                {
                    const uint32_t used = max(counts[0].group_count_x, counts[1].group_count_x);
                    // grow well before the list is full, a dense view builds up over many frames
                    uint32_t& region = state().meshlet_region_capacity;
                    while (used > region / 8 * 5 && region < renderer_max_meshlet_instances) region *= 2;
                    static bool warned = false;
                    if (used >= fr.meshlet_limit && !warned)
                    {
                        SP_LOG_WARNING("Meshlet cull reached %u entries in a region. Later geometry may be dropped.", fr.meshlet_limit);
                        warned = true;
                    }
                    static const bool trace = Engine::HasArgument("--trace-culling");
                    if (trace)
                    {
                        static uint32_t peak = 0;
                        const uint32_t tests = max(counts[INSTANCE_COUNT_SLOT].group_count_x, counts[INSTANCE_COUNT_SLOT + 1].group_count_x);
                        if (used > peak)
                        {
                            peak = used;
                            SP_LOG_INFO("Cull peak: %u/%u meshlets in busiest region, %u instances in busiest pass", used, fr.meshlet_limit, tests);
                        }
                    }
                }
                if (fr.geometry_candidates)
                {
                    GeometryStats& stats = state().geometry_stats;
                    stats = {};
                    if (counts && counts[GEOMETRY_STATS_SLOT].group_count_x <= fr.geometry_candidates)
                    {
                        stats.instances = counts[GEOMETRY_STATS_SLOT].group_count_x;
                        stats.meshlets = counts[GEOMETRY_STATS_SLOT].group_count_y;
                        stats.triangles = counts[GEOMETRY_STATS_SLOT].group_count_z;
                        stats.culled_percent = 100.0f * (fr.geometry_candidates - stats.instances) / fr.geometry_candidates;
                        stats.valid = true;
                        state().last_geometry_result_sec = Timer::GetTimeSec();
                    }
                }
            }
        }
        fr.retired_taau_history.reset();
        fr.geometry_candidates = 0;
        fr.meshlet_limit = 0;
        fr.geometry_pending = false;

        // the secondary slot of the same ring position completes with this frame
        for (const uint32_t index : { m_frame_resource_index, m_frame_resource_index + renderer_draw_data_buffer_count })
        {
            FrameResource& slot = m_frame_resources[index];
            slot.lines_uploaded               = false;
            slot.lines_vertex_count           = 0;
            slot.debug_triangles_uploaded     = false;
            slot.debug_triangles_vertex_count = 0;
            slot.icons_uploaded               = false;
            slot.icons_vertex_count           = 0;
        }

        BindFrameResource(m_frame_resource_index);
        m_cpu_indirect_draw_arg_count = 0;
    }

    void Renderer::BindFrameResource(const uint32_t index)
    {
        m_frame_resource_index = index;
        FrameResource& fr = m_frame_resources[index];
        if (!fr.indirect_draw_args)
            CreateFrameResources(index);

        buffers[static_cast<uint8_t>(Renderer_Buffer::IndirectDrawArgs)]     = fr.indirect_draw_args;
        buffers[static_cast<uint8_t>(Renderer_Buffer::CpuIndirectDrawArgs)]  = fr.cpu_indirect_draw_args;
        buffers[static_cast<uint8_t>(Renderer_Buffer::IndirectDrawData)]     = fr.indirect_draw_data;
        buffers[static_cast<uint8_t>(Renderer_Buffer::TriangleDispatchArgs)] = fr.triangle_dispatch_args;
        buffers[static_cast<uint8_t>(Renderer_Buffer::CullTasks)]            = fr.cull_tasks;
        buffers[static_cast<uint8_t>(Renderer_Buffer::InstanceDispatchArgs)] = fr.instance_dispatch_args;
    }

    RHI_Texture* Renderer::GetStandardTexture(const Renderer_StandardTexture type)
    {
        return standard_textures[static_cast<uint8_t>(type)].get();
    }

    shared_ptr<Mesh>& Renderer::GetStandardMesh(const MeshType type)
    {
        return standard_meshes[static_cast<uint8_t>(type)];
    }

    shared_ptr<Font>& Renderer::GetFont(const Renderer_Font font)
    {
        return fonts[static_cast<uint32_t>(font)];
    }

    shared_ptr<Material>& Renderer::GetStandardMaterial()
    {
        return standard_material;
    }

    void Renderer::ClearMaterialTextureReferences()
    {
        // clear cached texture pointers that become dangling when resource cache shuts down
        if (standard_material)
        {
            standard_material->ClearPackedTextures();
        }
    }
}
