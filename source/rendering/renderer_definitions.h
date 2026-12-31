/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =====
#include <array>
#include <cstdint>
#include "../../data/shaders/shared_fog.h"
//================

namespace spartan
{
    // two-slot temporal history, write then advance, read is the other slot
    struct TemporalPingPong
    {
        uint32_t index = 0;
        bool valid     = false;

        uint32_t Write() const
        {
            return index;
        }

        uint32_t Read() const
        {
            return 1u - index;
        }

        template<typename T>
        T SelectWrite(T a, T b) const
        {
            return index == 0 ? a : b;
        }

        template<typename T>
        T SelectRead(T a, T b) const
        {
            return index == 0 ? b : a;
        }

        void Advance()
        {
            index ^= 1;
            valid  = true;
        }

        void Reset()
        {
            index = 0;
            valid = false;
        }
    };

    // Scene draws and ImGui projections share each frame slot. Only ImGui may
    // consume the final entries (one projection per platform window).
    const uint32_t renderer_max_draw_calls         = 32768;
    const uint32_t renderer_reserved_ui_draw_calls = 64;
    // One bound per prepass draw and one per indirect render in each frame slot.
    const uint32_t renderer_max_aabbs              = renderer_max_draw_calls * 2;
    const uint32_t renderer_max_cpu_indirect_draws = renderer_max_draw_calls * 8;
    const uint32_t renderer_max_instance_count     = 1024;
    const uint32_t renderer_editor_icon_size_px    = 48;
    // Initial capacity of the ReSTIR emissive pool; it grows to retain every emitter.
    const uint32_t restir_emissive_tri_initial_capacity         = 16384;
    // rgba32f textures per reservoir set, must match pack_reservoir in restir_reservoir.hlsl
    const uint32_t restir_reservoir_textures       = 4;
    // a lighting change that keeps the reservoirs caps temporal confidence this low for this many
    // frames, stale suffix radiance then loses a ninth of its weight per frame instead of living for
    // the full default cap, emission is re-read on every reuse so only bounced light lags
    // a cap of one read as a reset, every flickering fixture or easing brake lamp left the whole
    // screen at two samples per pixel, and worlds where that happens most frames never converged
    const uint32_t restir_history_fade_frames      = 2;
    const float    restir_history_fade_m_cap       = 14.0f;
    // paired spatial reuse tables, lin 2026 3, sizes and order must match RESTIR_PAIRING_SIZES
    // in restir_reservoir.hlsl, near coprime so tiling periods never align within a screen
    const uint32_t restir_pairing_sizes[3]         = { 254, 230, 210 };
    const uint32_t restir_pairing_element_count    = 254 * 254 + 230 * 230 + 210 * 210;
    const uint32_t renderer_max_decals = 8192; // shared by all receivers in one view, ring-buffered per frame
    const uint32_t renderer_max_water_visibility_boxes = 256;
    const uint32_t renderer_draw_data_buffer_count = 4;       // matches command list pool size, avoids cpu-gpu memcpy races
    // the primary view and one secondary view render in the same frame, each owns a ring of frame slots
    const uint32_t renderer_view_count             = 2;
    const uint32_t renderer_frame_resource_count   = renderer_draw_data_buffer_count * renderer_view_count;
    const uint32_t renderer_max_indirect_draws     = 131072;  // per render component lod draw data, cull shader clamps writes
    // Preserve the old instance budget, plus one partial batch per possible draw.
    const uint32_t renderer_max_instance_cull_entries = 8 * 1024 * 1024;
    const uint32_t renderer_max_cull_tasks = renderer_max_instance_cull_entries / 64 + renderer_max_indirect_draws;
    // Per region. Past MESH_GRID_MAX_GROUPS a view needs a second mesh dispatch.
    const uint32_t renderer_max_meshlet_instances  = 8 * 1024 * 1024;
    // triangle cull survivors, packed (meshlet_instance, triangle), overflow silently drops late triangles
    const uint32_t renderer_max_visible_triangles  = 16 * 1024 * 1024;
    // opaque survivors grow from 0 and alpha tested from here, so the prepass can draw the opaque half with no pixel shader
    const uint32_t renderer_visible_triangles_half = renderer_max_visible_triangles / 2;

    // gpu scatter, the camera relative ring populate that owns no entities, slot 0 is grass and the
    // rest are understory foliage, wildflowers and micro detail
    const uint32_t renderer_max_gpu_scatter_slots = 4;
    const uint32_t renderer_max_gpu_scatter_lods  = 3;

    // The populate shader distributes each ring's budget over its area; cell size only partitions
    // that work. Spend most of the added density nearby, where gaps expose the ground;
    // the overlapping ring fades carry the cover into cheaper distant geometry.
    constexpr std::array<std::array<uint32_t, renderer_max_gpu_scatter_lods>, renderer_max_gpu_scatter_slots>
    renderer_max_gpu_scatter_per_lod =
    {{
        {{ 1792u * 1024u, 1152u * 1024u,  640u * 1024u }}, // grass, ~56 MiB total
        {{   64u * 1024u,   96u * 1024u,   96u * 1024u }}, // detail slot 1 (understory / ground herbs)
        {{   64u * 1024u,   96u * 1024u,   96u * 1024u }}, // detail slot 2 (wildflowers)
        {{   16u * 1024u,   24u * 1024u,   32u * 1024u }}  // detail slot 3 (pebbles / micro detail)
    }};

