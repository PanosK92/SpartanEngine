/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================================
#include "pch.h"
#include "../renderer_internal.h"
#include "../../world/world.h"
#include "../../world/entity.h"
#include "../../world/components/light.h"
#include "../materials/surface_water.h"
#include "../../rhi/command_list.h"
#include "../../rhi/device.h"
#include "../../rhi/shader.h"
//=============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    void Renderer::Pass_Skysphere()
    {
        RHI_Texture* tex_skysphere                    = GetRenderTarget(Renderer_RenderTarget::skysphere);
        RHI_Texture* tex_lut_atmosphere_transmittance = GetRenderTarget(Renderer_RenderTarget::lut_atmosphere_transmittance);
        RHI_Texture* tex_lut_atmosphere_multiscatter  = GetRenderTarget(Renderer_RenderTarget::lut_atmosphere_multiscatter);
        RHI_Texture* tex_lut_sky_view                 = GetRenderTarget(Renderer_RenderTarget::lut_sky_view);
        RHI_Texture* tex_cloud_noise                  = GetRenderTarget(Renderer_RenderTarget::cloud_noise);
        RHI_Texture* tex_cloud_shadow                 = GetRenderTarget(Renderer_RenderTarget::cloud_shadow);

        {
            RenderPass pass("skysphere");

            // the periodic refreshes below each own a different frame of a four frame cycle, landing
            // them all on the same frame made every fourth frame visibly longer than the rest
            const uint64_t frame         = Renderer::view().frame.frame;
            const bool sky_state_changed =
                m_pass_state.sky.state_changed_this_frame;
            const bool full_panorama = sky_state_changed || m_pass_state.sky.warmup_this_frame;
            const bool refresh_sky_view_lut = full_panorama || (frame & 7u) == 0u;

            // the cloud shadow map is centered on a texel snapped anchor that the shaders derive from
            // the camera and the sun, see cloud_shadow_plane_uv in cloud_shadow.hlsl. the map has to be
            // baked again on the frame the anchor moves to another texel, a bake on a fixed cadence
            // left it one texel off for up to three frames every time a moving camera crossed one.
            // in between the clouds drift a fraction of a texel, so the cadence itself can be slow
            bool cloud_shadow_anchor_moved = false;
            bool cloud_shadow_clear        = false;
            {
                const float base_altitude = 1500.0f; // cumulus_bottom_alt
                const float half_extent   = 8000.0f; // cloud_shadow_half_extent
                const float min_sun_y     = 0.087f;  // cloud_shadow_min_sun_y
                const Vector3 sun_dir     = m_frame_packet.valid && m_frame_packet.has_directional_light ? -m_frame_packet.sun_direction : Vector3(0.0f, 1.0f, 0.0f);
                const Vector3 camera      = Renderer::view().frame.camera_position;
                const float texel_size    = 2.0f * half_extent / static_cast<float>(tex_cloud_shadow->GetWidth());
                const float sun_y         = max(sun_dir.y, min_sun_y);
                const float lift          = (base_altitude - camera.y) / sun_y;
                const int32_t anchor_x    = static_cast<int32_t>(floorf((camera.x + sun_dir.x * lift) / texel_size + 0.5f));
                const int32_t anchor_z    = static_cast<int32_t>(floorf((camera.z + sun_dir.z * lift) / texel_size + 0.5f));
                cloud_shadow_anchor_moved = anchor_x != m_pass_state.sky.cloud_shadow_anchor_x || anchor_z != m_pass_state.sky.cloud_shadow_anchor_z;
                m_pass_state.sky.cloud_shadow_anchor_x = anchor_x;
                m_pass_state.sky.cloud_shadow_anchor_z = anchor_z;

                // a clear sky or a sun below the horizon bakes a map of ones, which only has to be done once
                cloud_shadow_clear = Renderer::view().frame.cloud_coverage <= 0.0f || sun_dir.y <= 0.0f;
            }
            const bool cloud_shadow_stays_clear = cloud_shadow_clear && m_pass_state.sky.cloud_shadow_clear;
            const bool refresh_cloud_shadow =
                sky_state_changed ||
                m_pass_state.sky.warmup_this_frame ||
                (!cloud_shadow_stays_clear && (cloud_shadow_anchor_moved || (frame & 31u) == 2u));

            // Slot 0 contains the authored sun, the empty editor's default light, or a
            // zero-intensity sentinel when no lights are visible in a loaded world.
            {
                // sky view lut, one small march per texel instead of integrating the atmosphere per panorama pixel
                if (refresh_sky_view_lut)
                {
                    pass.Shader(Renderer_Shader::skysphere_sky_view_lut_c, "skysphere_sky_view_lut");
                    pass.Bind(Renderer_BindingsUav::tex,  tex_lut_sky_view);
                    pass.Bind(Renderer_BindingsSrv::tex,  tex_lut_atmosphere_transmittance);
                    pass.Bind(Renderer_BindingsSrv::tex2, tex_lut_atmosphere_multiscatter);
                    pass.Dispatch(tex_lut_sky_view);
                    if (!pass.Ready())
                    {
                        m_pass_state.sky.first_frame = true;
                    }
                }

                // cumulus transmittance along the sun on the cloud base plane, the fog march samples it for sun shafts
                if (refresh_cloud_shadow)
                {
                    pass.Shader(Renderer_Shader::clouds_shadow_c, "cloud_shadow");
                    pass.Bind(Renderer_BindingsUav::tex,   tex_cloud_shadow);
                    pass.Bind(Renderer_BindingsSrv::tex3d, tex_cloud_noise);
                    pass.Dispatch(tex_cloud_shadow);
                    if (!pass.Ready())
                    {
                        m_pass_state.sky.first_frame = true;
                    }
                    m_pass_state.sky.cloud_shadow_clear = cloud_shadow_clear && pass.Ready();

                    // the raw bake has texel-rate edges that moire against the screen grid, blur and mips remove them
                    // One texel covers the same 62.5 m penumbra at 256x256.
                    Pass_Blur(tex_cloud_shadow, GetRenderTarget(Renderer_RenderTarget::blur), 1.0f, 0);
                    Pass_Downscale(tex_cloud_shadow, Renderer_DownsampleFilter::Average);
                }

                pass.Shader(Renderer_Shader::skysphere_c, "skysphere_atmospheric_scattering");
                pass.Bind(Renderer_BindingsUav::tex,  tex_skysphere);
                pass.Bind(Renderer_BindingsSrv::tex,  tex_lut_atmosphere_transmittance);
                pass.Bind(Renderer_BindingsSrv::tex2, tex_lut_atmosphere_multiscatter);
                pass.Bind(Renderer_BindingsSrv::tex3, tex_lut_sky_view); // catalog stars + procedural milky way, drawn into the panorama like before
                RHI_Texture* tex_stars = GetStandardTexture(Renderer_StandardTexture::Sky_stars);
                RHI_Texture* tex_grid  = GetStandardTexture(Renderer_StandardTexture::Sky_star_grid);
                pass.Bind(Renderer_BindingsSrv::tex5, tex_stars ? tex_stars : GetStandardTexture(Renderer_StandardTexture::Black));
                pass.Bind(Renderer_BindingsSrv::tex6, tex_grid  ? tex_grid  : GetStandardTexture(Renderer_StandardTexture::Black));

                // 0.0 in steady state selects the partial dispatch mode in the shader
                const float blend = m_pass_state.sky.warmup_this_frame ? m_pass_state.sky.warmup_blend : 1.0f;
                pass.Set(pass_skysphere::warmup_blend, full_panorama ? blend : 0.0f);

                if (full_panorama)
                {
                    pass.Dispatch(tex_skysphere);
                    if (!pass.Ready())
                    {
                        m_pass_state.sky.first_frame = true;
                    }
                }
                else
                {
                    // steady state dispatches one sixteenth of the threads, the shader cycles a 4x4 tile offset so every pixel refreshes every 16 frames
                    const uint32_t thread_group_size = 8;
                    const uint32_t quarter_w         = (tex_skysphere->GetWidth()  + 3) / 4;
                    const uint32_t quarter_h         = (tex_skysphere->GetHeight() + 3) / 4;
                    const uint32_t dispatch_x        = (quarter_w + thread_group_size - 1) / thread_group_size;
                    const uint32_t dispatch_y        = (quarter_h + thread_group_size - 1) / thread_group_size;
                    pass.Dispatch(dispatch_x, dispatch_y);
                    if (!pass.Ready())
                    {
                        m_pass_state.sky.first_frame = true;
                    }
                }
            }

            // averaging downsampler aligned with the 16-frame 4x4 tile refresh cycle, the ggx prefilter below is warmup only since clouds mostly drive diffuse ibl
            {
                const bool do_downscale = full_panorama || ((frame & 15u) == 1u);
                if (do_downscale)
                {
                    Pass_Downscale(tex_skysphere, Renderer_DownsampleFilter::Average);
                }

                if (m_pass_state.sky.warmup_this_frame)
                {
                    pass.Shader(Renderer_Shader::light_integration_c, "skysphere_filter");

                    const uint32_t mip_count = tex_skysphere->GetMipCount();
                    const uint32_t base_w    = tex_skysphere->GetWidth();
                    const uint32_t base_h    = tex_skysphere->GetHeight();
                    for (uint32_t mip_level = 1; mip_level < mip_count; mip_level++)
                    {
                        pass.Bind(Renderer_BindingsSrv::tex, tex_skysphere, 0, mip_level);
                        pass.Bind(Renderer_BindingsUav::tex, tex_skysphere, mip_level, 1);
                        pass.Set(pass_light_integration::mip_level, mip_level);
                        pass.Set(pass_light_integration::mip_count, mip_count);

                        // sized to the mip, not the base panorama, so no thread launches are wasted on bounds checks
                        const uint32_t mip_w      = max(1u, base_w >> mip_level);
                        const uint32_t mip_h      = max(1u, base_h >> mip_level);
                        const uint32_t dispatch_x = (mip_w + 7) / 8;
                        const uint32_t dispatch_y = (mip_h + 7) / 8;
                        pass.Dispatch(dispatch_x, dispatch_y);
                        if (!pass.Ready())
                        {
                            m_pass_state.sky.first_frame = true;
                        }
                    }
                }

                // rebuild l2 sh when the panorama mips are fresh, once a cloud environment exists
                // the sh comes from it instead and is rebuilt at the end of each of its bakes
                if (do_downscale && GetLightingEnvironment() == tex_skysphere)
                {
                    Pass_Skysphere_SH_Project();
                }
            }
        }

        Pass_Clouds_Environment();
    }

    void Renderer::Pass_Skysphere_SH_Project()
    {
        // the sky lights the scene through its clouds, the cloud environment is the panorama with
        // the clouds marched into it, the bare panorama only stands in until its first bake is done
        RHI_Texture* tex_skysphere = GetLightingEnvironment();
        RHI_Texture* tex_sky_sh    = GetRenderTarget(Renderer_RenderTarget::sky_sh);
        RHI_Shader* shader         = GetShader(Renderer_Shader::skysphere_sh_project_c);
        if (!tex_skysphere || !tex_sky_sh || !shader || !shader->IsCompiled())
        {
            return;
        }

        RenderPass pass("skysphere_sh_project", shader);
        pass.Bind(Renderer_BindingsSrv::tex, tex_skysphere);
        pass.Bind(Renderer_BindingsUav::tex, tex_sky_sh);
        pass.Dispatch(1, 1, 1);
    }

    void Renderer::Pass_Clouds_Render(uint32_t eye_layer)
    {
        RHI_Texture* tex_raw      = GetRenderTarget(Renderer_RenderTarget::cloud_raw);
        RHI_Texture* tex_distance = GetRenderTarget(Renderer_RenderTarget::cloud_raw_distance);

        RenderPass pass("clouds_render", Renderer_Shader::clouds_render_c);
        pass.Bind(Renderer_BindingsSrv::gbuffer_depth, Renderer_RenderTarget::gbuffer_depth, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex,           Renderer_RenderTarget::lut_atmosphere_transmittance);
        pass.Bind(Renderer_BindingsSrv::tex2,          Renderer_RenderTarget::lut_sky_view); // sky fill on the shaded side and the haze in front of far clouds
        pass.Bind(Renderer_BindingsSrv::tex3d,         Renderer_RenderTarget::cloud_noise);
        pass.Bind(Renderer_BindingsUav::tex,           tex_raw, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsUav::tex2,          tex_distance, rhi_all_mips, 0, eye_layer);
        const uint32_t dispatch_width  = (tex_raw->GetWidth() + 1) / 2;
        const uint32_t dispatch_height = (tex_raw->GetHeight() + 1) / 2;
        pass.Dispatch((dispatch_width + 7) / 8, (dispatch_height + 7) / 8);
    }

    void Renderer::Pass_Clouds_Temporal(uint32_t eye_layer)
    {
        const Renderer_RenderTarget resolved_targets[] = { Renderer_RenderTarget::cloud_resolved_0, Renderer_RenderTarget::cloud_resolved_1 };
        const Renderer_RenderTarget distance_targets[] = { Renderer_RenderTarget::cloud_resolved_distance_0, Renderer_RenderTarget::cloud_resolved_distance_1 };
        const uint32_t history_index = m_pass_state.cloud_history.Read();
        const uint32_t output_index  = m_pass_state.cloud_history.Write();
        RHI_Texture* tex_output          = GetRenderTarget(resolved_targets[output_index]);
        RHI_Texture* tex_output_distance = GetRenderTarget(distance_targets[output_index]);

        RenderPass pass("clouds_temporal", Renderer_Shader::clouds_temporal_c);
        pass.Bind(Renderer_BindingsSrv::gbuffer_depth, Renderer_RenderTarget::gbuffer_depth, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex,           Renderer_RenderTarget::cloud_raw, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex2,          Renderer_RenderTarget::cloud_raw_distance, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex3,          resolved_targets[history_index], rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex4,          distance_targets[history_index], rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex5,          Renderer_RenderTarget::gbuffer_depth_previous, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsUav::tex,           tex_output, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsUav::tex2,          tex_output_distance, rhi_all_mips, 0, eye_layer);
        pass.Set(pass_clouds::reset_history, !m_pass_state.cloud_history.valid);
        pass.Dispatch(tex_output);
    }

    void Renderer::Pass_Clouds_Composite(uint32_t eye_layer, RHI_Texture* tex_scene)
    {
        const Renderer_RenderTarget resolved_targets[] = { Renderer_RenderTarget::cloud_resolved_0, Renderer_RenderTarget::cloud_resolved_1 };
        const Renderer_RenderTarget distance_targets[] = { Renderer_RenderTarget::cloud_resolved_distance_0, Renderer_RenderTarget::cloud_resolved_distance_1 };
        const uint32_t output_index = m_pass_state.cloud_history.Write();

        RenderPass pass("clouds_composite", Renderer_Shader::clouds_composite_c);
        // Every invocation reads and writes its own scene pixel. The refraction snapshot needs colour only.
        pass.Set(pass_clouds::write_velocity, tex_scene == GetRenderTarget(Renderer_RenderTarget::frame_render));
        pass.Bind("tex_fog_extinction", Renderer_RenderTarget::fog_extinction);
        pass.Bind("tex_fog_air_source", m_pass_state.fog_source);
        pass.Bind("tex_fog_water_source", m_pass_state.fog_water_source);
        pass.Bind("tex_fog_scattering", Renderer_RenderTarget::fog_integrated);
        pass.Bind("tex_fog_transmittance", Renderer_RenderTarget::fog_transmittance);
        pass.Bind(Renderer_BindingsSrv::gbuffer_depth, Renderer_RenderTarget::gbuffer_depth, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex2,          resolved_targets[output_index], rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex3,          distance_targets[output_index], rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex4,          Renderer_RenderTarget::gbuffer_velocity, rhi_all_mips, 0, eye_layer);
        pass.Bind(Renderer_BindingsUav::tex,           tex_scene);
        pass.Bind(Renderer_BindingsUav::tex2,          Renderer_RenderTarget::cloud_velocity, rhi_all_mips, 0, eye_layer);
        pass.Dispatch(tex_scene, GetResolutionScale());
    }

    void Renderer::Pass_Clouds_Environment()
    {
        RHI_Texture* tex_environment = GetRenderTarget(Renderer_RenderTarget::cloud_environment);
        RHI_Texture* tex_staging     = GetRenderTarget(Renderer_RenderTarget::cloud_environment_staging);
        if (!tex_environment || !tex_staging)
        {
            return;
        }

        if (!(m_frame_packet.valid ? m_frame_packet.has_directional_light : (World::GetDirectionalLight() != nullptr)))
        {
            if (m_pass_state.cloud_environment.environment_dirty)
            {
                RHI_CommandList::ClearTexture(tex_environment, Color::standard_black);
                m_pass_state.cloud_environment.environment_dirty  = false;
                m_pass_state.cloud_environment.environment_baking = false;
                m_pass_state.cloud_environment.environment_strip  = 0;
            }
            m_pass_state.cloud_environment.environment_ready = false;
            return;
        }

        if (view().frame.cloud_coverage <= 0.0f)
        {
            // Switching back to clouds must start a fresh panorama, even if the
            // previous weather cleared part way through a rolling bake.
            m_pass_state.cloud_environment.environment_ready  = false;
            m_pass_state.cloud_environment.environment_dirty  = true;
            m_pass_state.cloud_environment.environment_baking = false;
            m_pass_state.cloud_environment.environment_strip  = 0;
            return;
        }

        // a sky change is answered at once, one strip a frame. the rolling refresh that follows
        // the drifting clouds bakes its strips on the frame of the four frame cycle that no
        // other sky refresh uses, see Pass_Skysphere
        const uint64_t frame     = Renderer::view().frame.frame;
        const bool cadence_frame = (frame & 31u) == 3u;
        if (m_pass_state.cloud_environment.environment_dirty)
        {
            m_pass_state.cloud_environment.environment_baking = true;
            m_pass_state.cloud_environment.environment_urgent = true;
            m_pass_state.cloud_environment.environment_strip  = 0;
            m_pass_state.cloud_environment.environment_dirty  = false;
        }
        else if (cadence_frame && !m_pass_state.cloud_environment.environment_baking)
        {
            m_pass_state.cloud_environment.environment_baking = true;
            m_pass_state.cloud_environment.environment_urgent = false;
            m_pass_state.cloud_environment.environment_strip  = 0;
        }

        if (!m_pass_state.cloud_environment.environment_baking)
        {
            return;
        }

        if (!m_pass_state.cloud_environment.environment_urgent && (frame & 3u) != 3u)
        {
            return;
        }

        RHI_Shader* shader = GetShader(Renderer_Shader::clouds_environment_c);
        if (!shader || !shader->IsCompiled())
        {
            return;
        }

        const uint32_t width  = tex_environment->GetWidth();
        const uint32_t height = tex_environment->GetHeight();
        const uint32_t strips = 8;
        const uint32_t strip_h = (height + strips - 1) / strips;
        const uint32_t strip   = m_pass_state.cloud_environment.environment_strip;

        {
            RenderPass pass("clouds_environment", shader);
            if (strip < strips)
            {
                const uint32_t y0   = strip * strip_h;
                const uint32_t y1   = min(height, y0 + strip_h);
                const uint32_t rows = y1 > y0 ? (y1 - y0) : 0;
                if (rows > 0)
                {
                    pass.Set(pass_clouds::environment_row, y0);
                    pass.Bind(Renderer_BindingsSrv::tex,   Renderer_RenderTarget::skysphere);
                    pass.Bind(Renderer_BindingsSrv::tex2,  Renderer_RenderTarget::lut_atmosphere_transmittance);
                    pass.Bind(Renderer_BindingsSrv::tex3,  Renderer_RenderTarget::lut_sky_view);
                    pass.Bind(Renderer_BindingsSrv::tex3d, Renderer_RenderTarget::cloud_noise);
                    pass.Bind(Renderer_BindingsUav::tex,   tex_staging);
                    pass.Dispatch((width + 7) / 8, (rows + 7) / 8);
                }

                // a pipeline that is still compiling drew nothing, the strip is tried again next time
                if (rows == 0 || pass.Ready())
                {
                    m_pass_state.cloud_environment.environment_strip++;
                }
            }
            else
            {
                // Glossy reflections read mip zero. Publish all eight strips together
                // so they never see a horizon split between two weather states.
                RHI_CommandList::Copy(tex_staging, tex_environment, false);
                Pass_Downscale(tex_environment, Renderer_DownsampleFilter::Average);

                pass.Shader(Renderer_Shader::light_integration_c, "clouds_environment_filter");
                const uint32_t mip_count = tex_environment->GetMipCount();
                const uint32_t base_w    = tex_environment->GetWidth();
                const uint32_t base_h    = tex_environment->GetHeight();
                for (uint32_t mip_level = 1; mip_level < mip_count; mip_level++)
                {
                    pass.Bind(Renderer_BindingsSrv::tex, tex_environment, 0, mip_level);
                    pass.Bind(Renderer_BindingsUav::tex, tex_environment, mip_level, 1);
                    pass.Set(pass_light_integration::mip_level, mip_level);
                    pass.Set(pass_light_integration::mip_count, mip_count);
                    pass.Dispatch((max(1u, base_w >> mip_level) + 7) / 8, (max(1u, base_h >> mip_level) + 7) / 8);
                }

                if (m_pass_state.cloud_environment.environment_urgent)
                {
                    // Both GI histories accumulated the previous sky while the
                    // new strips were being rendered. Keep them for normal drift.
                    m_pass_state.rt_gi_history.valid = false;
                }
                m_pass_state.cloud_environment.environment_baking = false;
                m_pass_state.cloud_environment.environment_strip  = 0;
                m_pass_state.cloud_environment.environment_ready  = true;
            }
        }

        // the bake just finished, the diffuse sky light follows the clouds so project the fresh environment
        if (!m_pass_state.cloud_environment.environment_baking)
        {
            Pass_Skysphere_SH_Project();
        }
    }

    bool Renderer::Pass_Clouds_Prepare(uint32_t eye_layer)
    {
        if (!(m_frame_packet.valid ? m_frame_packet.has_directional_light : (World::GetDirectionalLight() != nullptr)))
        {
            m_pass_state.cloud_history.valid = false;
            return false;
        }

        // a secondary view has its own camera, reprojecting the cloud history against it would
        // corrupt the primary camera's clouds, the validity flag is left alone so the primary
        // keeps accumulating where it left off
        if (IsSecondaryViewActive())
        {
            return false;
        }

        RHI_Shader* shader_render    = GetShader(Renderer_Shader::clouds_render_c);
        RHI_Shader* shader_temporal  = GetShader(Renderer_Shader::clouds_temporal_c);
        RHI_Shader* shader_composite = GetShader(Renderer_Shader::clouds_composite_c);
        if (!shader_render || !shader_render->IsCompiled() || !shader_temporal || !shader_temporal->IsCompiled() || !shader_composite || !shader_composite->IsCompiled())
        {
            m_pass_state.cloud_history.valid = false;
            return false;
        }

        RenderPass pass("clouds_prepare");
        Pass_Clouds_Render(eye_layer);
        Pass_Clouds_Temporal(eye_layer);
        return true;
    }

    void Renderer::Pass_Clouds(uint32_t eye_layer, bool last_eye)
    {
        Pass_Clouds_Composite(eye_layer, GetRenderTarget(Renderer_RenderTarget::frame_render));

        if (last_eye)
        {
            m_pass_state.cloud_history.Advance();
        }
    }

    bool Renderer::Pass_Lut_BrdfSpecular()
    {
        RHI_Texture* tex_lut_brdf_specular = GetRenderTarget(Renderer_RenderTarget::lut_brdf_specular);

        RenderPass pass("lut_brdf_specular", Renderer_Shader::light_integration_c);
        // Environment filtering starts at mip one. Mip zero selects the BRDF integral.
        pass.Set(pass_light_integration::mip_level, 0u);
        pass.Bind(Renderer_BindingsSrv::tex, GetStandardTexture(Renderer_StandardTexture::Black));
        pass.Bind(Renderer_BindingsUav::tex, tex_lut_brdf_specular);
        pass.Dispatch(tex_lut_brdf_specular);
        return pass.Ready();
    }

    bool Renderer::Pass_Lut_AtmosphericScattering()
    {
        RHI_Texture* tex_lut_atmosphere_transmittance = GetRenderTarget(Renderer_RenderTarget::lut_atmosphere_transmittance);
        RHI_Texture* tex_lut_atmosphere_multiscatter  = GetRenderTarget(Renderer_RenderTarget::lut_atmosphere_multiscatter);

        bool produced = true;
        RenderPass pass("lut_atmospheric_scattering");

        // transmittance lut
        pass.Shader(Renderer_Shader::skysphere_transmittance_lut_c, "lut_atmosphere_transmittance");
        pass.Bind(Renderer_BindingsUav::tex, tex_lut_atmosphere_transmittance);
        pass.Dispatch(tex_lut_atmosphere_transmittance);
        produced &= pass.Ready();

        // multi-scatter lut
        pass.Shader(Renderer_Shader::skysphere_multiscatter_lut_c, "lut_atmosphere_multiscatter");
        pass.Bind(Renderer_BindingsSrv::tex, tex_lut_atmosphere_transmittance);
        pass.Bind(Renderer_BindingsUav::tex, tex_lut_atmosphere_multiscatter);
        pass.Dispatch(tex_lut_atmosphere_multiscatter);
        produced &= pass.Ready();

        return produced;
    }

    bool Renderer::Pass_CloudNoise()
    {
        // bakes the 3d noise volume sampled by the cloud passes
        // expensive but only runs once at startup
        RHI_Texture* tex_cloud_noise = GetRenderTarget(Renderer_RenderTarget::cloud_noise);
        if (!tex_cloud_noise)
        {
            return false;
        }

        RHI_Shader* shader = GetShader(Renderer_Shader::clouds_noise_c);
        if (!shader || !shader->IsCompiled())
        {
            return false;
        }

        RenderPass pass("cloud_noise", shader);
        pass.Bind(Renderer_BindingsUav::tex3d, tex_cloud_noise);
        pass.Dispatch(tex_cloud_noise);
        return pass.Ready();
    }

    void Renderer::Pass_WindField()
    {
        RHI_Texture* tex_wind = GetRenderTarget(Renderer_RenderTarget::wind_field);
        if (!tex_wind)
        {
            return;
        }

        RHI_Shader* shader = GetShader(Renderer_Shader::wind_field_c);
        if (!shader || !shader->IsCompiled())
        {
            return;
        }

        RenderPass pass("wind_field", shader);
        pass.Bind(Renderer_BindingsUav::tex, tex_wind);
        pass.Dispatch(tex_wind);
    }

    void Renderer::Pass_CarRain()
    {
        SurfaceWaterState& state = m_pass_state.surface_water;
        const SurfaceWater& water = state.frame;
        if (!water.width || !water.height || water.paint.empty())
            return;

        // Upload the immutable car geometry only when the body changes. The
        // simulation buffers stay resident across frames and camera changes.
        if (!state.geometry || state.version != water.version)
        {
            state.version = water.version;
            state.initialized = false;
            CreateCarRainTargets(water.width, water.height, water.surface.data());
            state.geometry = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, 8, water.width * water.height, water.geometry.data(), false, "rain_geometry");
            state.film = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, water.width * water.height, nullptr, false, "rain_film");
            state.paint = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, static_cast<uint32_t>(water.paint.size()), water.paint.data(), false, "rain_paint");
        }
        if (!water.active)
            return;

        // Once both the coating and the last film have dried, wipe the pool
        // once and let dry cars skip all water dispatches until the next shower.
        const bool raining     = water.rain > 0.0f && water.exposure > 0.0f;
        const bool dried       = state.wet && !raining && !water.wheel_water && water.wetness <= 0.0f && water.clock - state.last_rain >= water.micro_life;
        const bool reset_water = !state.initialized || state.reset != water.reset || dried;
        const bool reset_dirt  = !state.initialized || state.dirt_version != water.dirt_version;
        const bool reset_wear  = !state.initialized || state.wear_version != water.wear_version;
        const uint32_t reset   = (reset_water ? 1u : 0u) | (reset_dirt ? 2u : 0u) | (reset_wear ? 4u : 0u);
        const bool warmup      = reset_water && water.prewarm && raining;
        const float dt         = clamp(water.delta_time, 0.0f, 0.05f);
        if (!reset && !state.command_count && (dt == 0.0f || (!raining && !state.wet && !water.dirt_dirty)))
            return;

        RHI_Shader* clear    = GetShader(Renderer_Shader::car_rain_clear_c);
        RHI_Shader* move     = GetShader(Renderer_Shader::car_rain_simulate_c);
        RHI_Shader* wipe     = GetShader(Renderer_Shader::car_rain_wipe_c);
        RHI_Shader* spawn    = GetShader(Renderer_Shader::car_rain_spawn_c);
        RHI_Shader* spatial  = GetShader(Renderer_Shader::car_rain_spatial_c);
        RHI_Shader* erode    = GetShader(Renderer_Shader::car_dirt_erode_c);
        RHI_Shader* deposit  = GetShader(Renderer_Shader::car_dirt_deposit_c);
        for (RHI_Shader* shader : { clear, move, spawn, spatial, erode, deposit })
        {
            if (!shader || !shader->IsCompiled())
                return;
        }

        // The steps must start together. A skipped clear leaves the free list empty for good, and
        // a skipped insert leaves links that loop, which hangs the GPU in the neighbour search.
        bool pipelines_ready = true;
        for (RHI_Shader* shader : { clear, move, spawn, spatial, erode, deposit })
        {
            RHI_PipelineState pso;
            pso.name = shader->GetObjectName().c_str();
            pso.shaders[RHI_Shader_Type::Compute] = shader;
            pso.Prepare();
            RHI_Pipeline* pipeline = nullptr;
            RHI_Device::GetOrCreatePipeline(pso, pipeline);
            pipelines_ready &= pipeline != nullptr;
        }
        if (!pipelines_ready)
            return;

        if (!state.particles)
        {
            // RainParticle, free stack and spatial hash, neighbour/merge lists, RainLoad.
            state.particles = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, 64, CAR_RAIN_CAPACITY, nullptr, false, "rain_particles");
            state.pool      = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, 4, 1u + CAR_RAIN_CAPACITY + CAR_RAIN_GRID_SIZE, nullptr, false, "rain_pool");
            state.links     = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, 16, CAR_RAIN_CAPACITY, nullptr, false, "rain_links");
