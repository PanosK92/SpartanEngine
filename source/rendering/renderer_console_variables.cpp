/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================================
#include "pch.h"
#include "renderer.h"
#include "../commands/console/console_commands.h"
#include "../display/display.h"
#include "../profiling/profiler.h"
#include "../rhi/device.h"
#include "../rhi/viewport.h"
#include "../rhi/swap_chain.h"
#include "../rhi/vendor_technology.h"
#include "../rhi/frame_generation.h"
#include "../xr/xr.h"
//==============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        // callbacks for cascading changes and validation

        void on_resolution_scale_change(const CVarVariant& value)
        {
            float v = clamp(get<float>(value), 0.25f, 1.0f);
            *ConsoleRegistry::Get().Find("r.resolution_scale")->m_value_ptr = v;
            if (Xr::IsSessionRunning() && Xr::GetStereoMode())
            {
                Renderer::RecreateRenderTargets();
            }
        }

        void on_resolution_output_match_viewport_change(const CVarVariant& value)
        {
            if (get<float>(value) != 0.0f && Renderer::GetFrameNumber() > 1 && !Renderer::IsStereoView())
            {
                const RHI_Viewport& viewport = Renderer::GetViewport();
                const uint32_t width         = static_cast<uint32_t>(viewport.width);
                const uint32_t height        = static_cast<uint32_t>(viewport.height);
                if (RHI_Device::IsValidResolution(width, height))
                {
                    Renderer::SetResolutionOutput(width, height);
                }
            }
        }

        void on_restir_pt_scale_change(const CVarVariant& value)
        {
            float v = clamp(get<float>(value), 0.1f, 1.0f);
            *ConsoleRegistry::Get().Find("r.restir_pt_scale")->m_value_ptr = v;
        }

        void on_hdr_change(const CVarVariant& value)
        {
            if (get<float>(value) == 1.0f && !Display::GetHdr())
            {
                SP_LOG_WARNING("This display doesn't support HDR");
                *ConsoleRegistry::Get().Find("r.hdr")->m_value_ptr = 0.0f;
                return;
            }

            if (RHI_SwapChain* swapchain = RHI_Device::GetSwapChain())
            {
                swapchain->SetHdr(get<float>(value) != 0.0f);
            }

            SP_FIRE_EVENT(EventType::HdrToggled);
        }

        void on_vsync_change(const CVarVariant& value)
        {
            if (RHI_SwapChain* swapchain = RHI_Device::GetSwapChain())
            {
                swapchain->SetVsync(get<float>(value) != 0.0f);
            }
        }

        void on_frame_generation_change(const CVarVariant& value)
        {
            // a value loaded before the swapchain exists is applied by the renderer once it creates it
            RHI_SwapChain* swapchain = RHI_Device::GetSwapChain();
            if (!swapchain)
            {
                return;
            }

            // the setting stays on without a vendor upscaler, so frame generation returns with the next one and the order settings load in doesn't matter
            const bool enabled = get<float>(value) != 0.0f;
            if (enabled && RHI_FrameGeneration::GetSelectedVendor() == RHI_FrameGeneration_Vendor::None)
            {
                SP_LOG_INFO("Frame generation starts once DLSS, XeSS or FSR is the upscaler");
            }

            swapchain->SetFrameGeneration(enabled);
        }

        void on_vrs_change(const CVarVariant& value)
        {
            if (get<float>(value) == 1.0f && !RHI_Device::Caps().vrs)
            {
                SP_LOG_WARNING("This GPU doesn't support variable rate shading");
                *ConsoleRegistry::Get().Find("r.variable_rate_shading")->m_value_ptr = 0.0f;
            }
        }

        void on_path_tracing_change(const CVarVariant& value)
        {
            if (get<float>(value) != 0.0f)
                cvar_restir_pt.SetValue(0.0f);
        }

        void on_restir_change(const CVarVariant& value)
        {
            if (get<float>(value) != 0.0f)
                cvar_path_tracing.SetValue(0.0f);
        }

        float bounded_option(const CVarVariant& value, float maximum)
        {
            const float option = get<float>(value);
            return isfinite(option) ? clamp(roundf(option), 0.0f, maximum) : 0.0f;
        }

        float lighting_option(const CVarVariant& value)
        {
            const float mode = bounded_option(value, 2.0f);
            if (!RHI_Device::Caps().ray_tracing || (mode == 2.0f && !Renderer::SupportsSplitRc()))
            {
                return 0.0f;
            }
            return mode;
        }

        // Every GPU has reflections, ray traced where it can and screen space everywhere else.
        float reflections_option(const CVarVariant& value)
        {
            return bounded_option(value, 2.0f) == 1.0f ? 1.0f : lighting_option(value);
        }

        // SetValue updates storage directly. Only the initiating console write runs a callback.
        void on_ray_traced_reflections_change(const CVarVariant& value)
        {
            const float mode = reflections_option(value);
            cvar_ray_traced_reflections.SetValue(mode);
            if (mode == 2.0f)
            {
                cvar_split_rc_specular.SetValue(max(1.0f, cvar_split_rc_specular.GetValue()));
            }
            else
            {
                cvar_split_rc_previous_reflections.SetValue(mode);
                cvar_split_rc_specular.SetValue(0.0f);
            }
        }

        void on_split_rc_specular_change(const CVarVariant& value)
        {
            const float mode = Renderer::SupportsSplitRc() ? bounded_option(value, 3.0f) : 0.0f;
            cvar_split_rc_specular.SetValue(mode);
            if (mode > 0.0f)
            {
                if (cvar_ray_traced_reflections.GetValue() != 2.0f)
                {
                    cvar_split_rc_previous_reflections.SetValue(cvar_ray_traced_reflections.GetValue());
                }
                cvar_ray_traced_reflections.SetValue(2.0f);
            }
            else if (cvar_ray_traced_reflections.GetValue() == 2.0f)
            {
                cvar_ray_traced_reflections.SetValue(reflections_option(cvar_split_rc_previous_reflections.GetValue()));
            }
        }

        void on_split_rc_contact_change(const CVarVariant& value)
        {
            cvar_split_rc_contact.SetValue(bounded_option(value, 2.0f));
        }

        void on_split_rc_interval_change(const CVarVariant& value)
        {
            const float scale = get<float>(value);
            cvar_split_rc_interval.SetValue(isfinite(scale) ? roundf(clamp(scale, 0.65f, 4.0f) * 20.0f) / 20.0f : 1.0f);
        }

        float shadow_option(const CVarVariant& value)
        {
            return RHI_Device::Caps().ray_tracing ? bounded_option(value, 1.0f) : 0.0f;
        }

        // Old scripts set both groups together and read whether either group is enabled.
        void on_ray_traced_shadows_change(const CVarVariant& value)
        {
            const float enabled = shadow_option(value);
            cvar_ray_traced_sun_shadows.SetValue(enabled);
            cvar_ray_traced_local_shadows.SetValue(enabled);
            cvar_ray_traced_shadows.SetValue(enabled);
        }

        template<TConsoleVar<float>& group>
        void on_shadow_group_change(const CVarVariant& value)
        {
            group.SetValue(shadow_option(value));
            cvar_ray_traced_shadows.SetValue(max(cvar_ray_traced_sun_shadows.GetValue(), cvar_ray_traced_local_shadows.GetValue()));
        }

        void on_ray_traced_gi_change(const CVarVariant& value)
        {
            cvar_ray_traced_gi.SetValue(lighting_option(value));
        }

        void on_split_rc_enabled_change(const CVarVariant& value)
        {
            cvar_split_rc_enabled.SetValue(bounded_option(value, 1.0f));
        }

        template<TConsoleVar<float>& quality>
        void on_ray_tracing_quality_change(const CVarVariant& value)
        {
            quality.SetValue(bounded_option(value, 3.0f));
        }

        void on_split_rc_ray_rate_change(const CVarVariant& value)
        {
            cvar_split_rc_ray_rate.SetValue(bounded_option(value, 3.0f));
        }

        void on_split_rc_ray_mips_change(const CVarVariant& value)
        {
            cvar_split_rc_ray_mips.SetValue(bounded_option(value, 1.0f));
        }

        void on_split_rc_multibounce_change(const CVarVariant& value)
        {
            cvar_split_rc_multibounce.SetValue(bounded_option(value, 3.0f));
        }

        void on_split_rc_previous_reflections_change(const CVarVariant& value)
        {
            cvar_split_rc_previous_reflections.SetValue(bounded_option(value, 1.0f));
        }

        void on_mesh_shaders_change(const CVarVariant& value)
        {
            if (get<float>(value) == 1.0f && !RHI_Device::Caps().mesh_shaders)
            {
                SP_LOG_WARNING("This GPU doesn't support mesh shaders");
                *ConsoleRegistry::Get().Find("r.mesh_shaders")->m_value_ptr = 0.0f;
            }
        }

        void on_antialiasing_change(const CVarVariant& value)
        {
            const auto requested = static_cast<Renderer_AntiAliasing_Upsampling>(get<float>(value));
            const auto method = RHI_VendorTechnology::ResolveUpscaler(requested);
            if (method != requested)
            {
                *ConsoleRegistry::Get().Find("r.antialiasing_upsampling")->m_value_ptr = static_cast<float>(method);
            }

            if (method == Renderer_AntiAliasing_Upsampling::AA_Taau_Upscale_Taau || RHI_VendorTechnology::IsVendorUpscaler(method))
            {
                RHI_VendorTechnology::ResetHistory();
                Renderer::ResetTaauHistory();
            }

            // frame generation comes from the upscaler's vendor
            if (RHI_SwapChain* swapchain = RHI_Device::GetSwapChain())
            {
                swapchain->SetFrameGeneration(cvar_frame_generation.GetValueAs<bool>());
            }
        }

        void on_performance_metrics_change(const CVarVariant& value)
        {
            static bool was_enabled = false;
            bool is_enabled = get<float>(value) != 0.0f;
            if (!was_enabled && is_enabled)
            {
                Profiler::ClearMetrics();
            }
            was_enabled = is_enabled;
        }
    }

    // debug visualization
    TConsoleVar<float> cvar_aabb                           ("r.aabb",                           0.0f,   "draw axis-aligned bounding boxes");
    TConsoleVar<float> cvar_volumes                        ("r.volumes",                        0.0f,   "draw volume components (audio and reverb regions)");
    TConsoleVar<float> cvar_picking_ray                    ("r.picking_ray",                    0.0f,   "draw picking ray");
    TConsoleVar<float> cvar_grid                           ("r.grid",                           0.0f,   "draw editor grid");
    TConsoleVar<float> cvar_transform_handle               ("r.transform_handle",               1.0f,   "draw transform handles");
    TConsoleVar<float> cvar_transform_snap                 ("r.transform_snap",                 1.0f,   "snap transform handles");
    TConsoleVar<float> cvar_transform_snap_translate       ("r.transform_snap_translate",       0.1f,   "translate snap step");
    TConsoleVar<float> cvar_transform_snap_rotate          ("r.transform_snap_rotate",          10.0f,  "rotate snap step in degrees");
    TConsoleVar<float> cvar_transform_snap_scale           ("r.transform_snap_scale",           0.1f,   "scale snap step");
    TConsoleVar<float> cvar_selection_outline              ("r.selection_outline",              1.0f,   "draw selection outline");
    TConsoleVar<float> cvar_entity_icons                   ("r.entity_icons",                   1.0f,   "draw entity icons and debug visuals");
    TConsoleVar<float> cvar_render_thread                  ("r.render_thread",                  1.0f,   "execute gpu command recording and presentation on a dedicated render thread (0 = main thread, 1 = dedicated render thread)");
    TConsoleVar<float> cvar_text_3d                        ("r.text_3d",                        1.0f,   "draw 3d text meshes in the world");
    TConsoleVar<float> cvar_performance_metrics            ("r.performance_metrics",            1.0f,   "performance overlay, 1 full, 2 compact", on_performance_metrics_change);
    TConsoleVar<float> cvar_performance_gpu_passes         ("r.performance_gpu_passes",         0.0f,   "show the three most expensive timed GPU passes in the full performance overlay");
    TConsoleVar<float> cvar_screenshot_ui                  ("r.screenshot_ui",                  0.0f,   "screenshots capture the whole editor window, ui included");
    TConsoleVar<float> cvar_screenshot_exr                 ("r.screenshot_exr",                 0.0f,   "screenshots also save the frame as a linear float exr, a large file for compositing tools, not for viewing");
    TConsoleVar<float> cvar_watermark                      ("r.watermark",                      0.0f,   "draw the author watermark over the final image, renders and screenshots included, reset on every world load so only worlds that ask for it get it");
    TConsoleVar<float> cvar_watermark_interval             ("r.watermark_interval",             30.0f,  "seconds the watermark stays in one corner before it moves");
    TConsoleVar<float> cvar_physics                        ("r.physics",                        0.0f,   "draw physics debug");
    TConsoleVar<float> cvar_ragdoll                        ("r.ragdoll",                        0.0f,   "draw ragdoll capsules and joints in play mode");
    TConsoleVar<float> cvar_wireframe                      ("r.wireframe",                      0.0f,   "render in wireframe mode");
    TConsoleVar<float> cvar_debug_view                     ("r.debug_view",                     0.0f,   "show a render target in place of the final image, 0 off, n shows Renderer_RenderTarget n - 1 (color 2d targets only)");
    // post-processing                                                                                  
    TConsoleVar<float> cvar_bloom                          ("r.bloom",                          1.0f,   "lens scattering strength, 1 redistributes about 4 percent of light, 0 disables");
    TConsoleVar<float> cvar_bloom_scatter                  ("r.bloom_scatter",                  0.8f,   "bloom halo spread, 0.05 to 0.95, higher is wider");
    TConsoleVar<float> cvar_mist_density                   ("r.atmosphere.mist_density",        1.0f,   "additional haze and mist density; 0 is clear air, baseline atmospheric scattering always remains");
    TConsoleVar<float> cvar_fog_debug                      ("r.fog.debug",                      0.0f,   "volume inspection: 0 composed, 1 scattering, 2 transmittance, 3 surface lighting");
    TConsoleVar<float> cvar_mist_height                    ("r.atmosphere.mist_height",         300.0f, "altitude scale of additional haze in metres; does not change baseline atmospheric air");
    TConsoleVar<float> cvar_ground_mist                    ("r.atmosphere.ground_mist",         1.0f,   "ground mist relative to mist density, strongest in sheltered valleys");
    TConsoleVar<float> cvar_mist_variation                 ("r.atmosphere.mist_variation",      0.65f,  "wind driven variation in additional mist, 0 to 1");
    TConsoleVar<float> cvar_cloud_motion                   ("r.atmosphere.cloud_motion",        1.0f,   "animate cloud drift and shape changes independently of the day cycle");
    TConsoleVar<float> cvar_ssao                           ("r.ssao",                           1.0f,   "screen space ambient occlusion, bypassed by Split RC GI and path tracing");
    TConsoleVar<float> cvar_ssao_half_res                  ("r.ssao_half_res",                  -1.0f,  "half-resolution ssao (-1 = auto above 1440p, 0 = full-res, 1 = half-res)");
    TConsoleVar<float> cvar_subsurface_scattering          ("r.subsurface_scattering",          1.0f,   "screen space subsurface scattering for materials with a subsurface radius (skin, wax, marble), 0 falls back to wrapped diffuse");
    TConsoleVar<float> cvar_split_rc_enabled                ("r.split_rc.enabled", 1.0f, "Enable the selected Split RC outputs", on_split_rc_enabled_change);
    TConsoleVar<float> cvar_split_rc_ray_rate               ("r.split_rc.ray_rate", 2.0f, "New GI rays per update (0 Full, 1 Half, 2 Quarter, 3 Double)", on_split_rc_ray_rate_change);
    TConsoleVar<float> cvar_split_rc_ray_mips               ("r.split_rc.ray_mips", 0.0f, "Filter indirect hit textures by ray footprint", on_split_rc_ray_mips_change);
    TConsoleVar<float> cvar_split_rc_multibounce            ("r.split_rc.multibounce", 1.0f, "Saved hit refresh (0 Off, 1 per 4x4, 2 Full, 3 Fine with half spacing and longer convergence)", on_split_rc_multibounce_change);
    TConsoleVar<float> cvar_split_rc_contact                ("r.split_rc.contact", 0.0f, "Directional contact shadows (0 Off, 1 Adaptive, 2 Full)", on_split_rc_contact_change);
    TConsoleVar<float> cvar_split_rc_specular               ("r.split_rc.specular", 0.0f, "Split RC reflections (0 Off, 1 On, 2 Specular Only, 3 C3 Radiance)", on_split_rc_specular_change);
    TConsoleVar<float> cvar_split_rc_interval               ("r.split_rc.interval", 1.0f, "First cutoff multiplier, 0.65 to 4.00", on_split_rc_interval_change);
    TConsoleVar<float> cvar_split_rc_previous_reflections   ("r.split_rc.previous_reflections", 1.0f, "Deferred reflection choice restored when Specular is turned off", on_split_rc_previous_reflections_change);
    TConsoleVar<float> cvar_reflection_quality             ("r.reflection_quality",             0.0f,   "RT reflection pixels before checkerboarding (0 Auto, 1 Quarter, 2 Half, 3 Full)", on_ray_tracing_quality_change<cvar_reflection_quality>);
    TConsoleVar<float> cvar_shadow_quality                 ("r.shadow_quality",                 0.0f,   "RT shadow pixels before checkerboarding (0 Auto, 1 Quarter, 2 Half, 3 Full)", on_ray_tracing_quality_change<cvar_shadow_quality>);
    TConsoleVar<float> cvar_ray_traced_reflections         ("r.ray_traced_reflections",         1.0f, "Reflections (0 Off, 1 On, 2 Split RC). On is ray traced where the GPU can, screen space everywhere else", on_ray_traced_reflections_change);
    TConsoleVar<float> cvar_ray_traced_sun_shadows         ("r.ray_traced_sun_shadows",         static_cast<float>(RHI_Device::Caps().ray_tracing), "Trace sun shadows in deferred lighting and at ray hits", on_shadow_group_change<cvar_ray_traced_sun_shadows>);
    TConsoleVar<float> cvar_ray_traced_local_shadows       ("r.ray_traced_local_shadows",       static_cast<float>(RHI_Device::Caps().ray_tracing), "Trace point, spot and area light shadows in deferred lighting, GI and both path tracers", on_shadow_group_change<cvar_ray_traced_local_shadows>);
    TConsoleVar<float> cvar_ray_traced_shadows             ("r.ray_traced_shadows",             static_cast<float>(RHI_Device::Caps().ray_tracing), "Legacy command. Sets both RT shadow options and reads back whether either is enabled", on_ray_traced_shadows_change);
    TConsoleVar<float> cvar_ray_traced_gi                  ("r.ray_traced_gi",                  static_cast<float>(RHI_Device::Caps().ray_tracing), "Diffuse GI (0 Off, 1 Aether, 2 Split RC)", on_ray_traced_gi_change);
    TConsoleVar<float> cvar_ray_traced_gi_debug            ("r.ray_traced_gi_debug",            0.0f,   "ray traced gi debug view: 0 off, 1 raw irradiance, 2 probe placement & adaptive heatmap, 3 radiance cache, 4 screen-trace vs hwrt hits");
    TConsoleVar<float> cvar_rt_half_res                    ("r.rt_half_res",                    -1.0f,  "Auto RT shadow and reflection quality (-1 halves both axes above 1440p, 0 full, 1 halve both axes)");
    TConsoleVar<float> cvar_path_tracing                   ("r.path_tracing",                   0.0f,   "progressive full-frame path tracing, bypasses raster rendering (requires hardware ray tracing, mono viewport)", on_path_tracing_change);
    TConsoleVar<float> cvar_path_tracing_denoise           ("r.path_tracing_denoise",           0.0f,   "display a spatial NRD preview of completed reference samples");
    TConsoleVar<float> cvar_path_tracing_bounces           ("r.path_tracing_bounces",           8.0f,   "maximum path scattering events (1-32)");
    TConsoleVar<float> cvar_restir_pt                      ("r.restir_pt",                      0.0f,   "unified ReSTIR path tracing for direct and indirect surface lighting", on_restir_change);
    TConsoleVar<float> cvar_restir_pt_async                ("r.restir_pt_async",                0.0f,   "run ReSTIR tracing and denoising on a separate compute list");
    TConsoleVar<float> cvar_restir_pt_emissive_pool        ("r.restir_pt_emissive_pool",        1.0f,   "sample flat color emissive triangles directly, 0 leaves emitters to brdf bounces");
    TConsoleVar<float> cvar_restir_pt_reference            ("r.restir_pt_reference",            0.0f,   "validation: 0 normal, 1 reference path sum, 2 initial RIS, 3 temporal, 4 spatial, 5 spatial without temporal history, 6 full reuse without duplication map; modes 1-6 bypass denoising");
    TConsoleVar<float> cvar_restir_pt_scale                ("r.restir_pt_scale",                1.0f,   "restir resolution scale (0.1-1.0)", on_restir_pt_scale_change);
    TConsoleVar<float> cvar_motion_blur                    ("r.motion_blur",                    1.0f,   "motion blur");
    TConsoleVar<float> cvar_depth_of_field                 ("r.depth_of_field",                 1.0f,   "depth of field, 0 is off, 1 blurs as much as the lens would, above exaggerates it");
    TConsoleVar<float> cvar_depth_of_field_blades          ("r.depth_of_field.blades",          9.0f,   "aperture blades, they show in out of focus lights once the lens is stopped down, 0 is perfectly round");
    TConsoleVar<float> cvar_depth_of_field_squeeze         ("r.depth_of_field.squeeze",         1.0f,   "1 is a spherical lens, 1.33 to 2 an anamorphic one with oval out of focus lights");
    TConsoleVar<float> cvar_film_grain                     ("r.film_grain",                     0.0f,   "film grain effect");
    TConsoleVar<float> cvar_lens_rain                      ("r.lens_rain",                      1.0f,   "rain drops on the lens of the chase and hood cameras, the value scales how much rain reaches the lens, 0 is off");
    TConsoleVar<float> cvar_vhs                            ("r.vhs",                            0.0f,   "NTSC VHS playback: tape jitter, colour bandwidth loss, dropouts and head switching");
    TConsoleVar<float> cvar_chromatic_aberration           ("r.chromatic_aberration",           0.0f,   "chromatic aberration");
    TConsoleVar<float> cvar_dithering                      ("r.dithering",                      1.0f,   "one display step of noise before the swapchain rounds to 8 or 10 bits, removes banding in smooth gradients");
    TConsoleVar<float> cvar_sharpness                      ("r.sharpness",                      0.0f,   "sharpening intensity");
    // quality settings                                                                               
    TConsoleVar<float> cvar_tonemapping                    ("r.tonemapping",                    4.0f,   "tonemapping algorithm index");
    TConsoleVar<float> cvar_antialiasing_upsampling        ("r.antialiasing_upsampling",        static_cast<float>(Renderer_AntiAliasing_Upsampling::AA_Taau_Upscale_Taau), "aa/upsampling method index", on_antialiasing_change);
    TConsoleVar<float> cvar_ray_reconstruction             ("r.ray_reconstruction",             0.0f,   "NVIDIA DLSS Ray Reconstruction denoises ray traced reflections and shadows while upscaling, needs the DLSS upscaler and Direct3D 12, ReSTIR PT keeps its own denoiser");
    TConsoleVar<float> cvar_dlss_reactivity                ("r.dlss_reactivity",                1.0f,   "shared temporal upscaler current-frame bias on disocclusion; particles add coverage rejection");
    // display                                                                                        
    TConsoleVar<float> cvar_hdr                            ("r.hdr",                            0.0f,   "enable hdr output", on_hdr_change);
    TConsoleVar<float> cvar_gamma                          ("r.gamma",                          2.2f,   "legacy display gamma metadata; SDR output uses the fixed sRGB transfer");
    TConsoleVar<float> cvar_vsync                          ("r.vsync",                          0.0f,   "vertical sync", on_vsync_change);
    TConsoleVar<float> cvar_frame_generation               ("r.frame_generation",               0.0f,   "presents a generated frame between every two rendered ones, uses the frame generation of the selected upscaler (dlss, xess or fsr on d3d12, fsr on vulkan) and stays off with the others", on_frame_generation_change);
    // resolution                                                                                       
    TConsoleVar<float> cvar_variable_rate_shading          ("r.variable_rate_shading",          0.0f,   "variable rate shading", on_vrs_change);
    TConsoleVar<float> cvar_mesh_shaders                   ("r.mesh_shaders",                   1.0f,   "mesh shaders for opaque/alpha visibility+gbuffer, on by default and falls back to vertex pull when the device or the shaders are unavailable", on_mesh_shaders_change);
    TConsoleVar<bool>  cvar_visibility_buffer              ("r.visibility_buffer",              true,   "single visibility pass + tile-classified compute material resolve for opaque, alpha and impostor geometry; disable for legacy depth prepass + g-buffer raster");
    TConsoleVar<float> cvar_resolution_scale               ("r.resolution_scale",               1.0f,   "render resolution scale (0.25-1.0)", on_resolution_scale_change);
    TConsoleVar<float> cvar_dynamic_resolution             ("r.dynamic_resolution",             0.0f,   "automatic resolution scaling");
    TConsoleVar<float> cvar_resolution_output_match_viewport("r.resolution_output_match_viewport", 1.0f, "match output resolution to the viewport size", on_resolution_output_match_viewport_change);
    // misc                                                                                             
    TConsoleVar<float> cvar_hiz_occlusion                  ("r.hiz_occlusion",                  1.0f,   "hi-z occlusion culling for gpu-driven rendering");
    TConsoleVar<float> cvar_tessellation_gpu_driven        ("r.tessellation_gpu_driven",        1.0f,   "tessellated draws are culled (frustum, distance, hi-z) and given their lod on the gpu; disable for cpu visibility and lod");
    TConsoleVar<float> cvar_meshlet_cull_skinned           ("r.meshlet_cull_skinned",           0.0f,   "enable per-meshlet hi-z culling for skinned meshes (off by default since the local sphere is inexact after skinning)");
    TConsoleVar<float> cvar_meshlet_visualize              ("r.meshlet_visualize",              0.0f,   "meshlet debug visualisation written to debug_output (0 off, 1 color by meshlet id, 2 wireframe by meshlet id, 3 color by post-cull draw id, 4 wireframe by post-cull draw id)");
    TConsoleVar<float> cvar_cluster_visualize              ("r.cluster_visualize",              0.0f,   "clustered lighting debug heatmap written to debug_output (0 off, 1 lights per cluster, 2 cluster slice z)");
    TConsoleVar<float> cvar_cluster_visualize_cap          ("r.cluster_visualize_cap",          4.0f,   "lights per cluster mapped to full red on the heatmap, lower for more contrast in lightly populated scenes");
}