    constexpr uint32_t renderer_gpu_scatter_cap(uint32_t slot, uint32_t lod)
    {
        return renderer_max_gpu_scatter_per_lod[slot][lod];
    }

    // cumulative prefix sum over every slot and lod, the populate shader writes into [base, base + cap)
    constexpr uint32_t renderer_gpu_scatter_base(uint32_t slot, uint32_t lod)
    {
        uint32_t base = 0u;
        for (uint32_t s = 0u; s < renderer_max_gpu_scatter_slots; s++)
        {
            for (uint32_t l = 0u; l < renderer_max_gpu_scatter_lods; l++)
            {
                if (s == slot && l == lod)
                {
                    return base;
                }
                base += renderer_max_gpu_scatter_per_lod[s][l];
            }
        }
        return base;
    }

    // the counter and the indirect args buffers hold one entry per slot per lod, laid out slot major
    constexpr uint32_t renderer_gpu_scatter_arg_index(uint32_t slot, uint32_t lod)
    {
        return slot * renderer_max_gpu_scatter_lods + lod;
    }

    const uint32_t renderer_max_gpu_scatter_args      = renderer_max_gpu_scatter_slots * renderer_max_gpu_scatter_lods;
    // distance bands of a card ring, each walks blocks of cells twice as wide as the band before, has to match grass_populate.hlsl
    // per slot lod parameters, the protected vehicle region, the cell window of every ring, then the block window of every card band
    const uint32_t renderer_gpu_scatter_parameter_count = renderer_max_gpu_scatter_slots + 1 + renderer_max_gpu_scatter_args;
    const uint32_t renderer_max_gpu_scatter_instances =
        renderer_gpu_scatter_base(renderer_max_gpu_scatter_slots - 1, renderer_max_gpu_scatter_lods - 1) +
        renderer_gpu_scatter_cap(renderer_max_gpu_scatter_slots - 1, renderer_max_gpu_scatter_lods - 1);

    // fft ocean, square spectrum resolution and the max number of cascades packed as array slices
    const uint32_t renderer_ocean_resolution         = 512;
    const uint32_t renderer_ocean_max_cascades       = 4;
    const uint32_t renderer_ocean_heights_resolution = renderer_ocean_resolution / 4; // cpu readback for buoyancy, coarser than the render cascades

    // render target dimensions, fixed allocations sized for current quality budgets
    const uint32_t renderer_resolution_shadow_atlas = 8192; // total shadow atlas, packed by row of square slices
    const uint32_t renderer_resolution_skysphere_w  = 4096; // skysphere panorama width
    const uint32_t renderer_resolution_skysphere_h  = 2048; // skysphere panorama height
    const uint32_t renderer_resolution_cloud_environment_w = 512;
    const uint32_t renderer_resolution_cloud_environment_h = 256;
    const uint32_t renderer_resolution_brdf_lut     = 512;  // pre integrated brdf lookup table
    const uint32_t renderer_resolution_restir_min   = 64;   // minimum restir output dimension regardless of scale
    // keep in sync with volume_width, volume_height, volume_depth in particles_volumetric.hlsl
    const uint32_t renderer_particle_volume_width   = 160;
    const uint32_t renderer_particle_volume_height  = 90;
    const uint32_t renderer_particle_volume_depth   = 64;
    // keep in sync with fluid_resolution in common_particle_fluid.hlsl
    const uint32_t renderer_particle_fluid_width    = 144;
    const uint32_t renderer_particle_fluid_height   = 48;
    const uint32_t renderer_particle_fluid_depth    = 144;
    // Shared CPU/HLSL dimensions, integrated volumes contain depth + 1 boundaries.
    const uint32_t renderer_fog_volume_width        = fog::fog_width;
    const uint32_t renderer_fog_volume_height       = fog::fog_height;
    const uint32_t renderer_fog_volume_depth        = fog::fog_depth;
    const uint32_t renderer_fog_sky_width           = fog::fog_width  / fog::fog_sky_visibility_divisor_xy;
    const uint32_t renderer_fog_sky_height          = fog::fog_height / fog::fog_sky_visibility_divisor_xy;
    const uint32_t renderer_fog_sky_depth           = fog::fog_depth  / fog::fog_sky_visibility_divisor_z;

    enum class Renderer_Tonemapping : uint32_t
    {
        Aces,
        AgX,
        Reinhard,
        AcesNautilus,
        GranTurismo7,
        AgXNeutral,
        KhronosPbrNeutral,
        Max,
    };

    // share of render pixels used by ray traced reflections or shadows, before checkerboarding
    enum class Renderer_RayTracingQuality : uint32_t
    {
        Auto,
        Quarter,
        Half,
        Full
    };

