/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "vendor_technology.h"
#include "device.h"
#include "../core/thread_pool.h"
#include "../core/window.h"
#include "../display/display.h"
#include "../rendering/renderer_internal.h"

namespace spartan
{
    std::future<void> RHI_VendorTechnology::BeginSwapChainCreation(RHI_Present_Mode present, uint32_t buffer_count)
    {
        void* window          = Window::GetHandleSDL();
        const uint32_t width  = Window::GetWidthInPixels();
        const uint32_t height = Window::GetHeightInPixels();
        const bool hdr        = Display::GetHdr();
        auto create = [=]()
        {
            RHI_Device::CreateSwapChain(window, width, height, present, buffer_count, hdr, "renderer");
        };

        // Overlap driver startup with render target creation where the window system allows it.
        if (RHI_Device::GetApiType() != RHI_Api_Type::Metal)
            return ThreadPool::RunDetached(create);

        // SDL creates a Cocoa view for Metal, so run on the main thread and return a ready future.
        std::packaged_task<void()> task(create);
        auto result = task.get_future();
        task();
        return result;
    }

    Renderer_AntiAliasing_Upsampling RHI_VendorTechnology::DefaultUpscaler()
    {
        using Method = Renderer_AntiAliasing_Upsampling;
        const auto& caps = RHI_Device::Caps();
        if (caps.dlss)
            return Method::AA_Dlss_Upscale_Dlss;
        if (caps.metalfx)
            return Method::AA_MetalFx_Upscale_MetalFx;
        return Method::AA_Taau_Upscale_Taau;
    }

    bool RHI_VendorTechnology::IsUpscalerSelectable(Renderer_AntiAliasing_Upsampling method)
    {
        using Method = Renderer_AntiAliasing_Upsampling;
        const auto& caps = RHI_Device::Caps();
        switch (method)
        {
            // Scripted menus keep the MetalFX choice even when it resolves to TAAU.
            case Method::AA_MetalFx_Upscale_MetalFx:
            case Method::AA_Off_Upscale_Linear:
            case Method::AA_Fxaa_Upscale_Linear:
            case Method::AA_Taau_Upscale_Taau: return true;
            case Method::AA_Xess_Upscale_Xess: return caps.xess;
            case Method::AA_Fsr_Upscale_Fsr:   return FSR_IsAvailable();
            case Method::AA_Dlss_Upscale_Dlss:
            {
                if (!caps.dlss || !DLSS_IsReady())
                    return false;

                // NGX must expose a mode for the current output size.
                const auto& output = Renderer::GetResolutionOutput();
                const uint32_t width  = static_cast<uint32_t>(output.x);
                const uint32_t height = static_cast<uint32_t>(output.y);
                uint32_t w = width;
                uint32_t h = height;
                return DLSS_SanitizeRenderResolution(w, h, width, height);
            }
        }
        return false;
    }

    Renderer_AntiAliasing_Upsampling RHI_VendorTechnology::ResolveUpscaler(Renderer_AntiAliasing_Upsampling requested)
    {
        using Method = Renderer_AntiAliasing_Upsampling;
        const auto& caps = RHI_Device::Caps();
        const char* unavailable = nullptr;
        switch (requested)
        {
            case Method::AA_Xess_Upscale_Xess:       if (!caps.xess)    unavailable = "XeSS";    break;
            case Method::AA_Dlss_Upscale_Dlss:       if (!caps.dlss)    unavailable = "DLSS";    break;
            case Method::AA_MetalFx_Upscale_MetalFx: if (!caps.metalfx) unavailable = "MetalFX"; break;
            default: break;
        }
        if (unavailable)
        {
            SP_LOG_INFO("%s is not available on this device, using TAAU", unavailable);
            return Method::AA_Taau_Upscale_Taau;
        }
        return requested;
    }

    bool RHI_VendorTechnology::IsVendorUpscaler(Renderer_AntiAliasing_Upsampling method)
    {
        using Method = Renderer_AntiAliasing_Upsampling;
        return method == Method::AA_Xess_Upscale_Xess || method == Method::AA_Dlss_Upscale_Dlss ||
               method == Method::AA_Fsr_Upscale_Fsr   || method == Method::AA_MetalFx_Upscale_MetalFx;
    }