#if defined(API_GRAPHICS_WEBGPU)
            constexpr uint32_t load_stride = 32; // wgsl pads a struct that starts with a float3 to 16 bytes
#else
            constexpr uint32_t load_stride = 20;
#endif
            state.loads     = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, load_stride, CAR_RAIN_CAPACITY, nullptr, false, "rain_loads");
        }

        state.reset        = water.reset;
        state.dirt_version = water.dirt_version;
        state.wear_version = water.wear_version;
        state.initialized  = true;
        if (reset_water)
            state.wet = false;
        if (raining || water.wheel_water)
        {
            state.last_rain = water.clock;
            state.wet = true;
        }

        const uint32_t paint_count = static_cast<uint32_t>(water.paint.size());
        constexpr uint32_t groups = (CAR_RAIN_CAPACITY + 63u) / 64u;
        RenderPass pass("car_rain");
        ++state.seed;
        auto begin = [&](RHI_Shader* shader)
        {
            pass.Shader(shader);
            pass.Set(pass_car_rain::specific, water.specific);
            pass.Set(pass_car_rain::dt, dt);
            pass.Set(pass_car_rain::air, water.air);
            pass.Set(pass_car_rain::dryness, water.dryness);
            pass.Set(pass_car_rain::gravity, water.gravity);
            pass.Set(pass_car_rain::rain, water.rain);
            pass.Set(pass_car_rain::exposure, water.exposure);
            pass.Set(pass_car_rain::seed, state.seed);
            pass.Set(pass_car_rain::paint_count, paint_count);
            pass.Set(pass_car_rain::dirty, water.dirt_dirty ? 1u : 0u);
        };
        auto bind_dirt = [&]()
        {
            pass.Bind("tex_car_dirt_color_uav", Renderer_RenderTarget::car_dirt_color);
            pass.Bind("tex_car_dirt_state_uav", Renderer_RenderTarget::car_dirt_state);
            pass.Bind("tex_car_dirt_wear_uav", Renderer_RenderTarget::car_dirt_wear);
        };
        auto bind_drops = [&]()
        {
            pass.Bind("rain_particles", state.particles.get());
            pass.Bind("rain_pool", state.pool.get());
        };
        auto bind_film = [&]()
        {
            pass.Bind("tex_car_rain_micro_uav", Renderer_RenderTarget::car_rain_micro);
            pass.Bind("tex_car_rain_ids_uav", Renderer_RenderTarget::car_rain_ids);
            pass.Bind("rain_film", state.film.get());
        };

        if (state.wet && !reset_water && !reset_dirt && dt > 0.0f)
        {
            begin(move);
            bind_drops();
            pass.Bind("rain_links", state.links.get());
            bind_dirt();
            bind_film();
            pass.Bind("rain_geometry", state.geometry.get());
            pass.Bind("rain_draw", Renderer_Buffer::CarRainDrops);
            pass.Bind("rain_loads", state.loads.get());
            pass.Dispatch(groups, 1);
        }
        if (state.wet || reset)
        {
            begin(clear);
            bind_drops();
            bind_dirt();
            bind_film();
            pass.Bind("rain_loads", state.loads.get());
            pass.Set(pass_car_rain::reset, reset);
            // Even a tiny test panel must clear the whole particle free list and grid.
            const uint32_t columns = (water.width + 7u) / 8u;
            pass.Dispatch(columns, max((water.height + 7u) / 8u, (CAR_RAIN_GRID_SIZE + columns * 64u - 1u) / (columns * 64u)));
        }

        // Finish gathering and releasing each blade's water before the next
        // visits the overlap. Both sweeps precede this frame's new impacts.
        for (size_t i = 0; i < water.wipers.size(); ++i)
        {
            const SurfaceWiper& previous = state.previous_wipers[i];
            const SurfaceWiper& current = water.wipers[i];
            if (!state.wet || reset_water || dt <= 0.0f || !water.windshield_count || !previous.active ||
                !current.active || !wipe || !wipe->IsCompiled() ||
                (Vector3::DistanceSquared(previous.end, current.end) < 1e-10f &&
                 Vector3::DistanceSquared(previous.start, current.start) < 1e-10f))
                continue;

            pass.Shader(wipe);
            pass.Set(pass_car_rain::previous_start, previous.start);
            pass.Set(pass_car_rain::previous_end, previous.end);
            pass.Set(pass_car_rain::current_start, current.start);
            pass.Set(pass_car_rain::current_end, current.end);
            pass.Set(pass_car_rain::dt, water.delta_time);
            pass.Set(pass_car_rain::count, water.windshield_count);
            for (uint32_t phase : { pass_car_rain::gather, pass_car_rain::release })
            {
                pass.Set(pass_car_rain::phase, phase);
                bind_drops();
                pass.Bind("rain_geometry", state.geometry.get());
                pass.Bind("rain_paint", state.paint.get());
                pass.Bind("rain_loads", state.loads.get());
                pass.Bind("rain_film", state.film.get());
                pass.Bind("tex_car_rain_micro_uav", Renderer_RenderTarget::car_rain_micro);
                const uint32_t count = water.windshield_count + (phase == pass_car_rain::gather ? CAR_RAIN_CAPACITY : 0u);
                pass.Dispatch((count + 63u) / 64u, 1);
            }
        }
        state.previous_wipers = water.wipers;
        if (!state.wet)
            state.previous_wipers = {};

        if (raining && (dt > 0.0f || warmup))
        {
            begin(spawn);
            bind_drops();
            pass.Bind("rain_geometry", state.geometry.get());
            pass.Bind("rain_paint", state.paint.get());
            pass.Bind("rain_loads", state.loads.get());
            pass.Bind("tex_car_rain_micro_uav", Renderer_RenderTarget::car_rain_micro);
            const uint32_t samples = min(paint_count, warmup ? 524288u : 8192u);
            pass.Set(pass_car_rain::count, samples);
            pass.Set(pass_car_rain::warmup, warmup ? 1u : 0u);
            pass.Dispatch((samples + 63u) / 64u, 1);
        }
        // Wheel spray can add runoff. Finish all allocations before building
        // the neighbour list and freeing absorbed droplets.
        if (state.command_count)
        {
            begin(deposit);
            bind_dirt();
            bind_drops();
            pass.Bind("rain_loads", state.loads.get());
            pass.Bind("rain_geometry", state.geometry.get());
            pass.Bind("rain_paint", state.paint.get());
            pass.Bind("car_dirt_commands", Renderer_Buffer::CarDirtCommands);
            pass.Set(pass_car_rain::offset, m_frame_resource_index * SurfaceWater::dirt_commands_max);
            pass.Set(pass_car_rain::count, state.command_count);
            pass.Dispatch(state.command_count, water.soil_body ? 128u : 1u);
        }
        if (state.wet)
        {
            begin(spatial);
            pass.Set(pass_car_rain::reset, reset);
            for (uint32_t phase : { pass_car_rain::insert, pass_car_rain::target, pass_car_rain::merge })
            {
                pass.Set(pass_car_rain::phase, phase);
                bind_drops();
                pass.Bind("rain_links", state.links.get());
                pass.Bind("rain_geometry", state.geometry.get());
                pass.Bind("rain_draw", Renderer_Buffer::CarRainDrops);
                pass.Bind("rain_loads", state.loads.get());
                pass.Bind("tex_car_rain_ids_uav", Renderer_RenderTarget::car_rain_ids);
                pass.Dispatch(groups, 1);
            }
        }

        if (water.dirt_dirty && dt > 0.0f)
        {
            begin(erode);
            bind_dirt();
            pass.Bind("rain_geometry", state.geometry.get());
            pass.Bind("rain_paint", state.paint.get());
            pass.Dispatch((paint_count + 2047u) / 2048u, 1);
        }
    }
}