    enum class Renderer_AntiAliasing_Upsampling : uint32_t
    {
        AA_Off_Upscale_Linear,
        AA_Fxaa_Upscale_Linear,
        AA_Taau_Upscale_Taau,
        AA_Xess_Upscale_Xess,
        AA_Dlss_Upscale_Dlss,
        AA_Fsr_Upscale_Fsr,
        AA_MetalFx_Upscale_MetalFx
    };

    // fonts are drawn in this order, so later fonts land on top of earlier ones
    enum class Renderer_Font : uint32_t
    {
        Standard,
        OverlaySmall,
        Overlay,
        OverlayLarge,
        CinematicSmall,
        CinematicLarge,
        CinematicLabel,    // tracked kickers and legend body
        CinematicHeadline, // legend headlines
        Max
    };

    enum class Renderer_BindingsCb : uint32_t
    {
        frame
    };
    
    enum class Renderer_BindingsSrv : uint32_t
    {
        // g-buffer
        gbuffer_color    = 0,
        gbuffer_normal   = 1,
        gbuffer_material = 2,
        gbuffer_velocity = 3,
        gbuffer_depth    = 4,

        // ray-tracing
        tlas = 5,
        distant_shadow_tlas = 26,

        // other
        ssao = 6,
    
        // misc
        tex   = 7,
        tex2  = 8,
        tex3  = 9,
        tex4  = 10,
        tex5  = 11,
        tex6  = 12,
        tex3d = 13,

        // noise
        tex_perlin     = 14,
        tex_blue_noise = 19,

        // baked terrain heightfield analysis, sampled by the terrain surface evaluator
        // space 0, bindless arrays reuse these register numbers in other spaces
        terrain_map_a = 15,
        terrain_map_b = 16,

        // world y heightfield, sampled by the ocean for depth and swash
        terrain_height = 17,

        // biome prop mask, sampled by the terrain surface for the far grass carpet
        terrain_prop_mask = 21,

        // restir reservoir srv bindings (for temporal/spatial read)
        // Four active reservoir slots remain contiguous; legacy register numbers stay reserved.
        reservoir_prev0    = 22,
        reservoir_prev1    = 23,
        reservoir_prev2    = 24,
        reservoir_prev3    = 25,
        reservoir_prev4    = 26,
        reservoir_prev5    = 67,

        // fft ocean displacement history
        ocean_displacement_previous = 27,

        // camera exposure history
        tex_effective_exposure = 28,

        // baked wind field, sampled by all wind-driven geometry
        tex_wind_field     = 29,

        // fft ocean, displacement and normal/foam cascades sampled by water geometry
        ocean_displacement = 30,
        ocean_normal       = 31,

        // nrd sigma local light shadows, texture2d array
        rt_shadows_local = 32,

        // previous frame packed g-buffer normals, read by the restir disocclusion gates
        gbuffer_normal_previous = 87,
    };

    enum class Renderer_BindingsUav : uint32_t
    {
        tex           = 0,
        tex2          = 1,
        tex3          = 2,
        tex4          = 3,
        tex3d         = 4,
        tex_sss       = 5,
        sb_spd        = 7,
        tex_spd       = 8,
        // fft ocean compute targets (texture2d arrays, one slice per cascade)
        ocean_spectrum     = 9,  // persistent h0 spectrum
        ocean_fft_a        = 10, // working: height + x displacement
        ocean_fft_b        = 11, // working: z displacement
        ocean_displacement = 12, // assembled displacement
        ocean_normal       = 13, // assembled slope + foam
        tex5          = 14,
        geometry_info = 20, // ray tracing geometry info buffer
        distant_shadow_geometry = 96, // one read-only geometry record per distant caster group
        // restir reservoir uav bindings
        reservoir0    = 21,
        reservoir1    = 22,
        reservoir2    = 23,
        reservoir3    = 24,
        reservoir4    = 25,
        reservoir5    = 67,
        rt_shadows_local = 26,
        // integer format textures (vrs, etc)
        tex_uint               = 30,
        // gpu-driven indirect drawing
        indirect_draw_args     = 31, // opaque, alpha and their late ranges, vertex_count is bumped by triangle cull
        indirect_draw_data     = 32,
        meshlet_instances      = 33, // meshlet cull survivors, triangle cull dispatches one workgroup each
        visible_triangles      = 34, // packed (meshlet_instance, triangle_in_meshlet)
        triangle_dispatch_args = 35,
        // gpu-driven particles
        particle_buffer_a      = 36,
        particle_counter       = 38,
        particle_emitter       = 39,
        particle_wake          = 18,
        // gpu texture compression
        compress_input         = 40,
        compress_output        = 41,
        compress_output_bc1    = 42, // BC1 and BC4
        // per-meshlet bounds for gpu-driven culling
        meshlet_bounds         = 43,
        // meshlet unique vertex remaps + micro indices for mesh shaders
        meshlet_vertices       = 58,
        meshlet_micro_indices  = 59,
        tree_wind_cache       = 60,
        decals                = 66,
        rain_occlusion        = 68,
        // per-instance cull tasks for gpu-driven culling
        cull_tasks             = 44,
        // two-phase culling: phase a survivor list + its indirect dispatch args
        surviving_instances    = 37,
        instance_dispatch_args = 55,
        // where the early cull survivors end, the late cull appends after them
        cull_phase             = 88,
        // clustered lighting, grid is uint2 (first_index, count), indices is a flat uint list
        cluster_light_grid     = 45,
        cluster_light_indices  = 46,
        // cluster stats and compacted volumetric light index list
        cluster_stats          = 47,
        volumetric_light_indices = 48,
        // restir nee pool and spatial reuse tables, both cpu built and rw only to match the per-pass buffer pattern
        emissive_triangles     = 49,
        restir_pairing         = 57,
        // gpu procedural grass, populate writes instances and bumps the count, the args pass turns that into draw args
        grass_instances        = 50,
        grass_count            = 51,
        grass_indirect_args    = 52,
        particle_volume_density = 53,
        particle_volume_color   = 54,
        // fft ocean vertical displacement per texel, host visible so the cpu can sample wave height for buoyancy
        ocean_heights          = 56,
    };
#define SPARTAN_RENDERER_BINDINGS_DEFINED