    Renderer_AntiAliasing_Upsampling RHI_VendorTechnology::UpscalerForFrame(Renderer_AntiAliasing_Upsampling method, bool stereo)
    {
        // Vendor contexts have one history. DLSS can still be loading in the background.
        using Method = Renderer_AntiAliasing_Upsampling;
        if ((stereo && IsVendorUpscaler(method)) || (method == Method::AA_Dlss_Upscale_Dlss && !DLSS_IsReady()))
            return Method::AA_Taau_Upscale_Taau;

        return method;
    }

    float RHI_VendorTechnology::Upscaler_GetResolutionScaleMin(Renderer_AntiAliasing_Upsampling method, const math::Vector2& render, const math::Vector2& output)
    {
        using Method = Renderer_AntiAliasing_Upsampling;
        switch (method)
        {
            case Method::AA_Dlss_Upscale_Dlss:       return DLSS_GetResolutionScaleMin(render, output);
            case Method::AA_Xess_Upscale_Xess:       return XeSS_GetResolutionScaleMin(render, output);
            case Method::AA_MetalFx_Upscale_MetalFx: return MetalFx_GetResolutionScaleMin(render, output);
            default: return 0.0f;
        }
    }

    bool RHI_VendorTechnology::Upscaler_GenerateJitterSample(Renderer_AntiAliasing_Upsampling method, math::Vector2& jitter)
    {
        using Method = Renderer_AntiAliasing_Upsampling;
        switch (method)
        {
            case Method::AA_Dlss_Upscale_Dlss: DLSS_GenerateJitterSample(&jitter.x, &jitter.y); return true;
            case Method::AA_Xess_Upscale_Xess: XeSS_GenerateJitterSample(&jitter.x, &jitter.y); return true;
            case Method::AA_Fsr_Upscale_Fsr:   FSR_GenerateJitterSample(&jitter.x, &jitter.y);  return true;
            default: return false; // MetalFX accepts the renderer's Halton sequence.
        }
    }

    RHI_VendorTechnology::UpscaleResult RHI_VendorTechnology::Upscaler_Dispatch(Renderer_AntiAliasing_Upsampling method, RHI_Texture* color,
        RHI_Texture* depth, RHI_Texture* velocity, RHI_Texture* output, RHI_Texture* reactive)
    {
        using Method = Renderer_AntiAliasing_Upsampling;
        switch (method)
        {
            case Method::AA_Xess_Upscale_Xess:
                return XeSS_Dispatch(color, depth, velocity, output, reactive) ? UpscaleResult::Success : UpscaleResult::Retry;
            case Method::AA_Dlss_Upscale_Dlss:
                return DLSS_Dispatch(color, depth, velocity, output, reactive) ? UpscaleResult::Success : UpscaleResult::Retry;
            case Method::AA_Fsr_Upscale_Fsr:
                return FSR_Dispatch(color, depth, velocity, output, reactive) ? UpscaleResult::Success : UpscaleResult::Unavailable;
            case Method::AA_MetalFx_Upscale_MetalFx:
                return MetalFx_Dispatch(color, depth, velocity, output) ? UpscaleResult::Success : UpscaleResult::Unavailable;
            default: return UpscaleResult::Unavailable;
        }
    }

    namespace
    {
        using Denoiser = RHI_VendorTechnology::ReflectionDenoiser;

        // Only these backends link the NRD integration. Use the same fallback for
        // new profiles, settings loaded on another platform and live changes.
#if defined(_WIN32) && (defined(API_GRAPHICS_D3D12) || defined(API_GRAPHICS_VULKAN))
        constexpr bool nrd_supported = true;
#else
        constexpr bool nrd_supported = false;
#endif
        constexpr Denoiser default_denoiser = nrd_supported ? Denoiser::Nrd : Denoiser::FidelityFx;

        void on_reflection_denoiser_change(const CVarVariant& value);
        TConsoleVar<float> cvar_reflection_denoiser("r.reflection_denoiser", static_cast<float>(default_denoiser),
            "Reflection denoiser (0 Off, 1 NVIDIA NRD, 2 AMD FidelityFX). Picked for the GPU at startup. Without NRD or ray tracing, 1 selects FidelityFX.",
            on_reflection_denoiser_change);
        TConsoleVar<float> cvar_fidelityfx_reflections_stability("r.fidelityfx_reflections_stability", 0.8f,
            "FidelityFX reflection history clipping (0.1 responsive, 1 stable)");

