/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===============
#include <future>
#include "../math/vector2.h"
#include "../math/vector3.h"
#include "definitions.h"
//==========================

struct FrameBufferData;

namespace spartan
{
    using Cb_Frame = FrameBufferData;
    enum class Renderer_AntiAliasing_Upsampling : uint32_t;
    enum class Renderer_Shader : uint8_t;

    // What a caller wants denoised. The implementation is chosen behind RHI_VendorTechnology::Denoise.
    enum class Denoise_Signal : uint32_t
    {
        Gi,          // restir diffuse and specular
        Reflections, // ray traced reflections
        Reference,   // accumulated reference path tracing
        Shadows      // ray traced sun and local shadows
    };

    // the vendor sdk glue, xess/dlss upscaling, nrd denoising and the rest, kept behind one facade
    class RHI_VendorTechnology
    {
    public:
        static void Initialize();
        static std::future<void> BeginSwapChainCreation(RHI_Present_Mode present, uint32_t buffer_count);
        static void Shutdown();
        static void Tick(Cb_Frame* cb_frame, const math::Vector2& resolution_render, const math::Vector2& resolution_output, const float resolution_scale);
        static void ResetHistory();

        // Unsupported selections fall back to TAAU. A temporary failure keeps the user's selection.
        enum class UpscaleResult { Success, Retry, Unavailable };
        static Renderer_AntiAliasing_Upsampling DefaultUpscaler();
        static Renderer_AntiAliasing_Upsampling ResolveUpscaler(Renderer_AntiAliasing_Upsampling requested);
        static bool IsUpscalerSelectable(Renderer_AntiAliasing_Upsampling method);
        static bool IsVendorUpscaler(Renderer_AntiAliasing_Upsampling method);
        static Renderer_AntiAliasing_Upsampling UpscalerForFrame(Renderer_AntiAliasing_Upsampling method, bool stereo);
        static float Upscaler_GetResolutionScaleMin(Renderer_AntiAliasing_Upsampling method, const math::Vector2& render, const math::Vector2& output);
        static bool Upscaler_GenerateJitterSample(Renderer_AntiAliasing_Upsampling method, math::Vector2& jitter);
        static UpscaleResult Upscaler_Dispatch(Renderer_AntiAliasing_Upsampling method, RHI_Texture* color, RHI_Texture* depth,
                                               RHI_Texture* velocity, RHI_Texture* output, RHI_Texture* reactive);

        // The backend supplies its kernels to the regular shader cache and hot reload path.
        struct ReflectionShader
        {
            Renderer_Shader slot;
            const char* file;
            const char* define = nullptr;
        };
        static std::array<ReflectionShader, 6> Reflections_GetShaders();

        // Trace and shade must use the same layout through the end of the frame.
        enum class ReflectionDenoiser { Off, Nrd, FidelityFx };
        struct ReflectionHistory;
        struct ReflectionFilter
        {
            RHI_Texture* input           = nullptr;
            ReflectionDenoiser denoiser  = ReflectionDenoiser::Off;
            bool checkerboard            = false;
            bool history_valid           = false;
            std::shared_ptr<ReflectionHistory> history;
        };
        static void Reflections_Prepare(ReflectionFilter& filter, RHI_Texture* output, bool checkerboard, bool half_resolution);

        // Fill in the common fields and the ones of the signal, the rest is ignored.
        struct DenoiseRequest
        {
            Denoise_Signal signal = Denoise_Signal::Gi;
            RHI_Texture* input    = nullptr;
            RHI_Texture* output   = nullptr; // may be the input

            // reflections, the input is the one Reflections_Prepare selected
            ReflectionFilter* reflections = nullptr;
            uint32_t eye_layer            = rhi_all_mips;

            // shadows
            RHI_Texture* shadows_local     = nullptr;
            RHI_Texture* shadow_history    = nullptr;
            bool shadow_history_valid      = false;
            uint32_t shadow_slot           = 0; // 0 is the sun, 1-4 are local lights
            uint32_t light_index           = 0;
            float tan_light_angular_radius = 0.0f;
            math::Vector3 light_direction  = math::Vector3::Zero;

            // reference
            RHI_Texture* motion           = nullptr;
            RHI_Texture* normal_roughness = nullptr;
            RHI_Texture* view_z           = nullptr;
            RHI_Texture* specular_input   = nullptr;
            RHI_Texture* specular_output  = nullptr;
            uint32_t samples              = 1;
        };

        // The only denoising entry point. Picks the implementation from the user's selection and
        // the platform. False means the output was not denoised and the caller should fall back.
        static bool Denoise(const DenoiseRequest& request);

        // False when no real filter exists for the signal, so guides are not worth rendering.
        static bool Denoise_IsSupported(Denoise_Signal signal);

        // DLSS Ray Reconstruction denoises and upscales in one pass. While it is active, shadows
        // reach it noisy, reflections only where they hold still on screen, NRD cleans the rest. Needs the DLSS upscaler, D3D12 and ray traced reflections or shadows, ReSTIR keeps NRD.
        static bool RayReconstruction_IsSupported();
        static bool RayReconstruction_IsActive();
        static bool RayReconstruction_PrepareGuides();
        static bool RayReconstruction_Dispatch(RHI_Texture* color, RHI_Texture* depth, RHI_Texture* velocity, RHI_Texture* output);

        // Release ReSTIR's denoiser after the queues using its history have finished.
        static void Denoise_ReleaseGi();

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

        // metalfx, false when it could not run, the caller falls back to taau
        static float MetalFx_GetResolutionScaleMin(const math::Vector2& resolution_render, const math::Vector2& resolution_output);
        static bool MetalFx_Dispatch(
            RHI_Texture* tex_color,
            RHI_Texture* tex_depth,
            RHI_Texture* tex_velocity,
            RHI_Texture* tex_output
        );

    private:
        // Decided once per frame in Tick, tracing and upscaling must agree on who denoises.
        static bool RayReconstruction_IsWanted();
        static void RayReconstruction_ReleaseGuides();
        struct RayReconstructionGuides
        {
            std::shared_ptr<RHI_Texture> diffuse_albedo;
            std::shared_ptr<RHI_Texture> specular_albedo;
            std::shared_ptr<RHI_Texture> normal_roughness;
            std::shared_ptr<RHI_Texture> reflection_velocity;
        };
        static RayReconstructionGuides m_ray_reconstruction_guides;

        static bool Denoise_Gi(const DenoiseRequest& request);
        static bool Denoise_Shadows(const DenoiseRequest& request);
        static bool Denoise_Reflections(const DenoiseRequest& request);
        static bool Denoise_ReflectionsNrd(ReflectionFilter& filter, RHI_Texture* reflections, uint32_t eye_layer);
        static bool Denoise_ReflectionsFidelityFx(ReflectionFilter& filter, RHI_Texture* reflections, uint32_t eye_layer);

        // nrd, guides + signal in/out, light_direction only for shadows
        // shadow_denoiser_index 0 is the sun, 1-4 are local sigma instances
        // checkerboard means the reflections signal holds one pixel of each horizontal pair, packed into the left half
        // tex_translucency is the sigma translucency input, required by the shadows preset
        static bool NRD_Dispatch(
            Denoise_Signal preset,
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