    enum class Renderer_Shader : uint8_t
    {
        tessellation_h,
        tessellation_d,
        gbuffer_v,
        gbuffer_p,
        skid_marks_p,
        photo_glass_p,
        transparent_p,
        depth_prepass_indirect_alpha_test_p,
        depth_light_v,
        depth_light_alpha_color_p,
        depth_light_gpu_v,
        shadow_cull_clear_c,
        shadow_cull_c,
        shadow_cull_args_c,
        virtual_shadow_reset_c,
        virtual_shadow_mark_c,
        virtual_shadow_cull_c,
        virtual_shadow_allocate_c,
        virtual_shadow_args_c,
        virtual_shadow_clear_v,
        virtual_shadow_depth_v,
        virtual_shadow_light_c,
        virtual_shadow_light_standard_c,
        tessellated_cull_c,
        cull_phase_c,
        fxaa_c,
        taau_c,
        dlss_reactivity_c,
        upscaler_exposure_c,
        ray_reconstruction_guides_c,
        ray_reconstruction_reflections_c,
        film_grain_c,
        cinematic_c,
        lens_rain_c,
        lens_rain_composite_c,
        lens_drops_c,
        motion_blur_c,
        photo_surface_c,
        photo_motion_c,
        depth_of_field_focus_c,
        depth_of_field_prefilter_c,
        depth_of_field_mip_c,
        depth_of_field_tile_c,
        depth_of_field_gather_c,
        depth_of_field_c,
        chromatic_aberration_c,
        vhs_c,
        bloom_downsample_c,
        bloom_upsample_c,
        output_c,
        light_integration_c,
        light_c,
        light_standard_c,
        light_standard_lean_c,
        light_standard_masked_c,
        light_classify_c,
        light_cluster_assign_c,
        light_cluster_visualize_c,
        light_flare_v,
        light_flare_p,
        distant_lamp_v,
        distant_lamp_p,
        distant_car_v,
        distant_car_p,
        light_composition_c,
        light_subsurface_c,
        fog_sky_visibility_c,
        fog_inject_c,
        fog_integrate_c,
        fog_composite_c,
        light_image_based_c,
        line_v,
        line_p,
        grid_v,
        grid_p,
        outline_v,
        outline_p,
        outline_c,
        font_v,
        font_p,
        ssao_c,
        ssao_prepass_c,
        ssao_temporal_c,
        ssao_denoise_c,
        sss_c_bend,
        skysphere_c,
        skysphere_sh_project_c,
        skysphere_transmittance_lut_c,
        skysphere_multiscatter_lut_c,
        skysphere_sky_view_lut_c,
        clouds_noise_c,
        clouds_shadow_c,
        clouds_render_c,
        clouds_temporal_c,
        clouds_composite_c,
        clouds_environment_c,
        blur_c,
        blur_lens_c,
        variable_rate_shading_c,
        ffx_cas_c,
        ffx_spd_average_c,
        ffx_spd_min_c,
        downsample_one_c,
        blit_c,
        xr_mirror_c,
        video_nv12_c,
        icon_v,
        icon_p,
        dithering_c,
        auto_exposure_c,
        local_exposure_c,
        preview_studio_c,
        // shared ray tracing stages
        ray_miss_r,
        ray_hit_r,
        // reflections
        reflections_ray_generation_r,
        reflections_ssr_c,
        reflections_ssr_snapshot_c,
        reflections_shade_c,
        reflections_shade_few_lights_c,
        reflections_apply_c,
        reflections_pack_c,
        reflections_unpack_c,
        reflections_prepare_c,
        reflections_reproject_c,
        reflections_prefilter_c,
        reflections_resolve_c,
        // ray traced shadows
        shadows_ray_generation_r,
        ray_traced_shadows_fill_c,
        shadows_ray_generation_distant_r,
        ray_traced_shadows_fill_distant_c,
        nrd_pack_shadows_c,
        nrd_unpack_shadows_c,
        path_tracing_c,
        path_tracing_sky_c,
        path_tracing_guided_c,
        path_tracing_nrd_resolve_c,

