/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================================
#include "pch.h"
#include "../renderer_internal.h"
#include "../../world/entity.h"
#include "../../world/world.h"
#include "../../world/components/camera.h"
#include "../../world/components/light.h"
#include "../../rhi/command_list.h"
#include "../../rhi/buffer.h"
#include "../../rhi/shader.h"
#include "../../rhi/acceleration_structure.h"
#include "../../rhi/device.h"
#include "../../rhi/vendor_technology.h"
#include "../../core/window.h"
#include "../../core/engine.h"
#include "../../xr/xr.h"
SP_WARNINGS_OFF
#include "bend_sss_cpu.h"
SP_WARNINGS_ON
//=============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        TConsoleVar<bool> cvar_rt_light_culling("r.rt_light_culling", true,
            "Skip zero-contribution lights in reflections and back-facing local shadow rays");

        TConsoleVar<bool> cvar_ray_traced_shadows_checkerboard("r.ray_traced_shadows_checkerboard", true,
            "Interleave ray-traced shadow samples over four frames and reconstruct with depth and normals");

        TConsoleVar<bool> cvar_ray_traced_reflections_checkerboard("r.ray_traced_reflections_checkerboard", true,
            "Trace and shade half the reflection pixels in a checkerboard and reconstruct the rest");

        TConsoleVar<bool> cvar_rt_half_res_checkerboard("r.rt_half_res_checkerboard", false,
            "Allow the shadow and reflection checkerboard settings to apply at half resolution too");

        TConsoleVar<bool> cvar_rt_gi_half_res("r.rt_gi_half_res", false,
            "Halve the GI probe grid on each axis and reuse SSAO for contacts, with full-resolution integration");

        TConsoleVar<float> cvar_rt_gi_probe_spacing("r.rt_gi_probe_spacing", 16.0f,
            "Screen probe spacing in pixels (16, 20, 24, 28 or 32). Retains per-pixel contact rays and full-resolution integration");

        atomic<bool> force_full_rate_reflections{false};
        atomic<uint32_t> gi_probe_spacing_override{0};

        // Secondary hits keep the six brightest shadow casters after the sun.
        // If the entire list fits, trace them directly without sorting per hit.
        RHI_Shader* secondary_lighting_shader(Renderer_Shader full, Renderer_Shader few)
        {
            RHI_Shader* shader = Renderer::GetShader(few);
            if (shader && shader->IsCompiled())
            {
                uint32_t count = 0;
                for (uint32_t i = 1; i < Renderer::m_count_shading_lights; ++i)
                {
                    if ((Renderer::m_bindless_lights[i].flags & (1u << 3)) && ++count > 6)
                        return Renderer::GetShader(full);
                }
                return shader;
            }
            return Renderer::GetShader(full);
        }

        bool all_shadows_have_masks()
        {
            for (uint32_t i = 1; i < Renderer::m_count_shading_lights; ++i)
            {
                const uint32_t flags = Renderer::m_bindless_lights[i].flags;
                if ((flags & (1u << 3)) && !(flags & (7u << 8)))
                    return false;
            }
            return true;
        }

        const Renderer_BindingsUav restir_reservoir_uav[] =
        {
            Renderer_BindingsUav::reservoir0,
            Renderer_BindingsUav::reservoir1,
            Renderer_BindingsUav::reservoir2,
            Renderer_BindingsUav::reservoir3
        };

        const Renderer_BindingsSrv restir_reservoir_srv[] =
        {
            Renderer_BindingsSrv::reservoir_prev0,
            Renderer_BindingsSrv::reservoir_prev1,
            Renderer_BindingsSrv::reservoir_prev2,
            Renderer_BindingsSrv::reservoir_prev3
        };
    }

    void Renderer::SetGiProbeSpacingOverride(uint32_t pixels)
    {
        gi_probe_spacing_override.store(pixels, memory_order_relaxed);
    }

    void Renderer::SetForceFullRateReflections(bool enabled)
    {
        force_full_rate_reflections.store(enabled, memory_order_relaxed);
    }

    // The estimator already includes the primary BSDF and returns radiance.

    void Renderer::Pass_Reflections_Apply(uint32_t eye_layer /*= rhi_all_mips*/)
    {
        RHI_Texture* tex_frame             = GetRenderTarget(Renderer_RenderTarget::frame_render);
        RHI_Texture* tex_reflections       = GetRenderTarget(Renderer_RenderTarget::reflections);
        RHI_Texture* tex_refraction_source = GetRenderTarget(Renderer_RenderTarget::frame_render_opaque);

        RenderPass pass("reflections_apply");
        pass.CommonTextures(eye_layer);

        bool use_ray_traced =
            (cvar_ray_traced_reflections.GetValue() == 1.0f) &&
            !IsSecondaryViewActive();

        if (!m_pass_state.cleared_reflections && !use_ray_traced)
        {
            RHI_CommandList::ClearTexture(tex_reflections, Color::standard_transparent);
            m_pass_state.cleared_reflections = true;
        }

        RHI_CommandList::BeginMarker("apply");
        {
            pass.Shader(Renderer_Shader::reflections_apply_c);
            pass.Bind("tex_fog_extinction", Renderer_RenderTarget::fog_extinction);
            pass.Bind("tex_fog_air_source", m_pass_state.fog_source);
            pass.Bind("tex_fog_water_source", m_pass_state.fog_water_source);
            pass.Bind("tex_fog_scattering", Renderer_RenderTarget::fog_integrated);
            pass.Bind("tex_fog_transmittance", Renderer_RenderTarget::fog_transmittance);
            pass.Bind(Renderer_BindingsSrv::tex, tex_reflections);
            pass.Bind(Renderer_BindingsSrv::tex2, tex_refraction_source);
            pass.Bind(Renderer_BindingsSrv::tex3, Renderer_RenderTarget::light_diffuse);
            pass.Bind("tex_water_sky_sh", Renderer_RenderTarget::sky_sh);
            pass.Bind(Renderer_BindingsSrv::tex4, Renderer_RenderTarget::gbuffer_depth_opaque_output);
            pass.Bind(Renderer_BindingsUav::tex, tex_frame);

            // ray traced misses and hit shading sample the sky panorama
            RHI_Texture* tex_skysphere = GetLightingEnvironment();
            pass.Bind(Renderer_BindingsSrv::tex5, tex_skysphere);
            pass.Set(pass_reflections_apply::mip_count, static_cast<float>(tex_skysphere->GetMipCount()));

            // glass traces its refraction with the same hit shading the reflections use
            bool ray_traced_refraction = false;
            if (RHI_Device::Caps().ray_tracing)
            {
                pass.Bind(Renderer_BindingsSrv::tex6, Renderer_RenderTarget::cloud_shadow);
                pass.Bind("tex_rt_gi", IsRayTracedGiActive() ? GetRenderTarget(Renderer_RenderTarget::rt_gi_raw) : GetStandardTexture(Renderer_StandardTexture::Black));
                pass.Bind("radiance_cache", Renderer_Buffer::RadianceCache);
                RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure();
                if (tlas && tlas->GetRhiResource())
                {
                    pass.Bind(Renderer_BindingsSrv::tlas, tlas);
                    pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
                    ray_traced_refraction = use_ray_traced && !m_pass_state.skip_rt_trace;
                }
            }
            pass.Set(pass_reflections_apply::ray_traced_refraction, ray_traced_refraction);
            pass.Set(pass_reflections_apply::light_count, m_count_shading_lights);
            pass.Dispatch(tex_frame, GetResolutionScale());
        }
        RHI_CommandList::EndMarker();
    }

    void Renderer::Pass_Reflections_Trace(uint32_t eye_layer /*= rhi_all_mips*/)
    {
        const uint32_t min_rt_dimension = 64;
        if (Window::IsMinimized())
        {
            return;
        }

        RHI_Texture* tex_reflections          = GetRenderTarget(Renderer_RenderTarget::reflections);
        RHI_Texture* tex_reflections_position = GetRenderTarget(Renderer_RenderTarget::gbuffer_reflections_position);
        RHI_Texture* tex_reflections_normal   = GetRenderTarget(Renderer_RenderTarget::gbuffer_reflections_normal);
        RHI_Texture* tex_reflections_albedo   = GetRenderTarget(Renderer_RenderTarget::gbuffer_reflections_albedo);

        if (tex_reflections_position && (tex_reflections_position->GetWidth() < min_rt_dimension || tex_reflections_position->GetHeight() < min_rt_dimension))
        {
            return;
        }
#if defined(API_GRAPHICS_METAL)
        m_pass_state.reflections_metalfx = false;
#endif
        // rt reflections owns primary specular across the full roughness range
        // a secondary view is excluded, it is not in the tlas and its denoiser history belongs to the primary
        const bool rt_reflections_active =
            (cvar_ray_traced_reflections.GetValue() == 1.0f) &&
            !IsSecondaryViewActive();
        if (!rt_reflections_active || !tex_reflections_position)
        {
            if (!m_pass_state.cleared_rt_reflections)
            {
                RHI_CommandList::ClearTexture(tex_reflections, Color::standard_black);
                m_pass_state.cleared_rt_reflections = true;
            }
            return;
        }
        m_pass_state.cleared_rt_reflections = false;

        // Initial scene preparation uses the same readiness gate as RT shadows.
        if (m_pass_state.skip_rt_trace)
        {
            return;
        }

        RenderPass pass("reflections_trace");
        RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure();
        if (!tlas || !tlas->GetRhiResource())
        {
            RHI_CommandList::ClearTexture(tex_reflections, Color(1.0f, 1.0f, 0.0f, 1.0f));
            return;
        }

        pass.CommonTextures(eye_layer, false);
        pass.Shaders(
            Renderer_Shader::reflections_ray_generation_r,
            Renderer_Shader::ray_miss_r,
            Renderer_Shader::ray_hit_r
        );
        pass.Bind(Renderer_BindingsSrv::tlas, tlas);
        pass.Bind(Renderer_BindingsSrv::tex3, Renderer_RenderTarget::skysphere);

        // reset and bind the per-hit geometry info ring as uav
        GetBuffer(Renderer_Buffer::GeometryInfo)->ResetOffset();
        pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);

        pass.Bind(Renderer_BindingsUav::tex, tex_reflections_position);
        pass.Bind(Renderer_BindingsUav::tex2, tex_reflections_normal);
        pass.Bind(Renderer_BindingsUav::tex3, tex_reflections_albedo);
        pass.Bind(Renderer_BindingsUav::tex4, Renderer_RenderTarget::gbuffer_reflections_emissive);

        // Checkerboard needs a resolve for the untraced pixels. Keep full rate until the shaders are ready.
        // Keep half-resolution targets at full rate unless the project opts in.
        RHI_Shader* shader_pack   = GetShader(Renderer_Shader::nrd_pack_reflections_c);
        RHI_Shader* shader_unpack = GetShader(Renderer_Shader::nrd_unpack_reflections_c);
        const bool is_half_res    = tex_reflections_position->GetWidth() < static_cast<uint32_t>(GetResolutionRender().x);
        m_pass_state.reflections_checkerboard =
            (!is_half_res || (cvar_rt_half_res_checkerboard.GetValueAs<bool>() && m_pass_state.reflections_denoised)) &&
            !force_full_rate_reflections.load(memory_order_relaxed) &&
            cvar_ray_traced_reflections_checkerboard.GetValueAs<bool>() &&
            shader_pack && shader_pack->IsCompiled() &&
            shader_unpack && shader_unpack->IsCompiled() &&
            GetRenderTarget(Renderer_RenderTarget::nrd_screen_mv) &&
            GetRenderTarget(Renderer_RenderTarget::nrd_screen_normal_roughness) &&
            GetRenderTarget(Renderer_RenderTarget::nrd_screen_viewz) &&
            GetRenderTarget(Renderer_RenderTarget::nrd_in_spec_radiance) &&
            GetRenderTarget(Renderer_RenderTarget::nrd_out_spec_radiance);

#if defined(API_GRAPHICS_METAL)
        // Keep the choice fixed from trace to resolve, including during shader reloads.
        RHI_Shader* filter = GetShader(Renderer_Shader::metalfx_prefilter_c);
        RHI_Shader* resolve = GetShader(Renderer_Shader::metalfx_reflections_c);
        m_pass_state.reflections_metalfx = IsMetalFxDenoisingEnabled() && filter && filter->IsCompiled() &&
            GetRenderTarget(Renderer_RenderTarget::nrd_in_spec_radiance) &&
            (!m_pass_state.reflections_checkerboard || (resolve && resolve->IsCompiled()));
