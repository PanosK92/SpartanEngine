/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===============
#include "../math/vector2.h"
#include "../math/vector3.h"
#include "definitions.h"
//==========================

struct FrameBufferData;

namespace spartan
{
    using Cb_Frame = FrameBufferData;

    // easy nrd entry points, each maps to a tuned denoiser
    enum class Nrd_Preset : uint32_t
    {
        Gi,          // reblur diffuse, restir gi
        Reflections, // reblur specular, rt reflections
        Reference,   // spatial reblur of accumulated reference radiance
        Shadows      // sigma, directional rt shadows
    };

    // the vendor sdk glue, xess/dlss upscaling, nrd denoising and the rest, kept behind one facade
    class RHI_VendorTechnology
    {
    public:
        static void Initialize();
        static void Shutdown();
        static void Tick(Cb_Frame* cb_frame, const math::Vector2& resolution_render, const math::Vector2& resolution_output, const float resolution_scale);
        static void ResetHistory();

        // FSR SDK selects FSR 4 on supported hardware and FSR 3.1 otherwise.
        static bool FSR_IsAvailable();
        static void FSR_Shutdown();
        static void FSR_ResetHistory();
        static void FSR_GenerateJitterSample(float* x, float* y);
        static bool FSR_Dispatch(RHI_Texture* color, RHI_Texture* depth, RHI_Texture* velocity,
                                 RHI_Texture* output, RHI_Texture* reactive);

        // xess
        // smallest resolution scale the upscaler accepts for this render and output size, 0 when it is not known yet
        static float XeSS_GetResolutionScaleMin(const math::Vector2& resolution_render, const math::Vector2& resolution_output);
        static void XeSS_GenerateJitterSample(float* x, float* y);
        static bool XeSS_Dispatch(
            RHI_Texture* tex_color,
            RHI_Texture* tex_depth,
            RHI_Texture* tex_velocity,
            RHI_Texture* tex_output,
            RHI_Texture* tex_reactive
        );

        // ngx project id, guid format required by nvidia, must match vulkan discovery
        static constexpr const char* dlss_project_id     = "6f8a2c1e-9d34-4b71-a5e8-2c7f91d0b463";
        static constexpr const char* dlss_engine_version = "1.0";

        // dlss
        // false while the sdk is still initializing in the background, callers fall back instead of waiting
        static bool DLSS_IsReady();
        static float DLSS_GetResolutionScaleMin(const math::Vector2& resolution_render, const math::Vector2& resolution_output);
        static bool DLSS_SanitizeRenderResolution(uint32_t& width, uint32_t& height, uint32_t output_width, uint32_t output_height);
        static void DLSS_GenerateJitterSample(float* x, float* y);
        static bool DLSS_Dispatch(
            RHI_Texture* tex_color,
            RHI_Texture* tex_depth,
            RHI_Texture* tex_velocity,
            RHI_Texture* tex_output,
            RHI_Texture* tex_bias = nullptr
        );

#if defined(API_GRAPHICS_METAL)
        static bool MetalFx_CanDenoise();
        static bool MetalFx_Denoise(const Cb_Frame& frame, RHI_Texture* color, RHI_Texture* depth, RHI_Texture* motion,
                                    RHI_Texture* output, RHI_Texture* diffuse, RHI_Texture* specular, RHI_Texture* normal,
                                    RHI_Texture* roughness, RHI_Texture* hit_distance);
#endif
        // metalfx, false when it could not run, the caller falls back to taau
        static float MetalFx_GetResolutionScaleMin(const math::Vector2& resolution_render, const math::Vector2& resolution_output);
        static bool MetalFx_Dispatch(
            RHI_Texture* tex_color,
            RHI_Texture* tex_depth,
            RHI_Texture* tex_velocity,
            RHI_Texture* tex_output
        );

        // Release ReSTIR's denoiser after the queues using its history have finished.
        static void NRD_ReleaseGi();

        // nrd, guides + signal in/out, light_direction only for shadows
        // shadow_denoiser_index 0 is the sun, 1-4 are local sigma instances
        // checkerboard means the reflections signal holds one pixel of each horizontal pair, packed into the left half
        // tex_translucency is the sigma translucency input, required by the shadows preset
        static bool NRD_Dispatch(
            Nrd_Preset preset,
            RHI_Texture* tex_mv,
            RHI_Texture* tex_normal_roughness,
            RHI_Texture* tex_view_z,
            RHI_Texture* tex_signal_in,
            RHI_Texture* tex_signal_out,
            const math::Vector3* light_direction = nullptr,
            uint32_t shadow_denoiser_index = 0,
            uint32_t eye = 0,
            RHI_Texture* tex_specular_in = nullptr,
            RHI_Texture* tex_specular_out = nullptr,
            bool checkerboard = false,
            RHI_Texture* tex_translucency = nullptr,
            uint32_t reference_samples = 1
        );
    };
}