        // ray traced global illumination (screen probes + hi-z + shared radiance cache)
        rt_gi_probe_place_c,
        rt_gi_probe_trace_c,
        rt_gi_probe_trace_few_lights_c,
        rt_gi_probe_filter_c,
        rt_gi_integrate_c,
        rt_gi_temporal_c,
        rt_gi_denoise_c,
        split_rc_reset_c,
        split_rc_clear_c,
        split_rc_rebuild_c,
        split_rc_gather_c,
        split_rc_fill_c,
        split_rc_mark_c,
        split_rc_parent_c,
        split_rc_count_c,
        split_rc_sum_c,
        split_rc_offsets_c,
        split_rc_secondary_c,
        split_rc_trace_secondary_c,
        split_rc_trace_c,
        split_rc_merge_c,
        split_rc_atlas_c,
        split_rc_contact_c,
        split_rc_contact_grid_c,
        split_rc_contact_resolve_c,
        split_rc_contact_edge_c,
        split_rc_ggx_grid_c,
        split_rc_ggx_resolve_c,
        split_rc_ggx_edge_c,
        split_rc_ggx_grid_no_contact_c,
        split_rc_ggx_edge_no_contact_c,
        split_rc_preview_c,
        split_rc_diagnostic_c,


        // restir path tracing gi
        restir_pt_ray_generation_r,
        restir_pt_temporal_c,
        restir_pt_spatial_shift_c,
        restir_pt_spatial_c,
        restir_pt_light_tiles_c,
        restir_pt_environment_rows_c,
        restir_pt_environment_marginal_c,
        restir_pt_duplication_c,
        restir_pt_nrd_pack_c,
        restir_pt_nrd_unpack_c,
        restir_pt_repair_c,
        // baked wind field
        wind_field_c,
        // water on the occupied car
        car_rain_clear_c,
        car_rain_simulate_c,
        car_rain_wipe_c,
        car_rain_spawn_c,
        car_rain_spatial_c,
        car_dirt_erode_c,
        car_dirt_deposit_c,
        // fft ocean
        ocean_spectrum_init_c,
        ocean_spectrum_update_c,
        ocean_fft_c,
        ocean_assemble_c,
        // gpu-driven indirect rendering
        instance_cull_c,
        indirect_cull_c,
        indirect_cull_triangle_c,
        water_visibility_c,
        gbuffer_indirect_v,
        gbuffer_indirect_p,
        gbuffer_impostor_p,
        gbuffer_alpha_p,
        depth_prepass_indirect_v,
        depth_prepass_mesh_alpha_p,
        meshlet_mesh_m,
        meshlet_mesh_depth_m,
        meshlet_mesh_depth_alpha_m,
        meshlet_mesh_visibility_m,
        meshlet_mesh_visibility_alpha_m,
        impostor_mesh_m,
        impostor_mesh_depth_m,
        impostor_mesh_visibility_m,
        visibility_opaque_p,
        visibility_alpha_p,
        visibility_classify_c,
        visibility_resolve_opaque_c,
        visibility_resolve_opaque_standard_c,
        visibility_resolve_opaque_dry_c,
        visibility_resolve_opaque_standard_dry_c,
        visibility_resolve_opaque_terrain_c,
        visibility_resolve_opaque_road_c,
        visibility_resolve_alpha_c,
        visibility_resolve_impostor_c,
        meshlet_visualize_m,
        meshlet_visualize_v,
        meshlet_visualize_p,
        grass_mesh_m,
        // gpu-driven particles
        particle_emit_c,
        particle_simulate_c,
        particle_render_v,
        particle_render_p,
        particle_vapor_p,
        particle_vapor_rate_c,
        particle_volume_clear_c,
        particle_volume_splat_c,
        particle_volume_resolve_c,
        particle_volume_composite_c,
        // the smoke fluid the particles ride and the volume march reads
        particle_fluid_advect_c,
        particle_fluid_vorticity_c,
        particle_fluid_confine_c,
        particle_fluid_divergence_c,
        particle_fluid_pressure_c,
        particle_fluid_project_c,
        // gpu procedural grass
        grass_populate_c,
        grass_indirect_args_c,
        grass_blade_prepare_c,
        grass_gbuffer_v,
        grass_blade_v,
        grass_gbuffer_p,
        grass_interaction_c,
        vegetation_interaction_c,
        // gpu texture compression
        texture_compress_bc1_c,
        texture_compress_bc3_c,
        texture_compress_bc4_c,
        texture_compress_bc5_c,
        texture_compress_bc7_c,
        max
    };
    