#endif

        // the ray generation shader detects checkerboard from a launch narrower than its active rect
        uint32_t width  = GetScaledDimension(tex_reflections_position->GetWidth());
        uint32_t height = GetScaledDimension(tex_reflections_position->GetHeight());
        pass.TraceRays(m_pass_state.reflections_checkerboard ? (width + 1) / 2 : width, height);
    }

    void Renderer::Pass_Reflections_Shade(uint32_t eye_layer /*= rhi_all_mips*/)
    {
        // restir pt is diffuse only at the primary, so the two never double count specular
        if (
            cvar_ray_traced_reflections.GetValue() != 1.0f ||
            IsSecondaryViewActive() ||
            m_pass_state.skip_rt_trace
        )
        {
            return;
        }

        RHI_Texture* tex_reflections          = GetRenderTarget(Renderer_RenderTarget::reflections);
        RHI_Texture* tex_reflections_position = GetRenderTarget(Renderer_RenderTarget::gbuffer_reflections_position);
        RHI_Texture* tex_reflections_normal   = GetRenderTarget(Renderer_RenderTarget::gbuffer_reflections_normal);
        RHI_Texture* tex_reflections_albedo   = GetRenderTarget(Renderer_RenderTarget::gbuffer_reflections_albedo);
        RHI_Texture* tex_skysphere            = GetLightingEnvironment();

        if (!tex_reflections_position)
        {
            return;
        }

        RenderPass pass("reflections_shade", secondary_lighting_shader(Renderer_Shader::reflections_shade_c, Renderer_Shader::reflections_shade_few_lights_c));
        pass.CommonTextures(eye_layer, false);

        pass.Bind(Renderer_BindingsSrv::tex, tex_reflections_position);
        pass.Bind(Renderer_BindingsSrv::tex2, tex_reflections_normal);
        pass.Bind(Renderer_BindingsSrv::tex3, tex_reflections_albedo);
        pass.Bind(Renderer_BindingsSrv::tex4, tex_skysphere);
        pass.Bind(Renderer_BindingsSrv::tex5, Renderer_RenderTarget::gbuffer_reflections_emissive);
#if defined(API_GRAPHICS_METAL)
        // Reuse the idle NRD input as scratch so the resolve never reads its own writes.
        if (m_pass_state.reflections_metalfx && !m_pass_state.reflections_checkerboard)
            tex_reflections = GetRenderTarget(Renderer_RenderTarget::nrd_in_spec_radiance);
#endif
        pass.Bind(Renderer_BindingsUav::tex, tex_reflections);
        pass.Bind("tex_fog_extinction", Renderer_RenderTarget::fog_extinction);
        pass.Bind("tex_fog_air_source", m_pass_state.fog_source);
        pass.Bind("tex_fog_water_source", m_pass_state.fog_water_source);
        pass.Bind("tex_fog_scattering", Renderer_RenderTarget::fog_integrated);
        pass.Bind("tex_fog_transmittance", Renderer_RenderTarget::fog_transmittance);
        pass.Bind(Renderer_BindingsSrv::tex6, Renderer_RenderTarget::cloud_shadow);
        pass.Bind("radiance_cache", Renderer_Buffer::RadianceCache);

        // bind tlas for inline shadow, bounce and second reflection rays at the hit, the bounce
        // and second reflection rays reconstruct what they hit so they need the geometry records too
        if (RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure())
        {
            if (tlas->GetRhiResource())
            {
                pass.Bind(Renderer_BindingsSrv::tlas, tlas);
                pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
            }
        }

        pass.Set(pass_reflections_shade::light_count, m_count_shading_lights);
        pass.Set(pass_reflections_shade::mip_count, static_cast<float>(tex_skysphere->GetMipCount()));
        pass.Set(pass_reflections_shade::light_culling, cvar_rt_light_culling.GetValueAs<bool>());
        pass.Set(pass_reflections_shade::checkerboard, m_pass_state.reflections_checkerboard);
        if (m_pass_state.reflections_checkerboard)
        {
            const uint32_t thread_group_size = 8;
            const uint32_t active_width      = GetScaledDimension(tex_reflections->GetWidth());
            const uint32_t active_height     = GetScaledDimension(tex_reflections->GetHeight());
            const uint32_t packed_width      = (active_width + 1) / 2;
            pass.Dispatch((packed_width + thread_group_size - 1) / thread_group_size, (active_height + thread_group_size - 1) / thread_group_size);
        }
        else
        {
            pass.Dispatch(tex_reflections, GetResolutionScale());
        }
    }

    void Renderer::Pass_Reflections_Denoise(uint32_t eye_layer /*= rhi_all_mips*/)
    {
        if (
            Window::IsMinimized() ||
            m_pass_state.skip_rt_trace ||
            cvar_ray_traced_reflections.GetValue() != 1.0f ||
            IsSecondaryViewActive()
        )
        {
            return;
        }

        RHI_Texture* tex_reflections = GetRenderTarget(Renderer_RenderTarget::reflections);
#if defined(API_GRAPHICS_METAL)
        if (m_pass_state.reflections_metalfx)
        {
            // Suppress isolated bright samples before composition. Full-rate shading
            // starts in scratch, checkerboard shading ends with a spatial resolve.
            const bool packed = m_pass_state.reflections_checkerboard;
            RHI_Texture* scratch = GetRenderTarget(Renderer_RenderTarget::nrd_in_spec_radiance);
            {
                RenderPass pass("metalfx_prefilter", Renderer_Shader::metalfx_prefilter_c);
                pass.CommonTextures(eye_layer, false);
                pass.Bind(Renderer_BindingsSrv::tex, packed ? tex_reflections : scratch);
                pass.Bind(Renderer_BindingsUav::tex4, packed ? scratch : tex_reflections);
                pass.Set(pass_nrd_reflections::checkerboard, packed);
                const uint32_t width = GetScaledDimension(tex_reflections->GetWidth());
                const uint32_t height = GetScaledDimension(tex_reflections->GetHeight());
                pass.Dispatch(((packed ? (width + 1) / 2 : width) + 7) / 8, (height + 7) / 8);
            }
            if (packed)
            {
                RenderPass pass("metalfx_reflections", Renderer_Shader::metalfx_reflections_c);
                pass.CommonTextures(eye_layer, false);
                pass.Bind(Renderer_BindingsSrv::tex, Renderer_RenderTarget::nrd_in_spec_radiance);
                pass.Bind(Renderer_BindingsUav::tex, tex_reflections);
                pass.Dispatch(tex_reflections, GetResolutionScale());
            }
            return;
        }
#endif
        RHI_Texture* tex_mv          = GetRenderTarget(Renderer_RenderTarget::nrd_screen_mv);
        RHI_Texture* tex_normal      = GetRenderTarget(Renderer_RenderTarget::nrd_screen_normal_roughness);
        RHI_Texture* tex_view_z      = GetRenderTarget(Renderer_RenderTarget::nrd_screen_viewz);
        RHI_Texture* tex_in          = GetRenderTarget(Renderer_RenderTarget::nrd_in_spec_radiance);
        RHI_Texture* tex_out         = GetRenderTarget(Renderer_RenderTarget::nrd_out_spec_radiance);
        if (!tex_reflections || !tex_mv || !tex_normal || !tex_view_z || !tex_in || !tex_out)
        {
            return;
        }

        const uint32_t min_rt_dimension = 64;
        if (tex_reflections->GetWidth() < min_rt_dimension || tex_reflections->GetHeight() < min_rt_dimension)
        {
            return;
        }

        RHI_Shader* shader_pack   = GetShader(Renderer_Shader::nrd_pack_reflections_c);
        RHI_Shader* shader_unpack = GetShader(Renderer_Shader::nrd_unpack_reflections_c);
        if (!shader_pack || !shader_unpack || !shader_pack->IsCompiled() || !shader_unpack->IsCompiled())
        {
            return;
        }

        const bool checkerboard = m_pass_state.reflections_checkerboard;
        RenderPass pass("reflections_denoise");

        RHI_CommandList::BeginMarker("nrd_pack");
        {
            pass.CommonTextures(eye_layer, false);
            pass.Shader(shader_pack, "nrd_pack_reflections");
            pass.Bind(Renderer_BindingsSrv::tex, tex_reflections);
            if (RHI_Texture* tex_norm_prev = GetRenderTarget(Renderer_RenderTarget::gbuffer_normal_previous))
            {
                pass.Bind(Renderer_BindingsSrv::gbuffer_normal_previous, tex_norm_prev);
            }
            pass.Bind(Renderer_BindingsUav::tex, tex_mv);
            pass.Bind(Renderer_BindingsUav::tex2, tex_normal);
            pass.Bind(Renderer_BindingsUav::tex3, tex_view_z);
            pass.Bind(Renderer_BindingsUav::tex4, tex_in);
            pass.Set(pass_nrd_reflections::checkerboard, checkerboard);
            pass.Dispatch(tex_reflections, GetResolutionScale());
        }
        RHI_CommandList::EndMarker();

        bool denoised = false;
        RHI_CommandList::BeginMarker("nrd_dispatch");
        {
            const uint32_t eye = eye_layer == rhi_all_mips ? 0 : eye_layer;
            denoised = RHI_VendorTechnology::NRD_Dispatch(Nrd_Preset::Reflections, tex_mv, tex_normal, tex_view_z, tex_in, tex_out, nullptr, 0, eye, nullptr, nullptr, checkerboard);
        }
        RHI_CommandList::EndMarker();

        // Restore full sampling on half-resolution targets if reconstruction
        // is unavailable. Unpack this frame even on a failed dispatch.
        m_pass_state.reflections_denoised = denoised;
        if (denoised || checkerboard)
        {
            RHI_CommandList::BeginMarker("nrd_unpack");
            {
                pass.Shader(shader_unpack, "nrd_unpack_reflections");
                pass.Bind(Renderer_BindingsSrv::tex, denoised ? tex_out : tex_in);
                pass.Bind(Renderer_BindingsUav::tex, tex_reflections);
                pass.Set(pass_nrd_reflections::checkerboard, !denoised);
                pass.Dispatch(tex_reflections, GetResolutionScale());
            }
            RHI_CommandList::EndMarker();
        }
    }

    bool Renderer::Pass_RayTracedShadows()
    {
        const uint32_t min_rt_dimension = 64;
        if (Window::IsMinimized())
        {
            return false;
        }

        // a secondary view is not in the tlas so it has nothing to trace against, it falls back
        // to the shadow atlas, returning before the clear keeps the primary's mask and denoiser
        // history intact
        if (IsSecondaryViewActive())
        {
            return false;
        }

        RHI_Texture* tex_shadows       = GetRenderTarget(Renderer_RenderTarget::ray_traced_shadows);
        RHI_Texture* tex_shadows_local = GetRenderTarget(Renderer_RenderTarget::ray_traced_shadows_local);

        if (!tex_shadows || tex_shadows->GetWidth() < min_rt_dimension || tex_shadows->GetHeight() < min_rt_dimension)
        {
            return false;
        }

        // the mask is traced from the left eye only, in stereo the light pass traces each eye inline instead
        if (IsStereoView())
        {
            RHI_CommandList::ClearTexture(tex_shadows, Color::standard_white);
            m_pass_state.cleared_rt_shadows = false;
            return false;
        }

        if (!IsRayTracedShadowsActive())
        {
            if (!m_pass_state.cleared_rt_shadows)
            {
                RHI_CommandList::ClearTexture(tex_shadows, Color::standard_white);
                m_pass_state.cleared_rt_shadows = true;
            }
            return false;
        }
        m_pass_state.cleared_rt_shadows = false;
        
        if (!RHI_Device::Caps().ray_tracing)
        {
            return false;
        }
            
        RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure();
        if (!tlas || m_pass_state.skip_rt_trace)
        {
            return false;
        }
        
        RHI_Shader* shader_rgen = GetShader(Renderer_Shader::shadows_ray_generation_r);
        Renderer_Shader fill_id = Renderer_Shader::ray_traced_shadows_fill_c;
#if defined(API_GRAPHICS_D3D12)
        // Keep local shadows running while the distant variant compiles.
        const auto& distant = state().distant_shadows;
        RHI_Shader* distant_rgen = distant.tlas && distant.buffer ? GetShader(Renderer_Shader::shadows_ray_generation_distant_r) : nullptr;
        const bool trace_distant = (view().frame.options & frame_option::rt_sun_shadows) != 0 && distant_rgen && distant_rgen->IsCompiled();
        if (trace_distant)
        {
            shader_rgen = distant_rgen;
            fill_id     = Renderer_Shader::ray_traced_shadows_fill_distant_c;
        }
#endif
        RHI_Shader* shader_miss = GetShader(Renderer_Shader::ray_miss_r);
        RHI_Shader* shader_hit  = GetShader(Renderer_Shader::ray_hit_r);
        if (!shader_rgen || !shader_miss || !shader_hit)
        {
            return false;
        }
        if (!shader_rgen->IsCompiled() || !shader_miss->IsCompiled() || !shader_hit->IsCompiled())
        {
            return false;
        }

        // Keep the last resolved mask available for reprojection while tracing
        // into the other texture. Both have the same dimensions and format.
        auto& targets = GetRenderTargets();
        auto& history = targets[static_cast<uint32_t>(Renderer_RenderTarget::sun_shadow_history)];
        if ((view().frame.options & frame_option::rt_sun_shadows) != 0 && history && m_pass_state.sun_history_id == tex_shadows->GetObjectId())
        {
            auto& current = targets[static_cast<uint32_t>(Renderer_RenderTarget::ray_traced_shadows)];
            swap(current, history);
            tex_shadows = current.get();
        }

        RenderPass pass("ray_traced_shadows");
        auto bind_shadow_scene = [&]()
        {
            pass.Bind(Renderer_BindingsSrv::tlas, tlas);
            pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
#if defined(API_GRAPHICS_D3D12)
            if (trace_distant)
            {
                pass.Bind(Renderer_BindingsSrv::distant_shadow_tlas, distant.tlas.get());
                pass.Bind(Renderer_BindingsUav::distant_shadow_geometry, distant.buffer.get());
                pass.Set(pass_ray_traced_shadows::distant_start, distant.start);
            }
#endif
        };
        bool checkerboard = false;
        RHI_CommandList::BeginMarker("trace");
        {
            pass.CommonTextures();
            pass.Shaders(shader_rgen, shader_miss, shader_hit);
            bind_shadow_scene();
            pass.Bind(Renderer_BindingsUav::tex, tex_shadows);
            if (tex_shadows_local)
            {
                pass.Bind(Renderer_BindingsUav::rt_shadows_local, tex_shadows_local);
            }

            // Resolve the four SIGMA slots once per frame, rather than scanning
            // every visible street light for every shaded pixel.
            static_assert(nrd_local_shadow_max == 4);
            for (uint32_t slot = 0; slot < nrd_local_shadow_max; ++slot)
            {
                pass.Set(pass_ray_traced_shadows::local_shadow_lights + slot, 0u);
            }
            for (uint32_t i = 1; i < m_count_active_lights; ++i)
            {
                const uint32_t flags = m_bindless_lights[i].flags;
                const uint32_t slot = (flags >> 8u) & 7u;
                if (slot > 0 && slot <= nrd_local_shadow_max && (flags & (1u << 3)) != 0)
                {
                    pass.Set(pass_ray_traced_shadows::local_shadow_lights + slot - 1, i);
                }
            }
            pass.Set(pass_ray_traced_shadows::light_culling, cvar_rt_light_culling.GetValueAs<bool>());

            // the ray generation shader detects checkerboard from a launch narrower than its active rect.
            RHI_Shader* shader_fill = GetShader(fill_id);
            const bool is_half_res  = tex_shadows->GetWidth() < static_cast<uint32_t>(GetResolutionRender().x);
            // Require a successful SIGMA resolve on this target before also
            // reducing the sample count. Missing denoisers keep the ray pair.
            const bool sigma_ready = m_pass_state.sun_history_frame + 1 == GetFrameNumber() &&
                m_pass_state.sun_history_id == tex_shadows->GetObjectId();
            checkerboard = (!is_half_res || (cvar_rt_half_res_checkerboard.GetValueAs<bool>() && sigma_ready)) &&
                cvar_ray_traced_shadows_checkerboard.GetValueAs<bool>() && tex_shadows_local && shader_fill && shader_fill->IsCompiled();
            uint32_t width          = GetScaledDimension(tex_shadows->GetWidth());
            uint32_t height         = GetScaledDimension(tex_shadows->GetHeight());
            pass.TraceRays(checkerboard ? (width + 1) / 2 : width, checkerboard ? (height + 1) / 2 : height);
        }
        RHI_CommandList::EndMarker();

        // the pixels the checkerboard skipped, from their four traced neighbours
        if (checkerboard)
        {
            RHI_CommandList::BeginMarker("checkerboard_fill");
            {
                pass.Shader(fill_id, "ray_traced_shadows_fill");
                pass.CommonTextures();
                bind_shadow_scene();
                // pass keeps the slot table constants from the trace stage and re-pushes them automatically
                pass.Bind(Renderer_BindingsUav::tex, tex_shadows);
                pass.Bind(Renderer_BindingsUav::rt_shadows_local, tex_shadows_local);
                // Two full rows and two half-rows per four output rows.
                const uint32_t width  = GetScaledDimension(tex_shadows->GetWidth());
                const uint32_t height = GetScaledDimension(tex_shadows->GetHeight());
                pass.Dispatch((width + 7u) / 8u, (((height + 3u) / 4u) * 3u + 7u) / 8u);
            }
            RHI_CommandList::EndMarker();
        }

        return true;
    }

    void Renderer::Pass_Denoise_RayTracedShadows()
    {
        RenderPass scope("ray_traced_shadows_denoise");
        if (Window::IsMinimized())
        {
            return;
        }

        if (
            !IsRayTracedShadowsActive() ||
            !RHI_Device::Caps().ray_tracing ||
            IsSecondaryViewActive()
        )
        {
            return;
        }

        if (!GetTopLevelAccelerationStructure())
        {
            return;
        }

        RHI_Texture* tex_shadows       = GetRenderTarget(Renderer_RenderTarget::ray_traced_shadows);
        RHI_Texture* tex_shadows_local = GetRenderTarget(Renderer_RenderTarget::ray_traced_shadows_local);
        RHI_Texture* tex_mv            = GetRenderTarget(Renderer_RenderTarget::nrd_screen_mv);
        RHI_Texture* tex_normal        = GetRenderTarget(Renderer_RenderTarget::nrd_screen_normal_roughness);
        RHI_Texture* tex_view_z        = GetRenderTarget(Renderer_RenderTarget::nrd_screen_viewz);
        RHI_Texture* tex_in            = GetRenderTarget(Renderer_RenderTarget::nrd_in_penumbra);
        RHI_Texture* tex_out           = GetRenderTarget(Renderer_RenderTarget::nrd_out_shadow);
        RHI_Texture* sun_history       = GetRenderTarget(Renderer_RenderTarget::sun_shadow_history);
        // SIGMA borrows the reflection denoiser's input until the shadow pass ends.
        RHI_Texture* tex_translucency  = GetRenderTarget(Renderer_RenderTarget::nrd_in_spec_radiance);
        if (!sun_history || !tex_shadows || !tex_mv || !tex_normal || !tex_view_z || !tex_in || !tex_out || !tex_translucency)
        {
            return;
        }

        const uint32_t min_rt_dimension = 64;
        if (tex_shadows->GetWidth() < min_rt_dimension || tex_shadows->GetHeight() < min_rt_dimension)
        {
            return;
        }

        RHI_Shader* shader_pack   = GetShader(Renderer_Shader::nrd_pack_shadows_c);
        RHI_Shader* shader_unpack = GetShader(Renderer_Shader::nrd_unpack_shadows_c);
        if (!shader_pack || !shader_unpack || !shader_pack->IsCompiled() || !shader_unpack->IsCompiled())
        {
            return;
        }

        auto denoise_sigma = [&](float tan_radius, uint32_t slice, bool is_local, uint32_t light_index, const Vector3& direction, uint32_t denoiser_index)
        {
            // SIGMA reads last frame's sun output during stabilization. All spatial-only
            // local light passes can reuse a separate scratch texture.
            RHI_Texture* output = is_local ? GetRenderTarget(Renderer_RenderTarget::nrd_out_shadow_local) : tex_out;
            // Keep the pack and unpack stages inside the denoiser time block.
            {
                RenderPass pass(is_local ? "nrd_pack_shadows_local" : "nrd_pack_shadows", shader_pack, false);
                pass.CommonTextures();
                pass.Set(pass_nrd_shadows::tan_light_angular_radius, tan_radius);
                pass.Set(pass_nrd_shadows::local_slice, slice);
                pass.Set(pass_nrd_shadows::is_local, is_local);
                pass.Set(pass_nrd_shadows::light_index, light_index);
                pass.Bind(Renderer_BindingsSrv::tex, tex_shadows);
                if (tex_shadows_local)
                {
                    pass.Bind(Renderer_BindingsSrv::rt_shadows_local, tex_shadows_local);
                }
                pass.Bind(Renderer_BindingsUav::tex, tex_mv);
                pass.Bind(Renderer_BindingsUav::tex2, tex_normal);
                pass.Bind(Renderer_BindingsUav::tex3, tex_view_z);
                pass.Bind(Renderer_BindingsUav::tex4, tex_in);
                pass.Bind(Renderer_BindingsUav::tex5, tex_translucency);
                pass.Dispatch(tex_shadows, GetResolutionScale());
            }

            if (!RHI_VendorTechnology::NRD_Dispatch(Nrd_Preset::Shadows, tex_mv, tex_normal, tex_view_z, tex_in, output, &direction, denoiser_index, 0, nullptr, nullptr, false, tex_translucency))
            {
                return false;
            }

            {
                // A zero depth rejects every history sample after a cut, resize or skipped resolve.
                if (!is_local && (m_pass_state.sun_history_frame + 1 != GetFrameNumber() || m_pass_state.sun_history_id != sun_history->GetObjectId()))
                {
                    RHI_CommandList::ClearTexture(sun_history, Color::standard_transparent);
                }

                RenderPass pass(is_local ? "nrd_unpack_shadows_local" : "nrd_unpack_shadows", shader_unpack, false);
                pass.CommonTextures();
                pass.Set(pass_nrd_shadows::local_slice, slice);
                pass.Set(pass_nrd_shadows::is_local, is_local);
                pass.Bind(Renderer_BindingsSrv::tex2, sun_history);
                pass.Bind(Renderer_BindingsSrv::tex, output);
                pass.Bind(Renderer_BindingsUav::tex, tex_shadows);
                if (tex_shadows_local)
                {
                    pass.Bind(Renderer_BindingsUav::rt_shadows_local, tex_shadows_local);
                }
                pass.Dispatch(tex_shadows, GetResolutionScale());
                if (!is_local && pass.Ready())
                {
                    m_pass_state.sun_history_frame = GetFrameNumber();
                    m_pass_state.sun_history_id    = tex_shadows->GetObjectId();
                }
            }
            return true;
        };

        // sigma must use the same solar angular radius as the shadow rays
        Vector3 light_direction = Vector3::Down;
        const float tan_light_angular_radius = tanf(0.00465f);
        if (m_frame_packet.valid)
        {
            if (m_frame_packet.has_directional_light && m_frame_packet.sun_casts_shadows && m_frame_packet.sun_intensity_radiometric > 0.0f)
            {
                light_direction = -m_frame_packet.sun_direction;
            }
        }
        else if (Light* sun = World::GetDirectionalLight())
        {
            if (sun->GetFlag(LightFlags::Shadows) && sun->GetIntensityRadiometric() > 0.0f)
            {
                light_direction = -sun->GetEntity()->GetForward();
            }
        }

        // the trace writes a fully lit mask for a sun that is off, dark or shadowless, and for a world without one,
        // where slot 0 holds a local light, it makes the same call from the same entry and there is nothing to denoise
        const uint32_t sun_flags = m_bindless_lights[0].flags;
        const bool sun_casts     = (sun_flags & (1u << 0)) != 0 && (sun_flags & (1u << 3)) != 0 && m_bindless_lights[0].intensity > 0.0f;
        if (sun_casts)
        {
            RHI_CommandList::BeginMarker("nrd_sun");
            {
                denoise_sigma(tan_light_angular_radius, 0, false, 0, light_direction, 0);
            }
            RHI_CommandList::EndMarker();
        }

        // nrd needs lightDirection only for the sun, local lights pass zero.
        // Cap full-res local SIGMA passes (sun already dominates daylight; secondary local lights use checkerboard_fill).
        const Vector3 local_direction = Vector3::Zero;
        Camera* view_camera           = GetViewCamera();
        const uint32_t max_local_sigma = sun_casts ? 1u : 2u;
        uint32_t local_sigma_count     = 0u;
        for (uint32_t i = 1; i < m_count_shading_lights; i++)
        {
            const uint32_t slot = (m_bindless_lights[i].flags >> 8) & 7u;
            if (slot == 0)
            {
                continue;
            }

            // area lights already average a rectangle of rays, sigma would treat that
            // as a binary occluder and rebuild a spherical penumbra on top
            if ((m_bindless_lights[i].flags & (1u << 6)) != 0)
            {
                continue;
            }

            // skip full-res SIGMA denoising for local lights whose influence volume is outside the view frustum
            if (m_bindless_lights[i].range > 0.0f)
            {
                const Vector3 pos = m_bindless_lights[i].position;
                const Vector3 ext(m_bindless_lights[i].range, m_bindless_lights[i].range, m_bindless_lights[i].range);
                if (m_frame_packet.valid)
                {
                    if (m_frame_packet.has_camera && !m_frame_packet.camera_frustum.IsVisible(pos, ext, true))
                    {
                        continue;
                    }
                }
                else if (view_camera && !view_camera->IsInViewFrustum(math::BoundingBox(pos - ext, pos + ext)))
                {
                    continue;
                }
            }

            if (local_sigma_count >= max_local_sigma)
            {
                continue;
            }
            ++local_sigma_count;

            RHI_CommandList::BeginMarker("nrd_local");
            {
                denoise_sigma(0.0f, slot - 1, true, i, local_direction, slot);
            }
            RHI_CommandList::EndMarker();
        }
    }

    // self inverting pairing table, lin 2026 3.1, repeated 2x2 shuffles yield deltas of standard deviation sigma, wrapped so it tiles
    static void build_restir_pairing_table(uint32_t size, float sigma, uint32_t seed, uint32_t* out)
    {
        const uint32_t n = size * size;
        vector<uint32_t> link(n);
        for (uint32_t i = 0; i < n; i++)
        {
            link[i] = i / 2;
        }

        // shuffle count from the paper's fit, equation 3
        float inv_sigma        = 1.0f / sigma;
        uint32_t shuffle_count = max(static_cast<uint32_t>(sigma * sigma * 0.5f + 1.46f * inv_sigma + 1.76f * inv_sigma * inv_sigma + 0.656f * inv_sigma * inv_sigma * inv_sigma + 0.5f), 1u);

        uint32_t rng = seed;
        auto next_random = [&rng]()
        {
            rng = rng * 747796405u + 2891336453u;
            uint32_t word = ((rng >> ((rng >> 28u) + 4u)) ^ rng) * 277803737u;
            return (word >> 22u) ^ word;
        };

        for (uint32_t shuffle = 0; shuffle < shuffle_count; shuffle++)
        {
            uint32_t offset = shuffle & 1u;
            for (uint32_t by = 0; by < size / 2; by++)
            {
                for (uint32_t bx = 0; bx < size / 2; bx++)
                {
                    uint32_t x0     = (bx * 2 + offset) % size;
                    uint32_t y0     = (by * 2 + offset) % size;
                    uint32_t x1     = (x0 + 1) % size;
                    uint32_t y1     = (y0 + 1) % size;
                    uint32_t idx[4] = { y0 * size + x0, y0 * size + x1, y1 * size + x0, y1 * size + x1 };
                    for (uint32_t k = 3; k > 0; k--)
                    {
                        uint32_t j = next_random() % (k + 1);
                        swap(link[idx[k]], link[idx[j]]);
                    }
                }
            }
        }

        // pair the two pixels sharing each link index, wrapped deltas pack into 8 bits per axis
        vector<int32_t> first(n / 2, -1);
        const int32_t side = static_cast<int32_t>(size);
        const int32_t half = side / 2;
        for (uint32_t i = 0; i < n; i++)
        {
            uint32_t l = link[i];
            if (first[l] < 0)
            {
                first[l] = static_cast<int32_t>(i);
                continue;
            }
            int32_t ax = first[l] % side;
            int32_t ay = first[l] / side;
            int32_t bx = static_cast<int32_t>(i) % side;
            int32_t by = static_cast<int32_t>(i) / side;
            int32_t dx = bx - ax;
            int32_t dy = by - ay;
            if (dx > half)
            {
                dx -= side;
            }
            if (dx < -half)
            {
                dx += side;
            }
            if (dy > half)
            {
                dy -= side;
            }
            if (dy < -half)
            {
                dy += side;
            }
            out[ay * side + ax] = (static_cast<uint32_t>( dx + 128) << 8) | static_cast<uint32_t>( dy + 128);
            out[by * side + bx] = (static_cast<uint32_t>(-dx + 128) << 8) | static_cast<uint32_t>(-dy + 128);
        }
    }

    void Renderer::Pass_RayTracedGI(const std::function<void()>& before_integrate)
    {
        if (Window::IsMinimized() || IsSecondaryViewActive() || m_pass_state.skip_rt_trace)
            return;

        RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure();
        if (!tlas || !tlas->GetRhiResource())
            return;

        RHI_Texture* tex_rad_0        = GetRenderTarget(Renderer_RenderTarget::rt_gi_probe_radiance);
        RHI_Texture* tex_rad_1        = GetRenderTarget(Renderer_RenderTarget::rt_gi_probe_radiance_prev);
        RHI_Texture* tex_coverage_0   = GetRenderTarget(Renderer_RenderTarget::rt_gi_probe_coverage);
        RHI_Texture* tex_coverage_1   = GetRenderTarget(Renderer_RenderTarget::rt_gi_probe_coverage_prev);
        RHI_Texture* tex_rad_filtered = GetRenderTarget(Renderer_RenderTarget::rt_gi_probe_radiance_filtered);
        RHI_Texture* tex_irradiance   = GetRenderTarget(Renderer_RenderTarget::rt_gi_probe_irradiance);
        RHI_Texture* tex_raw          = GetRenderTarget(Renderer_RenderTarget::rt_gi_raw);
        RHI_Texture* tex_visibility   = GetRenderTarget(Renderer_RenderTarget::rt_gi_sky_visibility);
        RHI_Texture* tex_hist_0       = GetRenderTarget(Renderer_RenderTarget::rt_gi_history_0);
        RHI_Texture* tex_hist_1       = GetRenderTarget(Renderer_RenderTarget::rt_gi_history_1);
        RHI_Texture* tex_skysphere    = GetLightingEnvironment();
        RHI_Texture* tex_sky_sh       = GetRenderTarget(Renderer_RenderTarget::sky_sh);
        RHI_Texture* tex_depth_prev   = GetRenderTarget(Renderer_RenderTarget::gbuffer_depth_previous);
        RHI_Texture* tex_norm_prev    = GetRenderTarget(Renderer_RenderTarget::gbuffer_normal_previous);
        if (!tex_rad_0 || !tex_rad_1 || !tex_coverage_0 || !tex_coverage_1 || !tex_rad_filtered || !tex_irradiance ||
            !tex_raw || !tex_visibility || !tex_hist_0 || !tex_hist_1 || !tex_skysphere)
            return;

        // Sequencer playback and captures use the full probe grid. Both the probe
        // atlas and the screen-space history must restart when their sampling changes.
        const uint32_t requested = gi_probe_spacing_override.load(memory_order_relaxed);
        const float spacing = requested ? static_cast<float>(requested) : cvar_rt_gi_probe_spacing.GetValue();
        const uint32_t full_grid = spacing >= 32.0f ? 32u : spacing >= 28.0f ? 28u :
                                   spacing >= 24.0f ? 24u : spacing >= 20.0f ? 20u : 16u;
        const bool full_rate = force_full_rate_reflections.load(memory_order_relaxed);
        const bool half_res = !full_rate && cvar_rt_gi_half_res.GetValue();
        const uint32_t tile_size = full_rate ? 16u : (half_res ? 32u : full_grid);
        if (m_pass_state.rt_gi_history.tile_size != tile_size)
        {
            m_pass_state.rt_gi_history.Reset();
            m_pass_state.rt_gi_history.tile_size = tile_size;
        }

        // ping-pong probe metadata and probe radiance atlas in lockstep with rt_gi_history for lumen-style probe-space temporal filtering
        const bool          write_slot_0      = m_pass_state.rt_gi_history.Write() == 0;
        RHI_Texture*        tex_radiance      = write_slot_0 ? tex_rad_0 : tex_rad_1;
        RHI_Texture*        tex_radiance_prev = write_slot_0 ? tex_rad_1 : tex_rad_0;
        RHI_Texture*        tex_coverage      = write_slot_0 ? tex_coverage_0 : tex_coverage_1;
        RHI_Texture*        tex_coverage_prev = write_slot_0 ? tex_coverage_1 : tex_coverage_0;
        const Renderer_Buffer buf_probes_curr = write_slot_0 ? Renderer_Buffer::RtGiProbeData : Renderer_Buffer::RtGiProbeDataPrev;
        const Renderer_Buffer buf_probes_prev = write_slot_0 ? Renderer_Buffer::RtGiProbeDataPrev : Renderer_Buffer::RtGiProbeData;
        const bool          probe_hist_valid  = m_pass_state.rt_gi_history.valid && !m_pass_state.sky.state_changed_this_frame;

        RHI_Shader* shader_place     = GetShader(Renderer_Shader::rt_gi_probe_place_c);
        RHI_Shader* shader_trace     = secondary_lighting_shader(Renderer_Shader::rt_gi_probe_trace_c, Renderer_Shader::rt_gi_probe_trace_few_lights_c);
        RHI_Shader* shader_filter    = GetShader(Renderer_Shader::rt_gi_probe_filter_c);
        RHI_Shader* shader_integrate = GetShader(Renderer_Shader::rt_gi_integrate_c);
        RHI_Shader* shader_temporal  = GetShader(Renderer_Shader::rt_gi_temporal_c);
        RHI_Shader* shader_denoise   = GetShader(Renderer_Shader::rt_gi_denoise_c);
        if (!shader_place || !shader_place->IsCompiled() ||
            !shader_trace || !shader_trace->IsCompiled() ||
            !shader_filter || !shader_filter->IsCompiled() ||
            !shader_integrate || !shader_integrate->IsCompiled() ||
            !shader_temporal || !shader_temporal->IsCompiled() ||
            !shader_denoise || !shader_denoise->IsCompiled())
            return;

        const uint32_t active_w        = GetScaledDimension(tex_raw->GetWidth());
        const uint32_t active_h        = GetScaledDimension(tex_raw->GetHeight());
        const uint32_t grid_w          = max((active_w + tile_size - 1u) / tile_size, 1u);
        const uint32_t grid_h          = max((active_h + tile_size - 1u) / tile_size, 1u);
        const uint32_t uniform_probes  = grid_w * grid_h;
        const uint32_t max_adaptive    = max(uniform_probes / 4u, 64u);
        const uint32_t atlas_probes_x  = max(tex_radiance->GetWidth() / 8u, 1u);
        const uint32_t atlas_probes_y  = max(tex_radiance->GetHeight() / 8u, 1u);
        const uint32_t total_probes    = min(uniform_probes + max_adaptive, atlas_probes_x * atlas_probes_y);
        const uint32_t probe_groups_y  = (total_probes + atlas_probes_x - 1u) / atlas_probes_x;
        const uint32_t debug_mode      = static_cast<uint32_t>(max(cvar_ray_traced_gi_debug.GetValue(), 0.0f));
        const float    sky_mip_count   = static_cast<float>(tex_skysphere->GetMipCount());

        RHI_CommandList::BeginMarker("ray_traced_gi");

        // 1a. uniform screen probe placement + adaptive grid reset
        {
            RenderPass pass("rt_gi_probe_place_uniform", shader_place);
            pass.CommonTextures(rhi_all_mips, false);
            pass.Bind("rt_gi_probes", buf_probes_curr);
            pass.Bind("rt_gi_adaptive_grid", Renderer_Buffer::RtGiProbeAdaptiveGrid);
            pass.Set(pass_rt_gi::tile_size, tile_size);
            pass.Set(pass_rt_gi::grid_width, grid_w);
            pass.Set(pass_rt_gi::grid_height, grid_h);
            pass.Set(pass_rt_gi::max_adaptive_probes, max_adaptive);
            pass.Set(pass_rt_gi::phase, 0u);
            pass.Dispatch((grid_w + 7u) / 8u, (grid_h + 7u) / 8u, 1u);
        }

        // 1b. adaptive subdivision probes on depth/normal discontinuities
        {
            RenderPass pass("rt_gi_probe_place_adaptive", shader_place);
            pass.CommonTextures(rhi_all_mips, false);
            pass.Bind("rt_gi_probes", buf_probes_curr);
            pass.Bind("rt_gi_adaptive_grid", Renderer_Buffer::RtGiProbeAdaptiveGrid);
            pass.Set(pass_rt_gi::tile_size, tile_size);
            pass.Set(pass_rt_gi::grid_width, grid_w);
            pass.Set(pass_rt_gi::grid_height, grid_h);
            pass.Set(pass_rt_gi::max_adaptive_probes, max_adaptive);
            pass.Set(pass_rt_gi::phase, 1u);
            pass.Dispatch((grid_w * 2u + 7u) / 8u, (grid_h * 2u + 7u) / 8u, 1u);
        }

        // 2. Reproject radiance, hit distance and sky/emitter coverage on the same 8x8 directional grid.
        {
            RenderPass pass("rt_gi_probe_trace", shader_trace);
            pass.CommonTextures(rhi_all_mips, false);
            pass.Bind(Renderer_BindingsSrv::tlas, tlas);
            pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
            pass.Bind("radiance_cache", Renderer_Buffer::RadianceCache);
            pass.Bind("rt_gi_probes", buf_probes_curr);
            pass.Bind("rt_gi_probes_prev", buf_probes_prev);
            pass.Bind("rt_gi_adaptive_grid", Renderer_Buffer::RtGiProbeAdaptiveGrid);
            pass.Bind(Renderer_BindingsSrv::tex, tex_skysphere);
            pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::shadow_atlas);
            pass.Bind(Renderer_BindingsSrv::tex3, tex_coverage_prev);
            pass.Bind(Renderer_BindingsSrv::tex4, tex_radiance_prev);
            pass.Bind(Renderer_BindingsSrv::tex6, Renderer_RenderTarget::cloud_shadow);
            pass.Bind(Renderer_BindingsUav::tex, tex_radiance);
            pass.Bind(Renderer_BindingsUav::tex2, tex_coverage);
            pass.Set(pass_rt_gi::tile_size, tile_size);
            pass.Set(pass_rt_gi::grid_width, grid_w);
            pass.Set(pass_rt_gi::grid_height, grid_h);
            pass.Set(pass_rt_gi::max_adaptive_probes, max_adaptive);
            pass.Set(pass_rt_gi::atlas_probes_x, atlas_probes_x);
            pass.Set(pass_rt_gi::light_count, m_count_shading_lights);
            pass.Set(pass_rt_gi::mip_count, sky_mip_count);
            pass.Set(pass_rt_gi::prev_frame_valid, probe_hist_valid);
            pass.Dispatch(atlas_probes_x, probe_groups_y, 1u);
        }

        // 3. 3-pass binomial parallax spatial probe filter + 3rd-order sh irradiance conversion + world cache feedback
        // keeps tex_radiance untouched so next frame's probe temporal history stays sharp and un-smeared
        {
            RHI_Texture* filter_inputs[4]  = { tex_radiance,     tex_rad_filtered, tex_irradiance,   tex_rad_filtered };
            RHI_Texture* filter_outputs[4] = { tex_rad_filtered, tex_irradiance,   tex_rad_filtered, tex_irradiance };
            const char*  filter_names[4]   = { "rt_gi_probe_filter_spatial_0", "rt_gi_probe_filter_spatial_1", "rt_gi_probe_filter_spatial_2", "rt_gi_probe_convert_sh3" };

            for (uint32_t phase = 0u; phase < 4u; phase++)
            {
                RenderPass pass(filter_names[phase], shader_filter);
                pass.CommonTextures(rhi_all_mips, false);
                pass.Bind("radiance_cache", Renderer_Buffer::RadianceCache);
                pass.Bind("rt_gi_probes", buf_probes_curr);
                pass.Bind("rt_gi_adaptive_grid", Renderer_Buffer::RtGiProbeAdaptiveGrid);
                pass.Bind(Renderer_BindingsSrv::tex, filter_inputs[phase]);
                pass.Bind(Renderer_BindingsSrv::tex2, tex_coverage);
                pass.Bind(Renderer_BindingsUav::tex, filter_outputs[phase]);
                pass.Set(pass_rt_gi::tile_size, tile_size);
                pass.Set(pass_rt_gi::grid_width, grid_w);
                pass.Set(pass_rt_gi::grid_height, grid_h);
                pass.Set(pass_rt_gi::max_adaptive_probes, max_adaptive);
                pass.Set(pass_rt_gi::atlas_probes_x, atlas_probes_x);
                pass.Set(pass_rt_gi::phase, phase);
                pass.Dispatch(atlas_probes_x, probe_groups_y, 1u);
            }
        }

        // The bent normal is first consumed by integration. Let the probe
        // passes run concurrently with the graphics queue's AO work.
        if (before_integrate)
        {
            RHI_CommandList::EndMarker();
            before_integrate();
            RHI_CommandList::BeginMarker("ray_traced_gi_resolve");
        }

        // 4. full-resolution bilateral screen probe interpolation + per-pixel short-range rt visibility + radiance cache fallback
        {
            RenderPass pass("rt_gi_integrate", shader_integrate);
            pass.CommonTextures();
            pass.Bind(Renderer_BindingsSrv::tlas, tlas);
            pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
            pass.Bind("radiance_cache", Renderer_Buffer::RadianceCache);
            pass.Bind("rt_gi_probes", buf_probes_curr);
            pass.Bind("rt_gi_adaptive_grid", Renderer_Buffer::RtGiProbeAdaptiveGrid);
            pass.Bind(Renderer_BindingsSrv::tex, tex_irradiance);
            pass.Bind(Renderer_BindingsSrv::tex2, tex_sky_sh ? tex_sky_sh : GetStandardTexture(Renderer_StandardTexture::Black));
            pass.Bind(Renderer_BindingsUav::tex, tex_raw);
            pass.Bind(Renderer_BindingsUav::tex2, tex_visibility);
            pass.Set(pass_rt_gi::tile_size, tile_size);
            pass.Set(pass_rt_gi::grid_width, grid_w);
            pass.Set(pass_rt_gi::grid_height, grid_h);
            pass.Set(pass_rt_gi::max_adaptive_probes, max_adaptive);
            pass.Set(pass_rt_gi::atlas_probes_x, atlas_probes_x);
            pass.Set(pass_rt_gi::debug_mode, debug_mode);
            // A wide probe grid still traces fine contacts. Only the explicit
            // half-resolution mode substitutes screen-space occlusion.
            pass.Set(pass_rt_gi::phase, half_res ? 1u : 0u);
            pass.Dispatch(tex_raw, Renderer::GetResolutionScale());
        }

        // 5. full-resolution motion-vector temporal accumulation + disocclusion bilateral clean
        RHI_Texture* tex_hist_read  = m_pass_state.rt_gi_history.Read()  == 0 ? tex_hist_0 : tex_hist_1;
        RHI_Texture* tex_hist_write = m_pass_state.rt_gi_history.Write() == 0 ? tex_hist_0 : tex_hist_1;
        {
            RenderPass pass("rt_gi_temporal", shader_temporal);
            pass.CommonTextures();
            pass.Bind(Renderer_BindingsSrv::tex, tex_raw);
            pass.Bind(Renderer_BindingsSrv::tex2, tex_hist_read);
            pass.Bind(Renderer_BindingsSrv::tex3, tex_depth_prev ? tex_depth_prev : GetStandardTexture(Renderer_StandardTexture::Black));
            if (tex_norm_prev)
            {
                pass.Bind(Renderer_BindingsSrv::gbuffer_normal_previous, tex_norm_prev);
            }
            pass.Bind(Renderer_BindingsUav::tex, tex_hist_write);
            pass.Set(pass_rt_gi::debug_mode, debug_mode);
            pass.Set(pass_rt_gi::history_valid, probe_hist_valid && tex_depth_prev != nullptr && tex_norm_prev != nullptr);
            pass.Dispatch(tex_hist_write, Renderer::GetResolutionScale());
            m_pass_state.rt_gi_history.Advance();
        }

        // 6. 3-pass post-temporal edge-stopping a-trous spatial denoiser
        // keeps tex_hist_write untouched for next frame's temporal reprojection and writes final denoised gi into tex_raw
        if (debug_mode <= 1u)
        {
            const uint32_t steps[3] = { 1u, 2u, 4u };
            RHI_Texture* inputs[3]  = { tex_hist_write, tex_raw,       tex_hist_read };
            RHI_Texture* outputs[3] = { tex_raw,        tex_hist_read, tex_raw };

            for (uint32_t i = 0u; i < 3u; i++)
            {
                RenderPass pass("rt_gi_denoise", shader_denoise);
                pass.CommonTextures();
                pass.Bind(Renderer_BindingsSrv::tex, inputs[i]);
                pass.Bind(Renderer_BindingsUav::tex, outputs[i]);
                pass.Set(pass_rt_gi::phase, steps[i]);
                pass.Dispatch(outputs[i], Renderer::GetResolutionScale());
            }
        }

        RHI_CommandList::EndMarker();
    }

    void Renderer::Pass_ReSTIR_TraceInitial(RHI_AccelerationStructure* tlas, RHI_Texture* tex_gi, RHI_Texture* tex_skysphere, RHI_Texture* const* reservoirs, uint32_t width, uint32_t height)
    {
        // amd tdrs when tracerays dispatches with uninitialized push constants, all raygen passes must push constants
        RenderPass pass("restir_pt_initial",
            Renderer_Shader::restir_pt_ray_generation_r,
            Renderer_Shader::ray_miss_r,
            Renderer_Shader::ray_hit_r);
        pass.CommonTextures();
        pass.Bind(Renderer_BindingsSrv::tlas, tlas);
        pass.Bind(Renderer_BindingsSrv::tex3, tex_skysphere);

        // reset and bind the per-hit geometry info ring as uav
        GetBuffer(Renderer_Buffer::GeometryInfo)->ResetOffset();
        pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);

        // emissive triangle nee pool, prefix sum and per-triangle data populated by
        // BuildEmissiveTriangleNeePool, count comes through buffer_frame.restir_pt_emissive_tri_count
        pass.Bind(Renderer_BindingsUav::emissive_triangles, Renderer_Buffer::EmissiveTriangles);
        pass.Bind("restir_light_tiles", Renderer_Buffer::RestirLightTiles);
        pass.Bind("restir_environment_cdf", Renderer_Buffer::RestirEnvironmentCdf);
        pass.Bind(Renderer_BindingsUav::tex, tex_gi);
        pass.Bind("restir_specular_output", Renderer_RenderTarget::restir_specular_output);

        for (uint32_t i = 0; i < restir_reservoir_textures; i++)
        {
            pass.Bind(restir_reservoir_uav[i], reservoirs[i]);
        }

        pass.Bind("restir_primary_hit_output", Renderer_RenderTarget::restir_primary_hit);
        pass.Bind("restir_primary_surface_output", Renderer_RenderTarget::restir_primary_surface);

        pass.TraceRays(width, height);
    }

    void Renderer::Pass_ReSTIR_Temporal(RHI_AccelerationStructure* tlas, RHI_Texture* tex_gi, RHI_Texture* const* reservoirs, RHI_Texture* const* reservoirs_prev, uint32_t dispatch_x, uint32_t dispatch_y)
    {
        RHI_Shader* shader_temporal = GetShader(Renderer_Shader::restir_pt_temporal_c);
        if (!shader_temporal || !shader_temporal->IsCompiled())
        {
            return;
        }

        RenderPass pass("restir_pt_temporal", shader_temporal);
        pass.CommonTextures();

        // the temporal pass re-traces the chosen reservoir's visibility ray to kill samples that no longer reach their reconnection vertex
        if (tlas)
        {
            pass.Bind(Renderer_BindingsSrv::tlas, tlas);
        }

        // the shared restir header declares the bindless geometry and emissive triangle
        // resources, bind them so the pass has a complete descriptor set
        pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
        pass.Bind(Renderer_BindingsUav::emissive_triangles, Renderer_Buffer::EmissiveTriangles);
        pass.Bind("restir_light_tiles", Renderer_Buffer::RestirLightTiles);
        pass.Bind("restir_environment_cdf", Renderer_Buffer::RestirEnvironmentCdf);

        for (uint32_t i = 0; i < restir_reservoir_textures; i++)
        {
            pass.Bind(restir_reservoir_srv[i], reservoirs_prev[i]);
            pass.Bind(restir_reservoir_uav[i], reservoirs[i]);
        }

        // the validity gate needs the prior surface depth at prev_uv, the current depth there ghosts moving objects
        if (RHI_Texture* depth_prev = GetRenderTarget(Renderer_RenderTarget::gbuffer_depth_previous))
        {
            pass.Bind(Renderer_BindingsSrv::tex, depth_prev);
        }

        // previous frame normals for the same gate
        if (RHI_Texture* normal_prev = GetRenderTarget(Renderer_RenderTarget::gbuffer_normal_previous))
        {
            pass.Bind(Renderer_BindingsSrv::gbuffer_normal_previous, normal_prev);
        }

        pass.Bind("restir_primary_hit_previous", Renderer_RenderTarget::restir_primary_hit_previous);
        pass.Bind("restir_primary_surface_previous", Renderer_RenderTarget::restir_primary_surface_previous);

        if (RHI_Texture* tex_skysphere = GetRenderTarget(Renderer_RenderTarget::skysphere))
        {
            pass.Bind(Renderer_BindingsSrv::tex3, tex_skysphere);
        }

        // duplication score of the previous frame's reservoirs, drives the adaptive m cap, lin 2026 5
        if (RHI_Texture* tex_duplication = GetRenderTarget(Renderer_RenderTarget::restir_duplication))
        {
            pass.Bind(Renderer_BindingsSrv::tex2, tex_duplication);
        }

        const float history_m_cap = m_pass_state.restir.history_fade_frames > 0 ? restir_history_fade_m_cap : 0.0f;
        pass.Set(pass_restir_temporal::history_m_cap, history_m_cap);

        // the history keeps its samples across a tlas rebuild or a pool rebuild, see UpdateAccelerationStructures and BuildEmissiveTriangleNeePool
        pass.Bind("restir_instance_remap", Renderer_Buffer::RestirInstanceRemap);
        pass.Set(pass_restir_temporal::instance_remap_count, m_pass_state.restir.instance_remap_count);
        pass.Bind("restir_pool_remap", Renderer_Buffer::RestirPoolRemap);
        pass.Set(pass_restir_temporal::pool_remap_count, m_pass_state.restir.pool_remap_count);

        pass.Bind(Renderer_BindingsUav::tex, tex_gi);
        pass.Bind("restir_specular_output", Renderer_RenderTarget::restir_specular_output);
        pass.Dispatch(dispatch_x, dispatch_y, 1);
    }

    bool Renderer::Pass_ReSTIR_SpatialPair(RHI_AccelerationStructure* tlas, RHI_Texture* tex_gi, RHI_Texture* const* reservoirs, RHI_Texture* const* reservoirs_spatial, uint32_t dispatch_x, uint32_t dispatch_y)
    {
        RHI_Shader* shader_shift   = GetShader(Renderer_Shader::restir_pt_spatial_shift_c);
        RHI_Shader* shader_spatial = GetShader(Renderer_Shader::restir_pt_spatial_c);
        if (!shader_shift || !shader_spatial || !shader_shift->IsCompiled() || !shader_spatial->IsCompiled())
        {
            return false;
        }

        RHI_Texture* shift[3];
        for (uint32_t i = 0; i < 3; i++)
        {
            shift[i] = GetRenderTarget(static_cast<Renderer_RenderTarget>(static_cast<uint32_t>(Renderer_RenderTarget::restir_shift0) + i));
        }
        if (!shift[0] || !shift[1] || !shift[2])
        {
            return false;
        }

        // paired spatial reuse, lin 2026 3, the pre-pass shifts each pixel to its partners once so the resample reads both directions
        {
            RenderPass pass("restir_pt_spatial_shift", shader_shift);
            pass.CommonTextures();
            pass.Bind(Renderer_BindingsSrv::tlas, tlas);

            // see the matching comment in Pass_ReSTIR_Temporal
            pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
            pass.Bind(Renderer_BindingsUav::emissive_triangles, Renderer_Buffer::EmissiveTriangles);
            pass.Bind("restir_light_tiles", Renderer_Buffer::RestirLightTiles);
            pass.Bind("restir_environment_cdf", Renderer_Buffer::RestirEnvironmentCdf);
            pass.Bind(Renderer_BindingsUav::restir_pairing, Renderer_Buffer::RestirPairing);

            if (RHI_Texture* tex_skysphere = GetRenderTarget(Renderer_RenderTarget::skysphere))
            {
                pass.Bind(Renderer_BindingsSrv::tex3, tex_skysphere);
            }

            for (uint32_t i = 0; i < restir_reservoir_textures; i++)
            {
                pass.Bind(restir_reservoir_srv[i], reservoirs[i]);
            }

            pass.Bind(Renderer_BindingsUav::tex, shift[0]);
            pass.Bind(Renderer_BindingsUav::tex2, shift[1]);
            pass.Bind(Renderer_BindingsUav::tex3, shift[2]);
            pass.Dispatch(dispatch_x, dispatch_y, 1);
        }

        {
            RenderPass pass("restir_pt_spatial", shader_spatial);
            pass.CommonTextures();

            // Winning replay paths use the same transport resources as the prepass.
            pass.Bind(Renderer_BindingsSrv::tlas, tlas);
            pass.Bind(Renderer_BindingsUav::restir_pairing, Renderer_Buffer::RestirPairing);
            pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
            pass.Bind(Renderer_BindingsUav::emissive_triangles, Renderer_Buffer::EmissiveTriangles);
            pass.Bind("restir_light_tiles", Renderer_Buffer::RestirLightTiles);
            pass.Bind("restir_environment_cdf", Renderer_Buffer::RestirEnvironmentCdf);
            pass.Bind(Renderer_BindingsSrv::tex3, Renderer_RenderTarget::skysphere);

            // pre-pass shift results, one per pairing table
            pass.Bind(Renderer_BindingsSrv::tex, shift[0]);
            pass.Bind(Renderer_BindingsSrv::tex2, shift[1]);
            pass.Bind(Renderer_BindingsSrv::tex4, shift[2]);

            for (uint32_t i = 0; i < restir_reservoir_textures; i++)
            {
                pass.Bind(restir_reservoir_srv[i], reservoirs[i]);
                pass.Bind(restir_reservoir_uav[i], reservoirs_spatial[i]);
            }

            pass.Bind(Renderer_BindingsUav::tex, tex_gi);
            pass.Bind("restir_specular_output", Renderer_RenderTarget::restir_specular_output);
            pass.Dispatch(dispatch_x, dispatch_y, 1);
        }

        // the resample output lands in reservoirs_spatial, swapping pointers is free compared to blitting
        auto& render_targets = GetRenderTargets();
        for (uint32_t i = 0; i < restir_reservoir_textures; i++)
        {
            uint32_t idx_cur     = static_cast<uint32_t>(Renderer_RenderTarget::restir_reservoir0)         + i;
            uint32_t idx_spatial = static_cast<uint32_t>(Renderer_RenderTarget::restir_reservoir_spatial0) + i;
            swap(render_targets[idx_cur], render_targets[idx_spatial]);
        }

        return true;
    }

    void Renderer::Pass_ReSTIR_SwapReservoirs()
    {
        auto& render_targets = GetRenderTargets();
        swap(render_targets[static_cast<uint32_t>(Renderer_RenderTarget::restir_primary_surface)],
             render_targets[static_cast<uint32_t>(Renderer_RenderTarget::restir_primary_surface_previous)]);
        swap(render_targets[static_cast<uint32_t>(Renderer_RenderTarget::restir_primary_hit)],
             render_targets[static_cast<uint32_t>(Renderer_RenderTarget::restir_primary_hit_previous)]);
        for (uint32_t i = 0; i < restir_reservoir_textures; i++)
        {
            uint32_t idx_cur  = static_cast<uint32_t>(Renderer_RenderTarget::restir_reservoir0)      + i;
            uint32_t idx_prev = static_cast<uint32_t>(Renderer_RenderTarget::restir_reservoir_prev0) + i;
            swap(render_targets[idx_cur], render_targets[idx_prev]);
        }

        // the history now holds this frame's reservoirs, they refer to the current tlas slots and pool order
        m_pass_state.restir.instance_remap_count = 0;
        m_pass_state.restir.pool_remap_count     = 0;
    }

    // cpu only pointer swap, call at frame end once every consumer of the current depth and normal targets has finished recording
    void Renderer::Pass_ReSTIR_SwapGBufferHistory()
    {
        auto& render_targets = GetRenderTargets();

        uint32_t idx_depth      = static_cast<uint32_t>(Renderer_RenderTarget::gbuffer_depth);
        uint32_t idx_depth_prev = static_cast<uint32_t>(Renderer_RenderTarget::gbuffer_depth_previous);
        if (render_targets[idx_depth] && render_targets[idx_depth_prev])
        {
            swap(render_targets[idx_depth], render_targets[idx_depth_prev]);
        }

        uint32_t idx_normal      = static_cast<uint32_t>(Renderer_RenderTarget::gbuffer_normal);
        uint32_t idx_normal_prev = static_cast<uint32_t>(Renderer_RenderTarget::gbuffer_normal_previous);
        if (render_targets[idx_normal] && render_targets[idx_normal_prev])
        {
            swap(render_targets[idx_normal], render_targets[idx_normal_prev]);
        }

        uint32_t idx_velocity      = static_cast<uint32_t>(Renderer_RenderTarget::gbuffer_velocity);
        uint32_t idx_velocity_prev = static_cast<uint32_t>(Renderer_RenderTarget::gbuffer_velocity_previous);
        if (render_targets[idx_velocity] && render_targets[idx_velocity_prev])
        {
            swap(render_targets[idx_velocity], render_targets[idx_velocity_prev]);
        }
        const uint32_t gi = static_cast<uint32_t>(Renderer_RenderTarget::restir_denoised);
        const uint32_t gi_prev = static_cast<uint32_t>(Renderer_RenderTarget::restir_denoised_previous);
        if (render_targets[gi] && render_targets[gi_prev])
            swap(render_targets[gi], render_targets[gi_prev]);
    }

    void Renderer::Pass_ReSTIR_PathTracing()
    {
        if (Window::IsMinimized())
            return;

        RHI_Texture* tex_gi     = GetRenderTarget(Renderer_RenderTarget::restir_output);
        RHI_Texture* reservoir0 = GetRenderTarget(Renderer_RenderTarget::restir_reservoir0);

        // restir resources are gated by cvar_restir_pt, nothing to do when they are not allocated
        if (!tex_gi)
            return;

        const uint32_t min_rt_dimension = 64;
        if (tex_gi->GetWidth() < min_rt_dimension || tex_gi->GetHeight() < min_rt_dimension)
            return;

        // a secondary view is not in the tlas, tracing from it would gather the primary scene's
        // radiance, so the preview renders with direct lighting only, the reservoirs that hold
        // the primary's temporal state are left untouched
        if (IsSecondaryViewActive())
        {
            RHI_CommandList::ClearTexture(tex_gi, Color::standard_black);
            return;
        }

        if (!cvar_restir_pt.GetValueAs<bool>() || !RHI_Device::Caps().ray_tracing || !reservoir0)
        {
            if (!m_pass_state.restir.cleared_restir)
            {
                RHI_CommandList::ClearTexture(tex_gi, Color::standard_black);
                m_pass_state.restir.cleared_restir = true;
            }
            return;
        }
        m_pass_state.restir.cleared_restir = false;

        RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure();
        if (!tlas || m_pass_state.skip_rt_trace)
            return;

        RHI_Shader* shader_rgen = GetShader(Renderer_Shader::restir_pt_ray_generation_r);
        RHI_Shader* shader_miss = GetShader(Renderer_Shader::ray_miss_r);
        RHI_Shader* shader_hit  = GetShader(Renderer_Shader::ray_hit_r);
        if (!shader_rgen || !shader_miss || !shader_hit)
        {
            return;
        }
        if (!shader_rgen->IsCompiled() || !shader_miss->IsCompiled() || !shader_hit->IsCompiled())
        {
            return;
        }

        RHI_Texture* reservoirs[restir_reservoir_textures];
        RHI_Texture* reservoirs_prev[restir_reservoir_textures];
        RHI_Texture* reservoirs_spatial[restir_reservoir_textures];
        for (uint32_t i = 0; i < restir_reservoir_textures; i++)
        {
            reservoirs[i]         = GetRenderTarget(static_cast<Renderer_RenderTarget>(static_cast<uint32_t>(Renderer_RenderTarget::restir_reservoir0)         + i));
            reservoirs_prev[i]    = GetRenderTarget(static_cast<Renderer_RenderTarget>(static_cast<uint32_t>(Renderer_RenderTarget::restir_reservoir_prev0)    + i));
            reservoirs_spatial[i] = GetRenderTarget(static_cast<Renderer_RenderTarget>(static_cast<uint32_t>(Renderer_RenderTarget::restir_reservoir_spatial0) + i));
        }
        RHI_Texture* tex_skysphere = GetRenderTarget(Renderer_RenderTarget::skysphere);
        const uint32_t width       = tex_gi->GetWidth();
        const uint32_t height      = tex_gi->GetHeight();
        const uint32_t dispatch_x  = (width  + 7) / 8;
        const uint32_t dispatch_y  = (height + 7) / 8;

        const uint32_t reference_mode = cvar_restir_pt_reference.GetValueAs<uint32_t>();
        if (m_pass_state.restir.reference_mode != reference_mode)
        {
            m_pass_state.restir.reference_mode = reference_mode;
            m_pass_state.restir.reservoirs_initialized = false;
        }

        // one-shot clear after (re)allocation, new textures are not guaranteed zeroed, depth_previous is cleared by the depth
        // prepass, the normal and velocity history are render targets only, ProduceFrame clears them on the graphics queue
        if (!m_pass_state.restir.reservoirs_initialized)
        {
            RHI_CommandList::ClearTexture(GetRenderTarget(Renderer_RenderTarget::restir_primary_hit), Color::standard_transparent);
            RHI_CommandList::ClearTexture(GetRenderTarget(Renderer_RenderTarget::restir_primary_surface), Color::standard_transparent);
            RHI_CommandList::ClearTexture(GetRenderTarget(Renderer_RenderTarget::restir_primary_hit_previous), Color::standard_transparent);
            RHI_CommandList::ClearTexture(GetRenderTarget(Renderer_RenderTarget::restir_primary_surface_previous), Color::standard_transparent);
            for (uint32_t i = 0; i < restir_reservoir_textures; i++)
            {
                RHI_CommandList::ClearTexture(reservoirs[i],         Color::standard_transparent);
                RHI_CommandList::ClearTexture(reservoirs_prev[i],    Color::standard_transparent);
                RHI_CommandList::ClearTexture(reservoirs_spatial[i], Color::standard_transparent);
            }

            // zero duplication keeps the temporal m cap at its default until real history exists
            if (RHI_Texture* tex_duplication = GetRenderTarget(Renderer_RenderTarget::restir_duplication))
            {
                RHI_CommandList::ClearTexture(tex_duplication, Color::standard_black);
            }

            // Section 7 uses sigma = 16 in the sample grid, independent of output upscaling.
            if (RHI_Buffer* pairing_buffer = GetBuffer(Renderer_Buffer::RestirPairing))
            {
                const float sigma = 16.0f;
                vector<uint32_t> pairing(restir_pairing_element_count);
                uint32_t base = 0;
                for (uint32_t t = 0; t < 3; t++)
                {
                    build_restir_pairing_table(restir_pairing_sizes[t], sigma, 0x9E3779B9u * (t + 1), pairing.data() + base);
                    base += restir_pairing_sizes[t] * restir_pairing_sizes[t];
                }
                pairing_buffer->ResetOffset();
                pairing_buffer->Update(pairing.data(), static_cast<uint32_t>(pairing.size() * sizeof(uint32_t)));
            }

            m_pass_state.restir.reservoirs_initialized = true;
        }

        // Cached suffix radiance cannot be edited independently of the selected
        // path and its RIS density. Reject history when transport changes instead.
        // Keep pairing tables and G-buffer history intact on these lightweight resets.
        if (m_pass_state.restir.history_invalid || reference_mode == 2u || reference_mode == 5u)
        {
            RHI_CommandList::ClearTexture(GetRenderTarget(Renderer_RenderTarget::restir_primary_hit_previous), Color::standard_transparent);
            RHI_CommandList::ClearTexture(GetRenderTarget(Renderer_RenderTarget::restir_primary_surface_previous), Color::standard_transparent);
            for (RHI_Texture* reservoir : reservoirs_prev)
                RHI_CommandList::ClearTexture(reservoir, Color::standard_transparent);
            if (RHI_Texture* duplication = GetRenderTarget(Renderer_RenderTarget::restir_duplication))
                RHI_CommandList::ClearTexture(duplication, Color::standard_black);
            m_pass_state.restir.history_invalid = false;
        }

        RHI_Shader* environment_rows = GetShader(Renderer_Shader::restir_pt_environment_rows_c);
        RHI_Shader* environment_marginal = GetShader(Renderer_Shader::restir_pt_environment_marginal_c);
        if (!environment_rows || !environment_marginal || !environment_rows->IsCompiled() || !environment_marginal->IsCompiled())
            return;
        {
            RenderPass pass("restir_pt_environment_rows", environment_rows);
            pass.Bind(Renderer_BindingsSrv::tex3, tex_skysphere);
            pass.Bind("restir_environment_cdf", Renderer_Buffer::RestirEnvironmentCdf);
            pass.Dispatch(512, 1, 1);
        }
        {
            RenderPass pass("restir_pt_environment_marginal", environment_marginal);
            pass.Bind("restir_environment_cdf", Renderer_Buffer::RestirEnvironmentCdf);
            pass.Dispatch(1, 1, 1);
        }

        RHI_Shader* shader_light_tiles = GetShader(Renderer_Shader::restir_pt_light_tiles_c);
        if (!shader_light_tiles || !shader_light_tiles->IsCompiled())
            return;
        {
            RenderPass pass("restir_pt_light_tiles", shader_light_tiles);
            pass.Bind(Renderer_BindingsUav::emissive_triangles, Renderer_Buffer::EmissiveTriangles);
            pass.Bind("restir_light_tiles", Renderer_Buffer::RestirLightTiles);
            pass.Bind("restir_environment_cdf", Renderer_Buffer::RestirEnvironmentCdf);
            pass.Dispatch((128 * 1024) / 64, 1, 1);
        }

        Pass_ReSTIR_TraceInitial(tlas, tex_gi, tex_skysphere, reservoirs, width, height);
        if (reference_mode == 1u)
        {
            // Reference samples never enter the history consumed by the reuse estimator.
            return;
        }
        Pass_ReSTIR_Temporal(tlas, tex_gi, reservoirs, reservoirs_prev, dispatch_x, dispatch_y);
        if (m_pass_state.restir.history_fade_frames > 0)
        {
            m_pass_state.restir.history_fade_frames--;
        }
        if (reference_mode == 2u || reference_mode == 3u)
        {
            Pass_ReSTIR_SwapReservoirs();
            return;
        }
        const bool ran_spatial = Pass_ReSTIR_SpatialPair(tlas, tex_gi, reservoirs, reservoirs_spatial, dispatch_x, dispatch_y);

        // counts shifted copies of the same candidate per pixel, next frame's temporal pass lowers the confidence cap where they cluster
        // Validation mode 6 leaves the map at its reset value to isolate adaptive confidence.
        if (RHI_Texture* tex_duplication = reference_mode == 6u ? nullptr : GetRenderTarget(Renderer_RenderTarget::restir_duplication))
        {
            RHI_Shader* shader_duplication = GetShader(Renderer_Shader::restir_pt_duplication_c);
            if (shader_duplication && shader_duplication->IsCompiled())
            {
                RenderPass pass("restir_pt_duplication", shader_duplication);
                RHI_Texture* reservoir_seed = ran_spatial ? reservoirs_spatial[3] : reservoirs[3];
                RHI_Texture* reservoir_weight = ran_spatial ? reservoirs_spatial[2] : reservoirs[2];
                pass.Bind(Renderer_BindingsSrv::tex, reservoir_seed);
                pass.Bind(Renderer_BindingsSrv::tex2, reservoir_weight);
                pass.Bind(Renderer_BindingsUav::tex, tex_duplication);
                pass.Dispatch(dispatch_x, dispatch_y, 1);
            }
        }

        Pass_ReSTIR_SwapReservoirs();
    }

    void Renderer::Pass_ReSTIR_Denoising()
    {
        // a secondary view composes without gi, and feeding its camera to nrd would make the
        // denoiser see the primary jump away and back, which discards the primary's gi history
        if (Window::IsMinimized() || IsSecondaryViewActive())
        {
            return;
        }

        RHI_Texture* tex_gi_raw      = GetRenderTarget(Renderer_RenderTarget::restir_output);
        RHI_Texture* tex_gi_denoised = GetRenderTarget(Renderer_RenderTarget::restir_denoised);
        if (cvar_restir_pt_reference.GetValueAs<bool>())
        {
            if (tex_gi_raw && tex_gi_denoised)
                Pass_BlitRestirFallback(tex_gi_raw, tex_gi_denoised);
            return;
        }
        RHI_Texture* tex_mv          = GetRenderTarget(Renderer_RenderTarget::nrd_in_mv);
        RHI_Texture* tex_normal      = GetRenderTarget(Renderer_RenderTarget::nrd_in_normal_roughness);
        RHI_Texture* tex_view_z      = GetRenderTarget(Renderer_RenderTarget::nrd_in_viewz);
        RHI_Texture* tex_in          = GetRenderTarget(Renderer_RenderTarget::nrd_in_diff_radiance);
        RHI_Texture* tex_out         = GetRenderTarget(Renderer_RenderTarget::nrd_out_diff_radiance);
        if (!tex_gi_raw || !tex_gi_denoised || !tex_mv || !tex_normal || !tex_view_z || !tex_in || !tex_out)
        {
            if (tex_gi_raw && tex_gi_denoised)
            {
                Pass_BlitRestirFallback(tex_gi_raw, tex_gi_denoised);
            }
            return;
        }

        const uint32_t min_rt_dimension = 64;
        if (tex_gi_raw->GetWidth() < min_rt_dimension || tex_gi_raw->GetHeight() < min_rt_dimension)
        {
            Pass_BlitRestirFallback(tex_gi_raw, tex_gi_denoised);
            return;
        }

        RHI_Shader* shader_pack   = GetShader(Renderer_Shader::restir_pt_nrd_pack_c);
        RHI_Shader* shader_unpack = GetShader(Renderer_Shader::restir_pt_nrd_unpack_c);
        if (!shader_pack || !shader_unpack || !shader_pack->IsCompiled() || !shader_unpack->IsCompiled())
        {
            Pass_BlitRestirFallback(tex_gi_raw, tex_gi_denoised);
            return;
        }

        {
            RenderPass pass("restir_pt_denoise");

            RHI_CommandList::BeginMarker("nrd_pack");
            {
                pass.CommonTextures();
                pass.Shader(shader_pack, "restir_pt_nrd_pack");
                pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::restir_specular_output);
                pass.Bind("restir_specular_input", Renderer_RenderTarget::restir_specular_nrd_in);
                pass.Bind(Renderer_BindingsSrv::tex, tex_gi_raw);
                pass.Bind(Renderer_BindingsUav::tex, tex_mv);
                pass.Bind(Renderer_BindingsUav::tex2, tex_normal);
                pass.Bind(Renderer_BindingsUav::tex3, tex_view_z);
                pass.Bind(Renderer_BindingsUav::tex4, tex_in);
                pass.Dispatch(tex_gi_raw);
            }
            RHI_CommandList::EndMarker();

            RHI_CommandList::BeginMarker("nrd_dispatch");
            {
                if (!RHI_VendorTechnology::NRD_Dispatch(Nrd_Preset::Gi, tex_mv, tex_normal, tex_view_z, tex_in, tex_out, nullptr, 0, 0,
                    GetRenderTarget(Renderer_RenderTarget::restir_specular_nrd_in), GetRenderTarget(Renderer_RenderTarget::restir_specular_nrd_out)))
                {
                    Pass_BlitRestirFallback(tex_gi_raw, tex_gi_denoised);
                    RHI_CommandList::EndMarker();
                    return;
                }
            }
            RHI_CommandList::EndMarker();

            RHI_CommandList::BeginMarker("nrd_unpack");
            {
                pass.Shader(shader_unpack, "restir_pt_nrd_unpack");
                pass.Bind(Renderer_BindingsSrv::tex4, Renderer_RenderTarget::restir_specular_nrd_out);
                pass.Bind(Renderer_BindingsSrv::tex, tex_out);
                pass.Bind(Renderer_BindingsUav::tex, tex_gi_denoised);
                pass.Dispatch(tex_gi_denoised);
            }
            RHI_CommandList::EndMarker();
        }

        RHI_Shader* shader_repair = GetShader(Renderer_Shader::restir_pt_repair_c);
        RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure();
        if (shader_repair && shader_repair->IsCompiled() && tlas && !m_pass_state.skip_rt_trace)
        {
            RenderPass pass("restir_pt_repair", shader_repair);
            pass.CommonTextures();
            pass.Bind(Renderer_BindingsSrv::tlas, tlas);
            pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
            pass.Bind(Renderer_BindingsUav::emissive_triangles, Renderer_Buffer::EmissiveTriangles);
            pass.Bind("restir_light_tiles", Renderer_Buffer::RestirLightTiles);
            pass.Bind("restir_environment_cdf", Renderer_Buffer::RestirEnvironmentCdf);
            pass.Bind(Renderer_BindingsSrv::tex3, Renderer_RenderTarget::skysphere);
            pass.Bind(Renderer_BindingsUav::tex, tex_gi_denoised);
            pass.Dispatch(tex_gi_denoised);
        }
    }

    void Renderer::Pass_ScreenSpaceShadows()
    {
        RHI_Texture* tex_sss = GetRenderTarget(Renderer_RenderTarget::sss);

        // bend sss is screen space from one depth view, applying left eye contacts to the right eye
        // darkens half the frame, clear to lit and skip until a stereo aware path exists
        if (IsStereoView())
        {
            if (tex_sss)
            {
                RHI_CommandList::ClearTexture(tex_sss, Color(1.0f, 1.0f, 1.0f, 1.0f));
            }
            return;
        }

        // this used to early out when ray traced shadows were on, on the grounds that the trace already
        // captures exact contact occlusion. it only captures what is in the acceleration structure, and
        // gpu scatter owns no entities, so grass and micro detail are missing from it entirely. the screen
        // space trace sees whatever reached the depth buffer, so both run now and the lighting pass takes
        // the darker of the two, which leaves geometry the trace can see unchanged

        // nothing writes the target when no light qualifies, and the lighting pass still samples it for
        // any light whose flags claim contact shadows, so the last frame that did write would keep being
        // applied. clear to lit and leave. an inactive light is uploaded with zero intensity and lights nothing
        if (m_frame_packet.valid)
        {
            if (m_frame_packet.sss_directional_forwards.empty())
            {
                if (tex_sss)
                {
                    RHI_CommandList::ClearTexture(tex_sss, Color(1.0f, 1.0f, 1.0f, 1.0f));
                }
                return;
            }

            RenderPass pass("screen_space_shadows", Renderer_Shader::sss_c_bend);
            pass.Bind(Renderer_BindingsSrv::tex, Renderer_RenderTarget::gbuffer_depth);
            pass.Bind(Renderer_BindingsUav::tex_sss, tex_sss);

            uint32_t array_slice_index = 0;
            for (const Vector3& light_forward : m_frame_packet.sss_directional_forwards)
            {
                if (array_slice_index == tex_sss->GetDepth())
                {
                    SP_LOG_WARNING("Render target has reached the maximum number of lights it can hold");
                    break;
                }

                const math::Matrix& view_projection = Renderer::view().frame.view_projection;
                const Vector4 p                     = Vector4(-light_forward, 0.0f) * view_projection;
                const int32_t active_width          = static_cast<int32_t>(GetScaledDimension(tex_sss->GetWidth(), GetResolutionScale()));
                const int32_t active_height         = static_cast<int32_t>(GetScaledDimension(tex_sss->GetHeight(), GetResolutionScale()));
                float in_light_projection[]         = { p.x, p.y, p.z, p.w };
                int32_t in_viewport_size[]          = { active_width, active_height };
                int32_t in_min_render_bounds[]      = { 0, 0 };
                int32_t in_max_render_bounds[]      = { active_width, active_height };
                Bend::DispatchList dispatch_list    = Bend::BuildDispatchList(in_light_projection, in_viewport_size, in_min_render_bounds, in_max_render_bounds, false);

                pass.Set(pass_bend_sss::light_coordinate, Vector4(dispatch_list.LightCoordinate_Shader[0], dispatch_list.LightCoordinate_Shader[1], dispatch_list.LightCoordinate_Shader[2], dispatch_list.LightCoordinate_Shader[3]));
                pass.Set(pass_bend_sss::near_depth, 1.0f);
                pass.Set(pass_bend_sss::far_depth, 0.0f);
                pass.Set(pass_bend_sss::array_slice, array_slice_index++);
                pass.Set(pass_bend_sss::inv_depth_texture_size, Vector2(1.0f / tex_sss->GetWidth(), 1.0f / tex_sss->GetHeight()));

                for (int32_t dispatch_index = 0; dispatch_index < dispatch_list.DispatchCount; ++dispatch_index)
                {
                    const Bend::DispatchData& dispatch = dispatch_list.Dispatch[dispatch_index];
                    pass.Set(pass_bend_sss::wave_offset, Vector2(static_cast<float>(dispatch.WaveOffset_Shader[0]), static_cast<float>(dispatch.WaveOffset_Shader[1])));
                    pass.Dispatch(dispatch.WaveCount[0], dispatch.WaveCount[1], dispatch.WaveCount[2]);
                }
            }
            return;
        }

        bool any_light = false;
        const auto& lights = GetViewLightEntities();
        for (Entity* entity : lights)
        {
            Light* light = entity->GetComponent<Light>();
            any_light    = any_light ||
                           (light                                           &&
                            entity->GetActive()                             &&
                            light->GetLightType() == LightType::Directional &&
                            light->GetFlag(LightFlags::Shadows)             &&
                            light->GetFlag(LightFlags::ShadowsScreenSpace)  &&
                            light->GetIntensityRadiometric() != 0.0f);
            if (any_light) break;
        }
        if (!any_light)
        {
            if (tex_sss)
            {
                RHI_CommandList::ClearTexture(tex_sss, Color(1.0f, 1.0f, 1.0f, 1.0f));
            }
            return;
        }

        RenderPass pass("screen_space_shadows", Renderer_Shader::sss_c_bend);
        pass.Bind(Renderer_BindingsSrv::tex, Renderer_RenderTarget::gbuffer_depth);
        pass.Bind(Renderer_BindingsUav::tex_sss, tex_sss);

        uint32_t array_slice_index = 0;
        for (Entity* entity : lights)
        {
            if (Light* light = entity->GetComponent<Light>())
            {
                if (light->GetLightType() != LightType::Directional || !light->GetFlag(LightFlags::Shadows) || !light->GetFlag(LightFlags::ShadowsScreenSpace) || light->GetIntensityRadiometric() == 0.0f)
                {
                    continue;
                }

                if (array_slice_index == tex_sss->GetDepth())
                {
                    SP_LOG_WARNING("Render target has reached the maximum number of lights it can hold");
                    break;
                }

                const math::Matrix& view_projection = Renderer::view().frame.view_projection;
                Vector4 p = {};

                // todo: why do we need to flip sign?
                p = Vector4(-light->GetEntity()->GetForward(), 0.0f) * view_projection;

                // the depth only covers the scaled subrect, the light has to project into that viewport, texel size stays the full texture's
                const int32_t active_width       = static_cast<int32_t>(GetScaledDimension(tex_sss->GetWidth(), GetResolutionScale()));
                const int32_t active_height      = static_cast<int32_t>(GetScaledDimension(tex_sss->GetHeight(), GetResolutionScale()));
                float in_light_projection[]      = { p.x, p.y, p.z, p.w };
                int32_t in_viewport_size[]       = { active_width, active_height };
                int32_t in_min_render_bounds[]   = { 0, 0 };
                int32_t in_max_render_bounds[]   = { active_width, active_height };
                Bend::DispatchList dispatch_list = Bend::BuildDispatchList(in_light_projection, in_viewport_size, in_min_render_bounds, in_max_render_bounds, false);

                pass.Set(pass_bend_sss::light_coordinate, Vector4(dispatch_list.LightCoordinate_Shader[0], dispatch_list.LightCoordinate_Shader[1], dispatch_list.LightCoordinate_Shader[2], dispatch_list.LightCoordinate_Shader[3]));

                light->SetScreenSpaceShadowsSliceIndex(array_slice_index);
                pass.Set(pass_bend_sss::near_depth, 1.0f);
                pass.Set(pass_bend_sss::far_depth, 0.0f);
                pass.Set(pass_bend_sss::array_slice, array_slice_index++);
                pass.Set(pass_bend_sss::inv_depth_texture_size, Vector2(1.0f / tex_sss->GetWidth(), 1.0f / tex_sss->GetHeight()));

                for (int32_t dispatch_index = 0; dispatch_index < dispatch_list.DispatchCount; ++dispatch_index)
                {
                    const Bend::DispatchData& dispatch = dispatch_list.Dispatch[dispatch_index];
                    pass.Set(pass_bend_sss::wave_offset, Vector2(static_cast<float>(dispatch.WaveOffset_Shader[0]), static_cast<float>(dispatch.WaveOffset_Shader[1])));
                    pass.Dispatch(dispatch.WaveCount[0], dispatch.WaveCount[1], dispatch.WaveCount[2]);
                }
            }
        }
    }

    void Renderer::Pass_LightClusterAssign()
    {
        RenderPass pass("light_cluster_assign");

        // clear the overflow counter every frame, the shader bumps it atomically once per overflowing cluster
        // and the light pass / cpu telemetry reads it back as the count for this frame
        {
            const uint32_t zero = 0;
            RHI_CommandList::UpdateBuffer(GetBuffer(Renderer_Buffer::ClusterStats), 0, sizeof(uint32_t), &zero, false);
        }

        // when only the directional sun is active there are no clustered lights, the light shader guards
        // with total_lights > 1 so the grid contents are unread, skip the dispatch entirely
        if (m_count_active_lights <= 1)
        {
            return;
        }

        pass.Shader(Renderer_Shader::light_cluster_assign_c, "light_cluster_assign");
        pass.Bind(Renderer_BindingsUav::cluster_light_grid, Renderer_Buffer::ClusterLightGrid);
        pass.Bind(Renderer_BindingsUav::cluster_light_indices, Renderer_Buffer::ClusterLightIndices);
        pass.Bind(Renderer_BindingsUav::cluster_stats, Renderer_Buffer::ClusterStats);

        // one dispatch even in vr, the grid lives in left eye space which contains the right eye to well under a tile, so force eye 0
        pass.Eye(0);
        pass.Dispatch(CLUSTER_COUNT_X, CLUSTER_COUNT_Y, CLUSTER_COUNT_Z);
    }

    void Renderer::Pass_LightClusterVisualize()
    {
        uint32_t mode = cvar_cluster_visualize.GetValueAs<uint32_t>();
        if (mode == 0)
        {
            return;
        }

        RHI_Texture* tex_debug = GetRenderTarget(Renderer_RenderTarget::debug_output);
        if (!tex_debug)
        {
            return;
        }

        RenderPass pass("light_cluster_visualize", Renderer_Shader::light_cluster_visualize_c);

        // depth feeds the per pixel cluster id, debug_output is the heatmap target
        pass.Bind(Renderer_BindingsSrv::gbuffer_depth, Renderer_RenderTarget::gbuffer_depth);
        pass.Bind(Renderer_BindingsUav::tex, tex_debug);

        // the visualize shader reads the grid populated by light_cluster_assign in compute batch a
        pass.Bind(Renderer_BindingsUav::cluster_light_grid, Renderer_Buffer::ClusterLightGrid);
        pass.Bind(Renderer_BindingsUav::cluster_light_indices, Renderer_Buffer::ClusterLightIndices);

        // the cap is a cvar so users can tune contrast per scene, defaults to 4 which matches typical street-lamp density
        pass.Set(pass_light_cluster_visualize::mode, mode);
        pass.Set(pass_light_cluster_visualize::cap, max(cvar_cluster_visualize_cap.GetValue(), 1.0f));
        pass.Dispatch(tex_debug, 1.0f);
    }

    void Renderer::Pass_LightFlares(uint32_t eye_layer /*= rhi_all_mips*/)
    {
        if (m_count_active_lights <= 1)
        {
            return;
        }

        RHI_Shader* shader_v = GetShader(Renderer_Shader::light_flare_v);
        RHI_Shader* shader_p = GetShader(Renderer_Shader::light_flare_p);
        if (!shader_v || !shader_p || !shader_v->IsCompiled() || !shader_p->IsCompiled())
        {
            return;
        }

        RHI_Texture* tex_out = GetRenderTarget(Renderer_RenderTarget::frame_render);
        if (!tex_out)
        {
            return;
        }

        RenderPass pass("light_flares", shader_v, shader_p);
        pass.CommonTextures(eye_layer);
        pass.Blend(RHI_BlendMode::Additive);
        pass.ColorTarget(tex_out);
        pass.ResolutionScale(true);

        const float near_distance   = 25.0f; // meters where flares are fully gone
        const float fade_length     = 20.0f; // meters over which flares fade in
        const float size_scale      = 1.0f;
        const float intensity_scale = 1.0f;
        const float max_size_px     = 6.0f;
        const bool occlusion        = true;
        const float disc_size_px    = min(max_size_px * 2.0f + 2.0f, 128.0f);

        pass.Set(pass_light_flare::near_distance, near_distance);
        pass.Set(pass_light_flare::size_scale, size_scale);
        pass.Set(pass_light_flare::intensity_scale, intensity_scale);
        pass.Set(pass_light_flare::disc_size, disc_size_px);
        pass.Set(pass_light_flare::max_size, max_size_px);
        pass.Set(pass_light_flare::occlusion, occlusion);
        pass.Set(pass_light_flare::fade_length, fade_length);

        for (uint32_t i = 1; i < m_count_active_lights; i++)
        {
            pass.Set(pass_light_flare::light_index, i);
            pass.Draw(6);
        }
    }

    void Renderer::Pass_Fog(uint32_t eye)
    {
        RHI_Shader* shader_sky       = GetShader(Renderer_Shader::fog_sky_visibility_c);
        RHI_Shader* shader_inject    = GetShader(Renderer_Shader::fog_inject_c);
        RHI_Shader* shader_integrate = GetShader(Renderer_Shader::fog_integrate_c);
        RHI_Texture* tex_scatter     = GetRenderTarget(Renderer_RenderTarget::fog_scatter);
        RHI_Texture* tex_history     = GetRenderTarget(Renderer_RenderTarget::fog_scatter_history);
        RHI_Texture* tex_integrated  = GetRenderTarget(Renderer_RenderTarget::fog_integrated);
        RHI_Texture* tex_water_source = GetRenderTarget(Renderer_RenderTarget::fog_water_source);
        RHI_Texture* tex_water_history = GetRenderTarget(Renderer_RenderTarget::fog_water_history);
        RHI_Texture* tex_extinction = GetRenderTarget(Renderer_RenderTarget::fog_extinction);
        RHI_Texture* tex_transmittance = GetRenderTarget(Renderer_RenderTarget::fog_transmittance);
        RHI_Texture* tex_sky_visibility = GetRenderTarget(Renderer_RenderTarget::fog_sky_visibility);
        RHI_Texture* tex_sky_probe = GetRenderTarget(Renderer_RenderTarget::fog_sky_probe);
        if (!tex_scatter || !tex_history || !tex_integrated || !tex_extinction || !tex_transmittance || !tex_water_source || !tex_water_history || !tex_sky_visibility || !tex_sky_probe)
        {
            return;
        }

        if (!shader_sky || !shader_sky->IsCompiled() ||
            !shader_inject || !shader_inject->IsCompiled() ||
            !shader_integrate || !shader_integrate->IsCompiled())
        {
            RenderPass pass("fog_clear");
            for (RHI_Texture* volume : { tex_scatter, tex_history, tex_extinction, tex_water_source, tex_water_history, tex_integrated })
            {
                RHI_CommandList::ClearTexture(volume, Color(0.0f, 0.0f, 0.0f, 0.0f));
            }
            RHI_CommandList::ClearTexture(tex_transmittance, Color(1.0f, 1.0f, 1.0f, 1.0f));
            RHI_CommandList::ClearTexture(tex_sky_visibility, Color(1.0f, 1.0f, 1.0f, 1.0f));
            m_pass_state.fog_history.Reset();
            return;
        }

        const bool use_history =
            m_pass_state.fog_history.valid &&
            !IsSecondaryViewActive() &&
            !(IsStereoView()) &&
            !m_pass_state.sky.state_changed_this_frame &&
            (Renderer::view().frame.camera_position - Renderer::view().frame.camera_position_previous).LengthSquared() < 100.0f &&
            eye == 0;

        RHI_Texture* tex_write = m_pass_state.fog_history.SelectWrite(tex_scatter, tex_history);
        RHI_Texture* tex_read  = m_pass_state.fog_history.SelectRead(tex_scatter, tex_history);
        m_pass_state.fog_source = tex_write == tex_scatter ? Renderer_RenderTarget::fog_scatter : Renderer_RenderTarget::fog_scatter_history;
        RHI_Texture* water_write = m_pass_state.fog_history.SelectWrite(tex_water_source, tex_water_history);
        RHI_Texture* water_read = m_pass_state.fog_history.SelectRead(tex_water_source, tex_water_history);
        m_pass_state.fog_water_source = water_write == tex_water_source ? Renderer_RenderTarget::fog_water_source : Renderer_RenderTarget::fog_water_history;

        const uint32_t groups_x = (renderer_fog_volume_width + 7) / 8;
        const uint32_t groups_y = (renderer_fog_volume_height + 7) / 8;
        const uint32_t groups_z = (renderer_fog_volume_depth + 3) / 4;

        RHI_AccelerationStructure* tlas = nullptr;
        if (RHI_Device::Caps().ray_tracing)
        {
            tlas = GetTopLevelAccelerationStructure();
            if (tlas && !tlas->GetRhiResource())
            {
                tlas = nullptr;
            }
        }

        // A reference view never renders a shadow atlas. A sky-only scene has no TLAS either.
        const bool sample_atlas = !IsRayTracedShadowsActive() && !IsRestirActive() && !IsPathTracingActive();
        const bool trace_shadows = !sample_atlas && tlas;
        {
            RenderPass pass("fog_sky_visibility", shader_sky);
            pass.Set(pass_fog::trace_shadows, trace_shadows);
            pass.Bind("tex_fog_sky_visibility_uav", tex_sky_visibility);
            pass.Bind(Renderer_BindingsUav::tex, tex_sky_probe);
            pass.Bind(Renderer_BindingsSrv::tex, GetLightingEnvironment());
            pass.Bind(Renderer_BindingsSrv::tex5, Renderer_RenderTarget::cloud_shadow);
            if (tlas)
            {
                pass.Bind(Renderer_BindingsSrv::tlas, tlas);
                pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
            }
            pass.Dispatch(
                (renderer_fog_sky_width + 7) / 8,
                (renderer_fog_sky_height + 7) / 8,
                (renderer_fog_sky_depth + 3) / 4
            );
        }

        {
            RenderPass pass("fog_inject", shader_inject);
            pass.Bind("ocean_wave_bounds", Renderer_Buffer::OceanWaveBounds);
            pass.Bind("tex_fog_sky_visibility", tex_sky_visibility);
            pass.Bind("tex_fog_water_source_uav", water_write);
            pass.Bind("tex_fog_water_source", water_read);
            pass.Bind("tex_fog_extinction_uav", tex_extinction);
            pass.Bind(Renderer_BindingsUav::tex3d, tex_write);
            pass.Bind(Renderer_BindingsSrv::tex3d, tex_read);
            pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::shadow_atlas);
            pass.Bind(Renderer_BindingsSrv::tex4, tex_sky_probe);
            pass.Bind(Renderer_BindingsSrv::tex5, Renderer_RenderTarget::cloud_shadow);
            pass.Bind(Renderer_BindingsUav::volumetric_light_indices, Renderer_Buffer::VolumetricLightIndices);

            // shadow rays alpha test foliage through the hit records
            if (tlas)
            {
                pass.Bind(Renderer_BindingsSrv::tlas, tlas);
                pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
            }

            if (RHI_Texture* tex_ocean_norm = GetRenderTarget(Renderer_RenderTarget::ocean_normal))
            {
                pass.Bind("tex_ocean_normal", tex_ocean_norm);
            }

            RHI_Texture* tex_ocean_disp = GetRenderTarget(
                m_pass_state.ocean_history.SelectWrite(
                    Renderer_RenderTarget::ocean_displacement,
                    Renderer_RenderTarget::ocean_displacement_previous
                )
            );
            if (tex_ocean_disp)
            {
                pass.Bind("tex_ocean_displacement", tex_ocean_disp);
            }

            pass.Set(pass_fog::reset_history, !use_history);
            pass.Set(pass_fog::trace_shadows, trace_shadows);
            pass.Set(pass_fog::sample_atlas, sample_atlas);
            pass.Set(pass_fog::mist_density, max(cvar_mist_density.GetValue(), 0.0f));
            pass.Set(pass_fog::mist_height, max(cvar_mist_height.GetValue(), 1.0f));
            pass.Set(pass_fog::ground_mist, max(cvar_ground_mist.GetValue(), 0.0f));
            pass.Set(pass_fog::mist_variation, clamp(cvar_mist_variation.GetValue(), 0.0f, 1.0f));
            pass.Dispatch(groups_x, groups_y, groups_z);
        }

        {
            RenderPass pass("fog_integrate", shader_integrate);
            pass.Bind("tex_fog_water_source", m_pass_state.fog_water_source);
            pass.Bind("tex_fog_extinction", tex_extinction);
            pass.Bind("tex_fog_transmittance_uav", tex_transmittance);
            pass.Bind("tex_fog_air_source", tex_write);
            pass.Bind("tex_fog_scattering_uav", tex_integrated);
            pass.Dispatch(groups_x, groups_y, 1);
        }

        // a secondary view only wrote the slot the primary overwrites next, resetting here would
        // throw away the primary's accumulated fog and the whole viewport would pulse per preview
        if (IsSecondaryViewActive())
        {
            return;
        }
        if (eye == 0)
        {
            m_pass_state.fog_history.Advance();
        }
        else
        {
            m_pass_state.fog_history.Reset();
        }
    }

    void Renderer::Pass_Fog_Composite(uint32_t eye_layer /*= rhi_all_mips*/)
    {
        // a preview is a studio shot, the world's haze would wash an asset out in proportion to how big it is
        if (IsSecondaryViewActive())
        {
            return;
        }

        RenderPass pass("fog_composite", Renderer_Shader::fog_composite_c);
        pass.CommonTextures(eye_layer);
        pass.Bind(Renderer_BindingsSrv::tex, Renderer_RenderTarget::lut_atmosphere_transmittance);
        pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::lut_atmosphere_multiscatter);
        pass.Set(pass_fog::debug_mode, cvar_fog_debug.GetValue());
        pass.Bind("tex_fog_extinction", Renderer_RenderTarget::fog_extinction);
        pass.Bind("tex_fog_air_source", m_pass_state.fog_source);
        pass.Bind("tex_fog_water_source", m_pass_state.fog_water_source);
        pass.Bind("tex_fog_scattering", Renderer_RenderTarget::fog_integrated);
        pass.Bind("tex_fog_transmittance", Renderer_RenderTarget::fog_transmittance);
        pass.Bind(Renderer_BindingsUav::tex, Renderer_RenderTarget::frame_render);
        pass.Dispatch(Renderer_RenderTarget::frame_render, Renderer::GetResolutionScale());
    }

    static void bind_smoke_shadows(RenderPass& pass)
    {
        auto& fluid = Renderer::m_pass_state.particle_fluid;
        if (!fluid.idle)
        {
            const uint32_t flags = RHI_Texture_Uav | RHI_Texture_Srv | RHI_Texture_ClearBlit;
            fluid.idle = make_shared<RHI_Texture>(RHI_Texture_Type::Type3D, 1, 1, 1, 1, RHI_Format::R16G16B16A16_Float, flags, "particle_fluid_idle");
            RHI_CommandList::ClearTexture(fluid.idle.get(), Color(0.0f, 0.0f, 0.0f, 0.0f));
        }
        const bool fluid_active  = fluid.valid && fluid.cell_size > 0.0f && fluid.scalar[fluid.current] != nullptr;
        const bool volume_active = fluid.resolved_volume != nullptr;

        pass.Set(pass_particles_fluid::origin,        fluid_active ? fluid.origin : Vector3::Zero);
        pass.Set(pass_particles_fluid::cell_size,     fluid_active ? fluid.cell_size : 0.0f);
        pass.Set(pass_particles_fluid::history_valid, volume_active);
        pass.Bind("tex_fluid_scalar",   fluid_active ? fluid.scalar[fluid.current].get()   : fluid.idle.get());
        pass.Bind(Renderer_BindingsSrv::tex3d, volume_active ? fluid.resolved_volume : fluid.idle.get());
    }

    void Renderer::Pass_Light(const bool is_transparent_pass, uint32_t eye_layer /*= rhi_all_mips*/)
    {
        const auto& fluid        = m_pass_state.particle_fluid;
        const bool fluid_active  = fluid.valid && fluid.cell_size > 0.0f && fluid.scalar[fluid.current] != nullptr;
        const bool volume_active = fluid.resolved_volume != nullptr;

        // every light dispatch reads the same resources, the tiled opaque path runs it more than once
        auto bind_light = [&](RenderPass& pass)
        {
            pass.CommonTextures(eye_layer);
            pass.Bind(Renderer_BindingsUav::tex_sss, Renderer_RenderTarget::sss);
            pass.Bind(Renderer_BindingsSrv::tex, Renderer_RenderTarget::skysphere);
            pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::shadow_atlas);
            pass.Bind(Renderer_BindingsSrv::tex4, Renderer_RenderTarget::ray_traced_shadows);
            pass.Bind(Renderer_BindingsSrv::rt_shadows_local, Renderer_RenderTarget::ray_traced_shadows_local);
            pass.Bind(Renderer_BindingsSrv::tex5, Renderer_RenderTarget::cloud_shadow);
            pass.Bind(Renderer_BindingsUav::tex, Renderer_RenderTarget::light_diffuse);
            pass.Bind(Renderer_BindingsUav::tex2, Renderer_RenderTarget::light_specular);

            // clustered lighting grid, written by light_cluster_assign in compute batch a
            pass.Bind(Renderer_BindingsUav::cluster_light_grid, Renderer_Buffer::ClusterLightGrid);
            pass.Bind(Renderer_BindingsUav::cluster_light_indices, Renderer_Buffer::ClusterLightIndices);

            bind_smoke_shadows(pass);

            // tlas and hit records for the inline local light rays, they alpha test foliage
            if (RHI_Device::Caps().ray_tracing)
            {
                if (RHI_AccelerationStructure* tlas = GetTopLevelAccelerationStructure())
                {
                    if (tlas->GetRhiResource())
                    {
                        pass.Bind(Renderer_BindingsSrv::tlas, tlas);
                        pass.Bind(Renderer_BindingsUav::geometry_info, Renderer_Buffer::GeometryInfo);
                    }
                }
            }

            pass.Transparent(is_transparent_pass);
        };

        // opaque pixels are classified per 8x8 tile, tiles without hair, skin or eyes run a variant built without those
        // paths, the registers a shader allocates follow its heaviest path whether a pixel takes it or not
        RHI_Texture* tex_light_diffuse = GetRenderTarget(Renderer_RenderTarget::light_diffuse);
        const float    scale           = GetResolutionScale();
        const uint32_t width_active    = max(static_cast<uint32_t>(floorf(static_cast<float>(tex_light_diffuse->GetWidth()) * scale)), 1u);
        const uint32_t height_active   = max(static_cast<uint32_t>(floorf(static_cast<float>(tex_light_diffuse->GetHeight()) * scale)), 1u);
        const uint32_t tiles_x         = (width_active + 7u) / 8u;
        const uint32_t tiles_y         = (height_active + 7u) / 8u;
        RHI_Buffer*    buf_tile_args   = GetBuffer(Renderer_Buffer::LightTileArgs);
        RHI_Buffer*    buf_tiles       = EnsureBufferCapacity(Renderer_Buffer::LightTiles, sizeof(uint32_t), 2u * tiles_x * tiles_y, "light_tiles");

        // values of pass_light::tile_category, see light.hlsl
        const uint32_t tile_category_standard = 0u;
        const uint32_t tile_category_special  = 1u;
        const uint32_t tile_category_screen   = 2u;

        RHI_Shader* shader_classify = GetShader(Renderer_Shader::light_classify_c);
        RHI_Shader* shader_standard = GetShader(Renderer_Shader::light_standard_c);
        const bool  tiled           =
            !is_transparent_pass &&
            shader_classify && shader_classify->IsCompiled() &&
            shader_standard && shader_standard->IsCompiled();
        if (!tiled)
        {
            RenderPass pass(is_transparent_pass ? "light_transparent" : "light", Renderer_Shader::light_c);
            bind_light(pass);
            pass.Bind(96u, buf_tiles);
            pass.Set(pass_light::tile_category, tile_category_screen);
            pass.Dispatch(Renderer_RenderTarget::light_diffuse, Renderer::GetResolutionScale());
            return;
        }

        const Sb_IndirectDispatchArgs zero_args[2] =
        {
            { 0u, 1u, 1u },
            { 0u, 1u, 1u }
        };
        RHI_CommandList::UpdateBuffer(buf_tile_args, 0, sizeof(zero_args), zero_args, false);

        // frames with ray traced shadows, no restir, no ocean and no smoke, fluid or particle volume light their standard
        // tiles with the variant those paths are compiled out of, see light.hlsl
        RHI_Shader* shader_standard_lean = GetShader(Renderer_Shader::light_standard_lean_c);
        const bool  frame_lean           =
            IsRayTracedShadowsActive() && !IsRestirActive() &&
            view().frame.ocean_enabled < 0.5f &&
            !fluid_active && !volume_active &&
            shader_standard_lean && shader_standard_lean->IsCompiled();

        // In mono the opaque pass can consume the sun and local masks directly.
        // Omit inline traversal and its alpha-test state only when every caster fits.
        if (frame_lean && !IsStereoView() && all_shadows_have_masks())
        {
            RHI_Shader* masked = GetShader(Renderer_Shader::light_standard_masked_c);
            if (masked && masked->IsCompiled())
                shader_standard_lean = masked;
        }

        {
            RenderPass pass("light_classify", shader_classify);
            bind_light(pass);
            pass.Bind(86u, buf_tile_args);
            pass.Bind(87u, buf_tiles);
            pass.Set(pass_light::foliage_special, frame_lean);
            pass.Dispatch(tiles_x, tiles_y, 1u);
        }

        {
            RenderPass pass(frame_lean ? "light_standard_lean" : "light_standard", frame_lean ? shader_standard_lean : shader_standard);
            bind_light(pass);
            pass.Bind(96u, buf_tiles);
            pass.Set(pass_light::tile_category, tile_category_standard);
            pass.DispatchIndirect(buf_tile_args, 0u);
        }

        {
            RenderPass pass("light", Renderer_Shader::light_c);
            bind_light(pass);
            pass.Bind(96u, buf_tiles);
            pass.Set(pass_light::tile_category, tile_category_special);
            pass.DispatchIndirect(buf_tile_args, static_cast<uint32_t>(sizeof(Sb_IndirectDispatchArgs)));
        }
    }

    void Renderer::Pass_Light_Subsurface(uint32_t eye_layer /*= rhi_all_mips*/)
    {
        m_pass_state.subsurface_scattered = false;

        // a full screen dispatch, skipped unless some material in the world diffuses light under its surface
        if (!cvar_subsurface_scattering.GetValueAs<bool>() || !m_pass_state.subsurface_profiles_present)
        {
            return;
        }

        RHI_Shader* shader_c           = GetShader(Renderer_Shader::light_subsurface_c);
        RHI_Texture* tex_light_diffuse = GetRenderTarget(Renderer_RenderTarget::light_diffuse);
        RHI_Texture* tex_out           = GetRenderTarget(Renderer_RenderTarget::light_diffuse_scattered);
        if (!shader_c || !shader_c->IsCompiled() || !tex_light_diffuse || !tex_out)
        {
            return;
        }

        RenderPass pass("light_subsurface", shader_c);
        pass.CommonTextures(eye_layer);
        pass.Transparent(false);
        pass.Bind(Renderer_BindingsSrv::tex, tex_light_diffuse);
        pass.Bind(Renderer_BindingsUav::tex, tex_out);
        pass.Dispatch(tex_out, Renderer::GetResolutionScale());
        m_pass_state.subsurface_scattered = pass.Ready();
    }

    void Renderer::Pass_Light_Composition(const bool is_transparent_pass, uint32_t eye_layer /*= rhi_all_mips*/)
    {
        // opaque diffuse may have been spread under the surface, transparents are lit after that pass and stay as they are
        const bool scattered           = !is_transparent_pass && m_pass_state.subsurface_scattered;
        RHI_Texture* tex_light_diffuse = GetRenderTarget(IsRestirActive() ? Renderer_RenderTarget::restir_denoised :
            (scattered ? Renderer_RenderTarget::light_diffuse_scattered : Renderer_RenderTarget::light_diffuse));

        RenderPass pass(is_transparent_pass ? "light_composition_transparent" : "light_composition", Renderer_Shader::light_composition_c);
        pass.CommonTextures(eye_layer);
        pass.Transparent(is_transparent_pass);
        pass.Bind(Renderer_BindingsUav::tex, Renderer_RenderTarget::frame_render);
        pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::skysphere);
        pass.Bind(Renderer_BindingsSrv::tex3, tex_light_diffuse);
        if (IsRestirActive())
        {
            bind_smoke_shadows(pass);
            pass.Bind(Renderer_BindingsSrv::tex6, scattered ?
                GetRenderTarget(Renderer_RenderTarget::light_diffuse_scattered) : GetStandardTexture(Renderer_StandardTexture::Black));
            pass.Bind("tex_fog_extinction", Renderer_RenderTarget::fog_extinction);
            pass.Bind("tex_fog_air_source", m_pass_state.fog_source);
            pass.Bind("tex_fog_water_source", m_pass_state.fog_water_source);
            pass.Bind("tex_fog_scattering", Renderer_RenderTarget::fog_integrated);
            pass.Bind("tex_fog_transmittance", Renderer_RenderTarget::fog_transmittance);
            pass.Bind(Renderer_BindingsSrv::tex4, Renderer_RenderTarget::gbuffer_depth_opaque_output);
            pass.Bind(Renderer_BindingsSrv::tex5, Renderer_RenderTarget::sky_sh);
        }
        else
        {
            pass.Bind(Renderer_BindingsSrv::tex4, Renderer_RenderTarget::light_specular);
        }
        if (is_transparent_pass)
        {
            if (RHI_Texture* tex_opaque = GetRenderTarget(Renderer_RenderTarget::frame_render_opaque))
            {
                pass.Bind(Renderer_BindingsSrv::tex, tex_opaque);
            }
        }
        pass.Dispatch(Renderer_RenderTarget::frame_render, Renderer::GetResolutionScale());
    }

    void Renderer::Pass_Light_Ibl(const bool is_transparent_pass, uint32_t eye_layer /*= rhi_all_mips*/)
    {
        RenderPass pass(is_transparent_pass ? "light_image_based_transparent" : "light_image_based", Renderer_Shader::light_image_based_c);
        pass.CommonTextures(eye_layer);
        pass.Transparent(is_transparent_pass);
        pass.Bind(Renderer_BindingsUav::tex, Renderer_RenderTarget::frame_render);
        pass.Bind(Renderer_BindingsUav::tex_sss, Renderer_RenderTarget::sss);
        pass.Bind(Renderer_BindingsSrv::tex2, Renderer_RenderTarget::lut_brdf_specular);
        RHI_Texture* environment = GetLightingEnvironment();
        pass.Bind(Renderer_BindingsSrv::tex3, environment);
        // l2 sh projected from the skysphere, used for directional diffuse ibl
        RHI_Texture* tex_sky_sh = GetRenderTarget(Renderer_RenderTarget::sky_sh);
        pass.Bind(Renderer_BindingsSrv::tex5, tex_sky_sh ? tex_sky_sh : GetStandardTexture(Renderer_StandardTexture::Black));

        // bind ray traced gi indirect irradiance when active for opaque pass
        RHI_Texture* tex_rt_gi = nullptr;
        if (!is_transparent_pass && IsRayTracedGiActive() && m_pass_state.rt_gi_history.valid)
        {
            tex_rt_gi = GetRenderTarget(Renderer_RenderTarget::rt_gi_raw);
        }
        pass.Bind(Renderer_BindingsSrv::tex6, tex_rt_gi ? tex_rt_gi : GetStandardTexture(Renderer_StandardTexture::Black));
        pass.Set(pass_light_image_based::environment_mip_count, static_cast<float>(environment->GetMipCount()));
        pass.Set(pass_light_image_based::rt_gi_debug, tex_rt_gi ? static_cast<uint32_t>(max(cvar_ray_traced_gi_debug.GetValue(), 0.0f)) : 0u);
        pass.Set(pass_light_image_based::rt_gi_ready, tex_rt_gi != nullptr);
        BindSplitRc(pass, is_transparent_pass);
        pass.Dispatch(Renderer_RenderTarget::frame_render, Renderer::GetResolutionScale());
    }
}