        void on_reflection_denoiser_change(const CVarVariant& value)
        {
            const float requested = std::get<float>(value);
            if (requested != static_cast<float>(Denoiser::Off) && requested != static_cast<float>(Denoiser::FidelityFx))
                cvar_reflection_denoiser.SetValue(static_cast<float>(default_denoiser));
        }
    }

    RHI_VendorTechnology::RayReconstructionGuides RHI_VendorTechnology::m_ray_reconstruction_guides;

#if !defined(_WIN32) || !defined(API_GRAPHICS_D3D12)
    bool RHI_VendorTechnology::RayReconstruction_IsSupported() { return false; }
    bool RHI_VendorTechnology::RayReconstruction_IsActive()    { return false; }
    bool RHI_VendorTechnology::RayReconstruction_Dispatch(RHI_Texture* color, RHI_Texture* depth, RHI_Texture* velocity, RHI_Texture* output) { return false; }
#endif

    bool RHI_VendorTechnology::RayReconstruction_IsWanted()
    {
        using namespace Renderer;
        if (!cvar_ray_reconstruction.GetValueAs<bool>() || !RayReconstruction_IsSupported() || !RHI_Device::Caps().ray_tracing)
            return false;

        // ReSTIR traces a fraction of the pixels, more noise than the model can clean, so it keeps NRD.
        // The path tracing reference resolves its own noise.
        if (cvar_antialiasing_upsampling.GetValueAs<Renderer_AntiAliasing_Upsampling>() != Renderer_AntiAliasing_Upsampling::AA_Dlss_Upscale_Dlss ||
            IsStereoView() || IsPathTracingActive() || IsRestirActive())
            return false;

        RHI_Shader* shader = GetShader(Renderer_Shader::ray_reconstruction_guides_c);
        if (!shader || !shader->IsCompiled())
            return false;

        return IsRayTracedShadowsActive() || cvar_ray_traced_reflections.GetValue() == 1.0f;
    }

    void RHI_VendorTechnology::RayReconstruction_ReleaseGuides()
    {
        m_ray_reconstruction_guides = {};
    }

    bool RHI_VendorTechnology::RayReconstruction_PrepareGuides()
    {
        using namespace Renderer;
        using Target = Renderer_RenderTarget;
        RHI_Texture* color = GetRenderTarget(Target::frame_render);
        if (!color)
            return false;

        auto target = [&](std::shared_ptr<RHI_Texture>& texture, RHI_Format format, const char* name)
        {
            if (!texture || texture->GetWidth() != color->GetWidth() || texture->GetHeight() != color->GetHeight())
            {
                texture = std::make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, color->GetWidth(), color->GetHeight(), 1, 1, format, RHI_Texture_Srv | RHI_Texture_Uav, name);
            }
            return texture.get();
        };
        auto& guides = m_ray_reconstruction_guides;

        RHI_Texture* specular = cvar_ray_traced_reflections.GetValue() == 1.0f ? GetRenderTarget(Target::reflections) : nullptr;