    enum class Renderer_RenderTarget : uint8_t
    {
        gbuffer_color,
        gbuffer_normal,
        gbuffer_normal_previous,
        gbuffer_material,
        gbuffer_emissive,
        gbuffer_velocity,
        gbuffer_velocity_previous,
        gbuffer_depth,
        gbuffer_depth_previous,
        visibility_buffer,       // packed per-pixel (meshlet/impostor, triangle) id written by Pass_Visibility
        gbuffer_depth_hiz,       // min depth pyramid of the complete opaque depth, last frame's until the late prepass rebuilds it
        gbuffer_depth_hiz_early, // min depth pyramid of the early prepass depth, what the late cull tests against
        gbuffer_depth_opaque_output,
        lut_brdf_specular,
        lut_atmosphere_transmittance,
        lut_atmosphere_multiscatter,
        lut_sky_view,
        cloud_noise,
        cloud_shadow,
        cloud_raw,
        cloud_raw_distance,
        cloud_resolved_0,
        cloud_resolved_distance_0,
        cloud_resolved_1,
        cloud_resolved_distance_1,
        cloud_environment,
        cloud_environment_staging,
        cloud_velocity,
        light_diffuse,
        light_specular,
        light_diffuse_scattered,
        fog_scatter,
        fog_scatter_history,
        fog_integrated,
        fog_extinction,
        fog_water_source,
        fog_water_history,
        fog_transmittance,
        fog_sky_visibility,
        fog_sky_probe,
        particle_volume,
        particle_volume_history,
        particle_volume_age,
        particle_volume_age_history,
        frame_render,
        frame_render_opaque,
        frame_output,
        frame_output_2,
        screenshot_sdr,
        screenshot_sdr_2,
        taau_history,
        dlss_reactivity,
        dlss_reactivity_previous,
        ssao,
        ssao_history_0,
        ssao_history_1,
        ssao_history_meta_0,
        ssao_history_meta_1,
        ssao_raw,
        ssao_packed,
        reflections,
        reflections_depth, // closest depth pyramid the screen space reflections march, starts at half resolution
        reflections_scene, // last frame's lit scene before fog, linear depth in alpha
        gbuffer_reflections_position,
        gbuffer_reflections_normal,
        gbuffer_reflections_albedo,
        gbuffer_reflections_emissive,
        sss,
        skysphere,
        sky_sh,
        bloom,
        blur,
        overlay_backdrop,
        // half resolution, the water on the lens in focus and premultiplied, then spread over the circle of confusion
        lens_rain_layer,
        outline,
        shading_rate,
        shadow_atlas,
        auto_exposure,
        auto_exposure_previous,
        local_exposure,
        // cinematic dof focus pull history, 1x1 meters
        dof_focus,
        dof_focus_previous,
        // half resolution, created the first time a frame is out of focus
        dof_color,
        dof_coc,
        dof_tile,
        dof_tile_dilated,
        dof_background,
        dof_foreground,
        // glass of moving bodies in a photo
        photo_glass,
        photo_glass_depth,
        photo_surface,
        photo_history,
        // ray traced shadows
        ray_traced_shadows,
        ray_traced_shadows_local,
        // ray traced global illumination
        rt_gi_probe_radiance,
        rt_gi_probe_radiance_prev,
        rt_gi_probe_coverage,
        rt_gi_probe_coverage_prev,
        rt_gi_probe_radiance_filtered,
        rt_gi_probe_irradiance,
        rt_gi_raw,
        rt_gi_sky_visibility,
        rt_gi_history_0,
        rt_gi_history_1,

        // restir path tracing output
        restir_output,
        // sample duplication score map driving the adaptive temporal confidence cap, lin 2026
        restir_duplication,
        restir_primary_hit,
        restir_primary_hit_previous,
        restir_primary_surface,
        restir_primary_surface_previous,
        restir_denoised,
        restir_denoised_previous,
        // opaque gbuffer copies the async restir list reads while graphics moves on to the next frame,
        // two sets so last frame's copy serves as restir's history and the image based lighting reprojection target
        restir_gbuffer_color_0,
        restir_gbuffer_normal_0,
        restir_gbuffer_material_0,
        restir_gbuffer_emissive_0,
        restir_gbuffer_velocity_0,
        restir_gbuffer_depth_0,
        restir_gbuffer_color_1,
        restir_gbuffer_normal_1,
        restir_gbuffer_material_1,
        restir_gbuffer_emissive_1,
        restir_gbuffer_velocity_1,
        restir_gbuffer_depth_1,
        // nrd gi (restir sized)
        nrd_in_mv,
        nrd_in_normal_roughness,
        nrd_in_viewz,
        nrd_in_diff_radiance,
        nrd_out_diff_radiance,
        // Reflection denoiser inputs and output
        nrd_screen_mv,
        nrd_screen_normal_roughness,
        nrd_screen_viewz,
        nrd_in_spec_radiance,
        nrd_out_spec_radiance,
        // SIGMA can reuse the reflection guides at matching resolutions.
        nrd_shadow_mv,
        nrd_shadow_normal_roughness,
        nrd_shadow_viewz,
        nrd_shadow_translucency,
        nrd_in_penumbra,
        nrd_out_shadow,
        nrd_out_shadow_local,
        sun_shadow_history,
        // restir reservoir buffers (current frame)
        restir_reservoir0,
        restir_reservoir1,
        restir_reservoir2,
        restir_reservoir3,
        // restir reservoir buffers (previous frame for temporal)
        restir_reservoir_prev0,
        restir_reservoir_prev1,
        restir_reservoir_prev2,
        restir_reservoir_prev3,
        // restir reservoir buffers (spatial ping-pong)
        restir_reservoir_spatial0,
        restir_reservoir_spatial1,
        restir_reservoir_spatial2,
        restir_reservoir_spatial3,
        // paired spatial reuse shift results, lin 2026 3, one per pairing table
        restir_shift0,
        restir_shift1,
        restir_shift2,
        restir_specular_output,
        restir_specular_nrd_in,
        restir_specular_nrd_out,
        // baked wind field, written each frame, sampled by depth_prepass/g_buffer/depth_light
        wind_field,
        // water on the occupied car, see car_rain.h
        car_rain_surface, // axis coordinate of the paint per atlas texel, uploaded once per bake
        car_rain_micro,   // bead mass or a sub-texel ridge and its evaporation stamp
        car_rain_ids,     // the drop covering each texel
        // soil, wetness and damage share the car's surface coordinates
        car_dirt_color,   // rgb sqrt encoded albedo and coverage, 8 bits each
        car_dirt_state,   // wet until in 1/16 s of the dirt clock << 8 | coarseness
        car_dirt_wear,    // paint cut depth | groove direction << 8 | strands << 16 | rust << 24
        // fft ocean, texture2d arrays with one slice per cascade
        ocean_spectrum,              // persistent h0 spectrum
        ocean_fft_a,                 // working: height + x displacement
        ocean_fft_b,                 // working: z displacement
        ocean_displacement,          // assembled displacement, sampled by water vs
        ocean_displacement_previous, // previous assembled displacement, sampled by water vs
        ocean_normal,                // assembled slope + foam, sampled by water ps
        // debug
        debug_output,
        // vr stereo
        frame_output_stereo,
        max
    };

    enum class Renderer_Sampler
    {
        Compare_depth,
        Point_clamp_edge,
        Point_clamp_border,
        Point_wrap,
        Bilinear_clamp_edge,
        Bilinear_clamp_border,
        Bilinear_wrap,
        Trilinear_clamp,
        Anisotropic_wrap,
        Max
    };

    enum class Renderer_Buffer
    {
        ConstantFrame,
        SpdCounter,
        SpdCounterCompute,
        MaterialParameters,
        LightParameters,
        DummyInstance,
        AABBs,
        GeometryInfo,
        IndirectDrawArgs,          // non-indexed indirect draws, opaque, alpha and the late ranges of both
        CpuIndirectDrawArgs,       // frame-rotated cpu-built indexed indirect arguments
        IndirectDrawData,          // per render component lod draw data
        MeshletInstances,          // meshlet-cull survivor list, the triangle cull pass dispatches one workgroup per entry
        VisibleTriangles,          // triangle-cull survivor list, one packed (meshlet_instance, triangle_in_meshlet) per entry
        TriangleDispatchArgs,      // vs: triangle cull dispatch, mesh: opaque/alpha mesh task counts, then the late ranges of both
        CullTasks,                 // per (render, instance) cull tasks consumed by the instance cull compute shader (phase a)
        TreeWindCache,            // optional per-visible-instance root wind
        SurvivingInstances,        // phase a survivor list, phase b dispatches one workgroup per entry
        ImpostorInstances,         // phase a impostor survivor list, batched 16 quads per mesh workgroup
        InstanceDispatchArgs,      // single-slot indirect dispatch args buffer driving the meshlet cull pass (phase b)
        VisibilityTileArgs,        // 3 indirect dispatch args (opaque, alpha, impostor) built by visibility_classify
        VisibilityTiles,           // compacted 8x8 tile coordinates per visibility category for material resolve
        LightTileArgs,             // 2 indirect dispatch args (standard, special) built by light_classify
        LightTiles,                // compacted 8x8 tile coordinates per light category
        Decals,
        RainOcclusion,             // topmost static surface height per cell around the camera, ring-buffered per frame
        CarRainDrops,              // current render data and last frame's wetting targets
        CarDirtCommands,           // wheel and contact inputs, ring-buffered per frame
        CarDirtEntries,            // per-part ranges and local marks for the primary view
        LensDrops,                 // the drops on the camera lens, the live half and the work half, gpu resident
        LensState,                 // their counters, merge grid, merge targets and wet trail
        DrawData,                  // bindless per-draw data (transforms, material index, etc.)
        // clustered lighting
        ClusterLightGrid,          // one uint2 per cluster: (first_index, count) into ClusterLightIndices
        ClusterLightIndices,       // flat list of light indices, sliced by cluster in chunks of CLUSTER_MAX_LIGHTS
        ClusterStats,              // tiny stats buffer for the cluster assign pass (overflow counter)
        DistantLamps,              // lantern position of every street lamp, uploaded when they move
        DistantCars,               // lights of the traffic, uploaded every frame after dark
        VolumetricLightIndices,    // compact list of volumetric light indices, built on cpu each frame
        OceanHeights,              // fft ocean displacement written by the gpu
        OceanWaveBounds,           // absolute height bound per displacement cascade
        OceanHeightsReadback0,     // frame rotated cpu readback
        OceanHeightsReadback1,
        OceanHeightsReadback2,
        OceanHeightsReadback3,
        WaterVisibility,           // conservative hi-z ocean & water visibility flag
        WaterVisibilityBoxes,      // world-space AABBs of frustum-visible non-ocean water (rivers, pools, fountains)
        WaterVisibilityReadback0,
        WaterVisibilityReadback1,
        WaterVisibilityReadback2,
        WaterVisibilityReadback3,
        EmissiveTriangles,         // restir nee pool, rebuilt each frame from render components with non-zero emission
        RestirLightTiles,
        RestirEnvironmentCdf,
        RestirPairing,             // restir spatial reuse tables, built once when the reservoirs initialize
        RestirInstanceRemap,       // tlas slot of each instance the reservoir history refers to, written when the instance list changes
        RestirPoolRemap,           // emissive pool index of each pool triangle the reservoir history refers to, written when the pool order changes
        RadianceCache,             // world space hash grid of incoming radiance, shared by ray traced gi and reflections
        RtGiProbeData,             // screen probe world position, normal, screen pixel and depth (uniform + adaptive pool)
        RtGiProbeDataPrev,         // previous frame screen probe metadata for lumen-style probe-space temporal filtering
        RtGiProbeAdaptiveGrid,     // adaptive probe allocator counter + per-8x8-tile probe index map
        // gpu-driven particles
        ParticleBufferA,
        ParticleCounter,
        ParticleEmitter,
        ParticleWake,
        ParticleVolumeDensity,
        ParticleVolumeColor,
        // gpu scatter, grass and micro detail, one range per slot per lod, fed by Renderer::EnableGpuScatter
        GrassInstances,            // ring buffer of GrassInstance entries
        GrassLodParameters,        // per-slot screen error and protected vehicle region
        GrassCount,                // one uint per slot per lod, bumped atomically by the populate shader
        GrassClusterArgs,          // indexed ranges selected for custom scatter meshes
        GrassIndirectArgs,         // one DrawIndexedIndirect entry per slot per lod, written by the args build shader
        GrassMeshGeometry,         // blade lod of every grass draw list for the mesh shader path, see grass_mesh_layout.hlsl
        GrassMeshArgs,             // mesh draw of every grass draw list, written by the args build shader
        GrassPrepareArgs,          // blade state dispatch of every grass draw list, written by the args build shader
        GrassBladeState,           // bend, root pressure and interaction of the grass blades, see grass_blade_state.hlsl
        // gpu-driven shadow maps, created and grown on demand by Pass_ShadowMaps
        ShadowCasters,             // one ShadowCaster per shadow casting draw, uploaded per frame
        ShadowTasks,               // (caster, first instance) per 64 instances, uploaded per frame
        ShadowSlices,              // (light index, array index, is directional) per atlas slice, uploaded per frame
        ShadowCounts,              // one counter per (slice, caster) plus the visible list allocator
        ShadowArgs,                // one DrawIndexedIndirect entry per (slice, caster)
        ShadowVisible,             // (draw data index, global instance) per surviving instance
        VirtualShadowOffsets,
        VirtualShadowArgs,
        VirtualShadowVisible,
        CullPhase,                 // where the early cull survivors end in the meshlet and triangle lists
        InstanceVisibility,        // one bit per cull task lane, whether the early cull drew that instance
        TessellatedDraws,          // tessellated draws culled on the gpu
        TessellatedArgs,           // two DrawIndexedIndirect entries per tessellated draw, early then late
        Max
    };