        RenderPass pass("ray_reconstruction_guides", Renderer_Shader::ray_reconstruction_guides_c);
        pass.CommonTextures(rhi_all_mips, false);
        pass.Bind(Renderer_BindingsSrv::tex,  specular ? specular : GetStandardTexture(Renderer_StandardTexture::Black));
        pass.Bind(Renderer_BindingsUav::tex,  target(guides.diffuse_albedo,   RHI_Format::R8G8B8A8_Unorm,     "rr_diffuse_albedo"));
        pass.Bind(Renderer_BindingsUav::tex2, target(guides.specular_albedo,  RHI_Format::R8G8B8A8_Unorm,     "rr_specular_albedo"));
        pass.Bind(Renderer_BindingsUav::tex3, target(guides.normal_roughness, RHI_Format::R16G16B16A16_Float, "rr_normal_roughness"));
        pass.Bind(Renderer_BindingsUav::tex4, target(guides.reflection_velocity, RHI_Format::R16G16_Float,    "rr_reflection_velocity"));
        pass.Dispatch(guides.diffuse_albedo.get());
        return pass.Ready();
    }

    std::array<RHI_VendorTechnology::ReflectionShader, 6> RHI_VendorTechnology::Reflections_GetShaders()
    {
        const bool nrd = nrd_supported && RHI_Device::Caps().ray_tracing;
        return {{
            { Renderer_Shader::reflections_pack_c,      nrd ? "nrd_pack_reflections.hlsl" : nullptr },
            { Renderer_Shader::reflections_unpack_c,    nrd ? "nrd_unpack_reflections.hlsl" : nullptr },
            { Renderer_Shader::reflections_prepare_c,   "reflections_checkerboard.hlsl" },
            { Renderer_Shader::reflections_reproject_c, "dnsr.hlsl", "DNSR_REPROJECT" },
            { Renderer_Shader::reflections_prefilter_c, "dnsr.hlsl", "DNSR_PREFILTER" },
            { Renderer_Shader::reflections_resolve_c,   "dnsr.hlsl", "DNSR_RESOLVE" }
        }};
    }

    void RHI_VendorTechnology::Reflections_Prepare(ReflectionFilter& filter, RHI_Texture* output, bool checkerboard, bool half_resolution)
    {
        using namespace Renderer;
        const auto ready = [](Renderer_Shader id)
        {
            RHI_Shader* shader = GetShader(id);
            return shader && shader->IsCompiled();
        };

        using Target = Renderer_RenderTarget;
        Denoiser requested = cvar_reflection_denoiser.GetValueAs<Denoiser>();
        // NRD's guides are shared with the ray traced shadows, screen space reflections alone use FidelityFX
        if (requested == Denoiser::Nrd && !RHI_Device::Caps().ray_tracing)
            requested = Denoiser::FidelityFx;
        if (filter.denoiser != requested)
            filter.history_valid = false;

        filter.input = output;
        filter.denoiser = Denoiser::Off;

        // Ray Reconstruction needs a ray in every pixel, its noise must not be spread over neighbours first.
        if (RayReconstruction_IsActive())
        {
            filter.checkerboard = false;
            RHI_Texture* unfiltered = GetRenderTarget(Target::nrd_out_spec_radiance);
            if (unfiltered && ready(Renderer_Shader::ray_reconstruction_reflections_c))
                filter.input = unfiltered;
            return;
        }

        // Shading can run before the shadow denoiser, which overwrites nrd_in_spec_radiance
        // and the nrd_screen guides. Only the reflection filters write nrd_out_spec_radiance.
        RHI_Texture* scratch = GetRenderTarget(Target::nrd_out_spec_radiance);
        const bool targets_ready = scratch && GetRenderTarget(Target::nrd_in_spec_radiance) && GetRenderTarget(Target::nrd_screen_viewz);

        // NRD consumes the packed checkerboard directly. Its first half-resolution
        // frame needs every sample before alternating the traced pixels.
        if (requested == Denoiser::Nrd && targets_ready && GetRenderTarget(Target::nrd_screen_mv) &&
            GetRenderTarget(Target::nrd_screen_normal_roughness) && ready(Renderer_Shader::reflections_pack_c) &&
            ready(Renderer_Shader::reflections_unpack_c))
        {
            filter.denoiser = Denoiser::Nrd;
            filter.checkerboard = checkerboard && (!half_resolution || filter.history_valid);
            filter.history.reset();
            return;
        }

        // FidelityFX reads full rows. Expand the packed samples into a separate
        // target first, including when temporal filtering is explicitly disabled.
        if (requested == Denoiser::FidelityFx && !IsStereoView() && targets_ready &&
            ready(Renderer_Shader::reflections_reproject_c) && ready(Renderer_Shader::reflections_prefilter_c) &&
            ready(Renderer_Shader::reflections_resolve_c))
        {
            filter.denoiser = Denoiser::FidelityFx;
        }
        filter.checkerboard = checkerboard && scratch && (!half_resolution || filter.denoiser == Denoiser::FidelityFx) &&
            ready(Renderer_Shader::reflections_prepare_c);
        filter.input = filter.checkerboard ? scratch : output;
    }

    bool RHI_VendorTechnology::Denoise_ReflectionsNrd(ReflectionFilter& filter, RHI_Texture* tex_reflections, uint32_t eye_layer)
    {
        using namespace Renderer;
        RHI_Texture* tex_mv          = GetRenderTarget(Renderer_RenderTarget::nrd_screen_mv);
        RHI_Texture* tex_normal      = GetRenderTarget(Renderer_RenderTarget::nrd_screen_normal_roughness);
        RHI_Texture* tex_view_z      = GetRenderTarget(Renderer_RenderTarget::nrd_screen_viewz);
        RHI_Texture* tex_in          = GetRenderTarget(Renderer_RenderTarget::nrd_in_spec_radiance);
        RHI_Texture* tex_out         = GetRenderTarget(Renderer_RenderTarget::nrd_out_spec_radiance);
        const bool checkerboard      = filter.checkerboard;
        RenderPass pass("reflections_denoise");

        RHI_CommandList::BeginMarker("nrd_pack");
        {
            pass.CommonTextures(eye_layer, false);
            pass.Shader(Renderer_Shader::reflections_pack_c, "nrd_pack_reflections");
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
            denoised = NRD_Dispatch(Denoise_Signal::Reflections, tex_mv, tex_normal, tex_view_z, tex_in, tex_out, nullptr, 0, eye, nullptr, nullptr, checkerboard);
        }
        RHI_CommandList::EndMarker();

        // Restore full sampling on half-resolution targets if reconstruction
        // is unavailable. Unpack this frame even on a failed dispatch.
        filter.history_valid = denoised;
        if (denoised || checkerboard)
        {
            RHI_CommandList::BeginMarker("nrd_unpack");
            {
                pass.CommonTextures(eye_layer, false);
                pass.Shader(Renderer_Shader::reflections_unpack_c, "nrd_unpack_reflections");
                pass.Bind(Renderer_BindingsSrv::tex, denoised ? tex_out : tex_in);
                pass.Bind(Renderer_BindingsSrv::tex2, tex_in);
                pass.Bind(Renderer_BindingsUav::tex, tex_reflections);
                pass.Set(pass_nrd_reflections::checkerboard, !denoised);
                pass.Set(pass_nrd_reflections::packed_input, checkerboard);
                pass.Dispatch(tex_reflections, GetResolutionScale());
            }
            RHI_CommandList::EndMarker();
        }
        return denoised;
    }

    struct RHI_VendorTechnology::ReflectionHistory
    {
        std::shared_ptr<RHI_Texture> radiance;
        std::shared_ptr<RHI_Texture> surface;
        std::shared_ptr<RHI_Texture> depth;
        std::shared_ptr<RHI_Texture> average;
        uint64_t frame  = 0;
        uint64_t target = 0;
        uint32_t width  = 0;
        uint32_t height = 0;
    };

    bool RHI_VendorTechnology::Denoise_ReflectionsFidelityFx(ReflectionFilter& filter, RHI_Texture* reflections, uint32_t eye_layer)
    {
        using namespace Renderer;
        using Target = Renderer_RenderTarget;
        if (!filter.history)
            filter.history = std::make_shared<ReflectionHistory>();
        auto& state = *filter.history;
        const uint32_t width  = GetScaledDimension(reflections->GetWidth());
        const uint32_t height = GetScaledDimension(reflections->GetHeight());
        const uint32_t tiles_x = (width + 7) / 8;
        const uint32_t tiles_y = (height + 7) / 8;
        bool history_valid = filter.history_valid && state.frame + 1 == GetFrameNumber() &&
                             state.width == width && state.height == height &&
                             state.target == reflections->GetObjectId();
        auto target = [&](std::shared_ptr<RHI_Texture>& texture, RHI_Format format, const char* name, bool tiled = false)
        {
            // Reserve the maximum rectangle so a scale change never reallocates the history.
            const uint32_t w = tiled ? (reflections->GetWidth() + 7) / 8 : reflections->GetWidth();
            const uint32_t h = tiled ? (reflections->GetHeight() + 7) / 8 : reflections->GetHeight();
            if (!texture || texture->GetWidth() != w || texture->GetHeight() != h)
            {
                history_valid = false;
                texture = std::make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, w, h, 1, 1, format, RHI_Texture_Srv | RHI_Texture_Uav, name);
            }
            return texture.get();
        };

        // Reprojection consumes all three histories before resolve replaces them.
        RHI_Texture* history  = target(state.radiance, RHI_Format::R16G16B16A16_Float, "dnsr_history");
        RHI_Texture* surface  = target(state.surface,  RHI_Format::R16G16B16A16_Float, "dnsr_surface");
        RHI_Texture* depth    = target(state.depth,    RHI_Format::R32G32_Float,       "dnsr_depth");
        RHI_Texture* average  = target(state.average,  RHI_Format::R16G16B16A16_Float, "dnsr_average", true);
        RHI_Texture* filtered = GetRenderTarget(Target::nrd_in_spec_radiance);
        RHI_Texture* previous = GetRenderTarget(Target::nrd_out_spec_radiance);
        RHI_Texture* samples  = GetRenderTarget(Target::nrd_screen_viewz);
        const float stability = std::clamp(cvar_fidelityfx_reflections_stability.GetValue(), 0.1f, 1.0f);
        auto dispatch = [&](RenderPass& pass)
        {
            pass.Set(pass_dnsr::width, width);
            pass.Set(pass_dnsr::height, height);
            pass.Set(pass_dnsr::history_valid, history_valid);
            pass.Set(pass_dnsr::stability, stability);
            pass.Dispatch(tiles_x, tiles_y);
        };

        {
            RenderPass pass("dnsr_reproject", Renderer_Shader::reflections_reproject_c);
            pass.CommonTextures(eye_layer, false);
            pass.Bind(Renderer_BindingsSrv::tex,  reflections);
            pass.Bind(Renderer_BindingsSrv::tex2, history);
            pass.Bind(Renderer_BindingsSrv::tex3, surface);
            pass.Bind(Renderer_BindingsSrv::tex4, depth);
            pass.Bind(Renderer_BindingsUav::tex,  previous);
            pass.Bind(Renderer_BindingsUav::tex2, samples);
            pass.Bind(Renderer_BindingsUav::tex3, average);
            dispatch(pass);
        }
        {
            RenderPass pass("dnsr_prefilter", Renderer_Shader::reflections_prefilter_c);
            pass.CommonTextures(eye_layer, false);
            pass.Bind(Renderer_BindingsSrv::tex,  reflections);
            pass.Bind(Renderer_BindingsSrv::tex2, previous);
            pass.Bind(Renderer_BindingsSrv::tex3, average);
            pass.Bind(Renderer_BindingsUav::tex,  filtered);
            dispatch(pass);
        }
        {
            RenderPass pass("dnsr_resolve", Renderer_Shader::reflections_resolve_c);
            pass.CommonTextures(eye_layer, false);
            pass.Bind(Renderer_BindingsSrv::tex,  filtered);
            pass.Bind(Renderer_BindingsSrv::tex2, previous);
            pass.Bind(Renderer_BindingsSrv::tex3, average);
            pass.Bind(Renderer_BindingsSrv::tex4, samples);
            pass.Bind(Renderer_BindingsUav::tex,  reflections);
            pass.Bind(Renderer_BindingsUav::tex2, history);
            pass.Bind(Renderer_BindingsUav::tex3, surface);
            pass.Bind(Renderer_BindingsUav::tex4, depth);
            dispatch(pass);
        }
        state.width = width;
        state.height = height;
        state.target = reflections->GetObjectId();
        state.frame = GetFrameNumber();
        filter.history_valid = true;
        return true;
    }

    bool RHI_VendorTechnology::Denoise_Reflections(const DenoiseRequest& request)
    {
        using namespace Renderer;
        if (!request.reflections || !request.output)
            return false;

        // NRD reads the packed checkerboard, everything else needs the full image first.
        ReflectionFilter& filter = *request.reflections;
        if (filter.checkerboard && filter.denoiser != Denoiser::Nrd)
        {
            RenderPass pass("reflections_checkerboard", Renderer_Shader::reflections_prepare_c);
            pass.CommonTextures(request.eye_layer, false);
            pass.Bind(Renderer_BindingsSrv::tex, request.input);
            pass.Bind(Renderer_BindingsUav::tex, request.output);
            pass.Dispatch(request.output, GetResolutionScale());
        }
        else if (filter.denoiser == Denoiser::Off && request.input != request.output)
        {
            RenderPass pass("ray_reconstruction_reflections", Renderer_Shader::ray_reconstruction_reflections_c);
            pass.CommonTextures(request.eye_layer, false);
            pass.Bind(Renderer_BindingsSrv::tex, request.input);
            pass.Bind(Renderer_BindingsUav::tex, request.output);
            pass.Dispatch(request.output, GetResolutionScale());
        }

        switch (filter.denoiser)
        {
            case Denoiser::Nrd:        return Denoise_ReflectionsNrd(filter, request.output, request.eye_layer);
            case Denoiser::FidelityFx: return Denoise_ReflectionsFidelityFx(filter, request.output, request.eye_layer);
            case Denoiser::Off:        break;
        }
        filter.history_valid = false;
        filter.history.reset();
        return false;
    }

    // NRD only, FidelityFX is integrated for reflections.
    bool RHI_VendorTechnology::Denoise_Shadows(const DenoiseRequest& request)
    {
        using namespace Renderer;
        using Target = Renderer_RenderTarget;
        if (RayReconstruction_IsActive())
            return false;

        const bool is_local           = request.shadow_slot != 0;
        const uint32_t slice          = is_local ? request.shadow_slot - 1 : 0;
        RHI_Texture* tex_mv           = GetRenderTarget(Target::nrd_shadow_mv);
        RHI_Texture* tex_normal       = GetRenderTarget(Target::nrd_shadow_normal_roughness);
        RHI_Texture* tex_view_z       = GetRenderTarget(Target::nrd_shadow_viewz);
        RHI_Texture* tex_in           = GetRenderTarget(Target::nrd_in_penumbra);
        // SIGMA reads last frame's sun output during stabilization. All spatial-only
        // local light passes can reuse a separate scratch texture.
        RHI_Texture* tex_out          = GetRenderTarget(is_local ? Target::nrd_out_shadow_local : Target::nrd_out_shadow);
        RHI_Texture* tex_translucency = GetRenderTarget(Target::nrd_shadow_translucency);
        if (!request.input || !request.output || !request.shadow_history || !tex_mv || !tex_normal || !tex_view_z || !tex_in || !tex_out || !tex_translucency)
            return false;

        RHI_Shader* shader_pack   = GetShader(Renderer_Shader::nrd_pack_shadows_c);
        RHI_Shader* shader_unpack = GetShader(Renderer_Shader::nrd_unpack_shadows_c);
        if (!shader_pack || !shader_unpack || !shader_pack->IsCompiled() || !shader_unpack->IsCompiled())
            return false;

        // Keep the pack and unpack stages inside the denoiser time block.
        {
            RenderPass pass(is_local ? "nrd_pack_shadows_local" : "nrd_pack_shadows", shader_pack, false);
            pass.CommonTextures();
            pass.Set(pass_nrd_shadows::tan_light_angular_radius, request.tan_light_angular_radius);
            pass.Set(pass_nrd_shadows::local_slice, slice);
            pass.Set(pass_nrd_shadows::is_local, is_local);
            pass.Set(pass_nrd_shadows::light_index, request.light_index);
            pass.Bind(Renderer_BindingsSrv::tex, request.input);
            if (request.shadows_local)
            {
                pass.Bind(Renderer_BindingsSrv::rt_shadows_local, request.shadows_local);
            }
            pass.Bind(Renderer_BindingsUav::tex, tex_mv);
            pass.Bind(Renderer_BindingsUav::tex2, tex_normal);
            pass.Bind(Renderer_BindingsUav::tex3, tex_view_z);
            pass.Bind(Renderer_BindingsUav::tex4, tex_in);
            pass.Bind(Renderer_BindingsUav::tex5, tex_translucency);
            pass.Dispatch(request.input, GetResolutionScale());
        }

        if (!NRD_Dispatch(Denoise_Signal::Shadows, tex_mv, tex_normal, tex_view_z, tex_in, tex_out, &request.light_direction, request.shadow_slot, 0, nullptr, nullptr, false, tex_translucency))
            return false;

        // A zero depth rejects every history sample after a cut, resize or skipped resolve.
        if (!is_local && !request.shadow_history_valid)
        {
            RHI_CommandList::ClearTexture(request.shadow_history, Color::standard_transparent);
        }

        RenderPass pass(is_local ? "nrd_unpack_shadows_local" : "nrd_unpack_shadows", shader_unpack, false);
        pass.CommonTextures();
        pass.Set(pass_nrd_shadows::local_slice, slice);
        pass.Set(pass_nrd_shadows::is_local, is_local);
        pass.Bind(Renderer_BindingsSrv::tex2, request.shadow_history);
        pass.Bind(Renderer_BindingsSrv::tex, tex_out);
        pass.Bind(Renderer_BindingsUav::tex, request.output);
        if (request.shadows_local)
        {
            pass.Bind(Renderer_BindingsUav::rt_shadows_local, request.shadows_local);
        }
        pass.Dispatch(request.output, GetResolutionScale());
        return pass.Ready();
    }

    // NRD only, FidelityFX is integrated for reflections.
    bool RHI_VendorTechnology::Denoise_Gi(const DenoiseRequest& request)
    {
        using namespace Renderer;
        using Target = Renderer_RenderTarget;
        RHI_Texture* tex_mv     = GetRenderTarget(Target::nrd_in_mv);
        RHI_Texture* tex_normal = GetRenderTarget(Target::nrd_in_normal_roughness);
        RHI_Texture* tex_view_z = GetRenderTarget(Target::nrd_in_viewz);
        RHI_Texture* tex_in     = GetRenderTarget(Target::nrd_in_diff_radiance);
        RHI_Texture* tex_out    = GetRenderTarget(Target::nrd_out_diff_radiance);
        if (!request.input || !request.output || !tex_mv || !tex_normal || !tex_view_z || !tex_in || !tex_out)
            return false;

        const uint32_t min_dimension = 64;
        if (request.input->GetWidth() < min_dimension || request.input->GetHeight() < min_dimension)
            return false;

        RHI_Shader* shader_pack   = GetShader(Renderer_Shader::restir_pt_nrd_pack_c);
        RHI_Shader* shader_unpack = GetShader(Renderer_Shader::restir_pt_nrd_unpack_c);
        if (!shader_pack || !shader_unpack || !shader_pack->IsCompiled() || !shader_unpack->IsCompiled())
            return false;

        RenderPass pass("restir_pt_denoise");

        RHI_CommandList::BeginMarker("nrd_pack");
        {
            pass.CommonTextures();
            pass.Shader(shader_pack, "restir_pt_nrd_pack");
            pass.Bind(Renderer_BindingsSrv::tex2, Target::restir_specular_output);
            pass.Bind("restir_specular_input", Target::restir_specular_nrd_in);
            pass.Bind(Renderer_BindingsSrv::tex, request.input);
            pass.Bind(Renderer_BindingsUav::tex, tex_mv);
            pass.Bind(Renderer_BindingsUav::tex2, tex_normal);
            pass.Bind(Renderer_BindingsUav::tex3, tex_view_z);
            pass.Bind(Renderer_BindingsUav::tex4, tex_in);
            pass.Dispatch(request.input);
        }
        RHI_CommandList::EndMarker();

        RHI_CommandList::BeginMarker("nrd_dispatch");
        const bool denoised = NRD_Dispatch(Denoise_Signal::Gi, tex_mv, tex_normal, tex_view_z, tex_in, tex_out, nullptr, 0, 0,
            GetRenderTarget(Target::restir_specular_nrd_in), GetRenderTarget(Target::restir_specular_nrd_out));
        RHI_CommandList::EndMarker();
        if (!denoised)
            return false;

        RHI_CommandList::BeginMarker("nrd_unpack");
        {
            pass.Shader(shader_unpack, "restir_pt_nrd_unpack");
            pass.Bind(Renderer_BindingsSrv::tex4, Target::restir_specular_nrd_out);
            pass.Bind(Renderer_BindingsSrv::tex, tex_out);
            pass.Bind(Renderer_BindingsUav::tex, request.output);
            pass.Dispatch(request.output);
        }
        RHI_CommandList::EndMarker();
        return true;
    }

    bool RHI_VendorTechnology::Denoise_IsSupported(Denoise_Signal signal)
    {
        return nrd_supported || signal == Denoise_Signal::Reflections;
    }

    bool RHI_VendorTechnology::Denoise(const DenoiseRequest& request)
    {
        switch (request.signal)
        {
            case Denoise_Signal::Reflections: return Denoise_Reflections(request);
            case Denoise_Signal::Shadows:     return Denoise_Shadows(request);
            case Denoise_Signal::Gi:          return Denoise_Gi(request);
            case Denoise_Signal::Reference:
                return NRD_Dispatch(Denoise_Signal::Reference, request.motion, request.normal_roughness, request.view_z, request.input, request.output,
                    nullptr, 0, 0, request.specular_input, request.specular_output, false, nullptr, request.samples);
        }
        return false;
    }
}