    enum class Renderer_StandardTexture
    {
        Noise_perlin,
        Noise_blue, // single blue noise texture (was 8, only 1 used)
        Checkerboard,
        Gizmo_light_directional,
        Gizmo_light_point,
        Gizmo_light_spot,
        Gizmo_audio_source,
        Gizmo_camera,
        Gizmo_particle,
        Gizmo_physics,
        Gizmo_volume,
        Gizmo_script,
        Gizmo_spline,
        Gizmo_spline_follower,
        Gizmo_terrain,
        Gizmo_skid_marks,
        Gizmo_water,
        Gizmo_traffic,
        Gizmo_pedestrians,
        Gizmo_spawn_point,
        Gizmo_car_reset,
        Gizmo_text_3d,
        Gizmo_animator,
        Gizmo_ragdoll,
        Sky_stars,
        Sky_star_grid,
        Cortao_occluder_lut,
        Cortao_bent_normal_lut,
        Car_dirt_albedo,
        Car_dirt_detail,
        Black,
        White,
        Max
    };

    enum class Renderer_DownsampleFilter
    {
        Min,
        Average
    };

    class Render;
    struct Renderer_DrawCall
    {
        Render* render                 = nullptr;
        uint32_t instance_index        = 0;
        uint32_t instance_count        = 0;
        uint32_t draw_data_index       = 0; // index into the bindless draw data buffer
        float distance_squared         = 0.0f;
        uint32_t meshlets              = 0;
        uint8_t geometry_flags         = 0;
        bool camera_visible : 1        = false;
        bool is_transparent : 1        = false;
        bool is_alpha_tested : 1       = false;
        bool tessellated : 1           = false;
        bool recently_moved : 1        = false;
        static constexpr uint8_t instanced = 2u;
    };
    static_assert(sizeof(Renderer_DrawCall) <= 32);

}
