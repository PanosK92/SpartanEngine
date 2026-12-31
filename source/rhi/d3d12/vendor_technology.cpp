/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================================
#include "pch.h"
SP_WARNINGS_OFF
#ifdef _WIN32
#include <xess/xess_d3d12.h>
#define NRD_STATIC_LIBRARY
#include "NRD.h"
#include "NRI.h"
#include "Extensions/NRIHelper.h"
#include "Extensions/NRIWrapperD3D12.h"
#include "NRDIntegration.hpp"
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers.h"
#include "nvsdk_ngx_helpers_dlssd_d3d.h"
// amd's loader checks PLATFORM_WINDOWS rather than the compiler's _WIN32
#define PLATFORM_WINDOWS
#include <api/include/ffx_api_loader.h>
#undef PLATFORM_WINDOWS
#include <upscalers/include/ffx_upscale.h>
#include <api/include/dx12/ffx_api_dx12.h>
#endif
SP_WARNINGS_ON
#include "../vendor_technology.h"
#include "../implementation.h"
#include "../command_list.h"
#include "../device.h"
#include "../queue.h"
#include "../texture.h"
#include "../nrd_integration.h"
#include "../xess.h"
#include "internal.h"
#include "../../core/thread_pool.h"
#include <future>
#include "../../rendering/renderer.h"
#include "../../rendering/renderer_internal.h"
#include "../../rendering/resources/buffers.h"
#include "../../world/world.h"
#include "../../world/components/camera.h"
#include <cmath>
#include <filesystem>
//============================================

//= NAMESPACES ===============
using namespace spartan::math;
using namespace std;
//============================

namespace spartan
{
    #ifdef _WIN32
    namespace common
    {
        uint32_t resolution_render_width      = 0; // scaled (render * scale), used for per-frame dispatch
        uint32_t resolution_render_height     = 0;
        uint32_t resolution_render_max_width  = 0; // unscaled base render resolution
        uint32_t resolution_render_max_height = 0;
        uint32_t resolution_output_width      = 0;
        uint32_t resolution_output_height     = 0;
        bool reset_history                    = false;
        float resolution_scale                = 1.0f;
        Cb_Frame* cb_frame                    = nullptr;

        constexpr uint32_t halton_sample_limit = 96;

        uint32_t get_upscaler_sample_count()
        {
            float render_w = static_cast<float>((std::max)(1u, resolution_render_width));
            float scale    = static_cast<float>(resolution_output_width) / render_w;
            float raw      = 8.0f * scale * scale;
            uint32_t count = static_cast<uint32_t>(std::ceil(raw));
            count          = (std::max)(1u, count);
            return (std::min)(count, halton_sample_limit);
        }

        void write_projection_jitter(float pixel_x, float pixel_y, float* x, float* y)
        {
            *x =  2.0f * pixel_x / static_cast<float>((std::max)(1u, resolution_render_width));
            *y = -2.0f * pixel_y / static_cast<float>((std::max)(1u, resolution_render_height));
        }

        // smallest scale whose truncated render size (Renderer::GetScaledDimension) still reaches min_width x min_height
        float get_resolution_scale_min(uint32_t min_width, uint32_t min_height, uint32_t render_width, uint32_t render_height)
        {
            if (render_width == 0 || render_height == 0)
            {
                return 0.0f;
            }

            const float scale_x = (static_cast<float>(min_width) + 0.5f) / static_cast<float>(render_width);
            const float scale_y = (static_cast<float>(min_height) + 0.5f) / static_cast<float>(render_height);
            return (std::max)(scale_x, scale_y);
        }
    }

    namespace intel
    {
        xess_context_handle_t context              = nullptr;
        xess_d3d12_init_params_t params_init       = {};
        xess_d3d12_execute_params_t params_execute = {};
        Vector2 jitter                             = Vector2::Zero;
        const float responsive_mask_value_max      = 1.0f;
        const float exposure_scale                 = 1.0f;
        xess_quality_settings_t quality            = XESS_QUALITY_SETTING_BALANCED;

        bool create_failed = false;

        void context_destroy()
        {
            if (context)
            {
                xessDestroyContext(context);
                context = nullptr;
            }
            input_range = {};
        }

        void context_create()
        {
            if (!RHI_Device::Caps().xess || create_failed)
            {
                return;
            }

            context_destroy();

            // real support probe, context creation fails on drivers or hardware that can not run xess,
            // bail gracefully instead of asserting so the renderer falls back to another upscaler
            if (xessD3D12CreateContext(RHI_Context::device, &context) != xess_result_t::XESS_RESULT_SUCCESS)
            {
                SP_LOG_WARNING("XeSS context creation failed, disabling XeSS");
                context       = nullptr;
                create_failed = true;
                return;
            }

            const auto& range = query_input_range(context, common::resolution_render_max_width, common::resolution_render_max_height,
                                                 common::resolution_output_width, common::resolution_output_height);
            intel::quality = range.quality;

            intel::params_init                      = {};
            intel::params_init.outputResolution.x   = common::resolution_output_width;
            intel::params_init.outputResolution.y   = common::resolution_output_height;
            intel::params_init.qualitySetting       = intel::quality;
            // xess computes its own exposure, feeding it the tonemapper's value would lag its training assumptions
            intel::params_init.initFlags            = XESS_INIT_FLAG_USE_NDC_VELOCITY | XESS_INIT_FLAG_INVERTED_DEPTH | XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE | XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;
            intel::params_init.creationNodeMask     = 0;
            intel::params_init.visibleNodeMask      = 0;
            intel::params_init.pTempBufferHeap      = nullptr;
            intel::params_init.bufferHeapOffset     = 0;
            intel::params_init.pTempTextureHeap     = nullptr;
            intel::params_init.textureHeapOffset    = 0;
            // keep xess off the engine pipeline library, its cold load names spam the debug layer
            intel::params_init.pPipelineLibrary     = nullptr;

            // xess manages its own shader-visible descriptor heap internally when none is supplied at execute time,
            // so no engine heap needs to be handed over here, this keeps the bindless heap free of xess descriptors
            if (xessD3D12Init(intel::context, &intel::params_init) != xess_result_t::XESS_RESULT_SUCCESS)
            {
                SP_LOG_WARNING("XeSS initialization failed, disabling XeSS");
                context_destroy();
                create_failed = true;
                return;
            }

            if (xessSetVelocityScale(intel::context, -1.0f, -1.0f) != xess_result_t::XESS_RESULT_SUCCESS)
            {
                SP_LOG_WARNING("XeSS velocity scale configuration failed");
            }

            if (xessSetMaxResponsiveMaskValue(intel::context, intel::responsive_mask_value_max) != xess_result_t::XESS_RESULT_SUCCESS)
            {
                SP_LOG_WARNING("XeSS responsive mask configuration failed");
            }
        }

        uint32_t get_sample_count()
        {
            uint32_t count = 0;

            switch (quality)
            {
            case XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS:
            case XESS_QUALITY_SETTING_ULTRA_QUALITY:    count = 48; break;
            case XESS_QUALITY_SETTING_QUALITY:          count = 48; break;
            case XESS_QUALITY_SETTING_BALANCED:         count = 64; break;
            case XESS_QUALITY_SETTING_PERFORMANCE:      count = 80; break;
            case XESS_QUALITY_SETTING_ULTRA_PERFORMANCE:count = 96; break;
            case XESS_QUALITY_SETTING_AA:               count = 32; break;
            }

            return count;
        }
    }

    namespace dlss
    {
        future<void> initialization;
        bool sdk_ready                        = false;
        bool create_failed                    = false;
        bool logged_size_reject               = false;
        bool logged_dispatch_error            = false;
        NVSDK_NGX_Parameter* parameters       = nullptr;
        NVSDK_NGX_Handle* handle              = nullptr;
        Vector2 jitter                        = Vector2::Zero;
        wstring data_path;
        wstring library_path;
        const wchar_t* dll_dir                = nullptr;
        NVSDK_NGX_PerfQuality_Value quality   = NVSDK_NGX_PerfQuality_Value_Balanced;

        // ray reconstruction replaces the super resolution feature while it is active
        NVSDK_NGX_Handle* rr_handle           = nullptr;
        bool rr_available                     = false;
        bool rr_active                        = false;
        bool rr_failed                        = false;

        void feature_destroy()
        {
            if (rr_handle)
            {
                NVSDK_NGX_D3D12_ReleaseFeature(rr_handle);
                rr_handle = nullptr;
            }
            if (handle)
            {
                NVSDK_NGX_D3D12_ReleaseFeature(handle);
                handle = nullptr;
            }
            create_failed         = false;
            logged_size_reject    = false;
            logged_dispatch_error = false;
        }

        void sdk_shutdown()
        {
            if (initialization.valid())
                initialization.get();
            feature_destroy();
            if (parameters)
            {
                NVSDK_NGX_D3D12_DestroyParameters(parameters);
                parameters = nullptr;
            }
            if (sdk_ready)
            {
                NVSDK_NGX_D3D12_Shutdown1(RHI_Context::device);
                sdk_ready = false;
            }
        }

        void sdk_init()
        {
            if (!RHI_Device::Caps().dlss || sdk_ready)
            {
                return;
            }

            data_path    = (filesystem::path(FileSystem::GetExecutableDirectory()) / "cache").wstring();
            library_path = (filesystem::path(FileSystem::GetExecutableDirectory()) / "third_party").wstring();
            dll_dir      = library_path.c_str();

            NVSDK_NGX_FeatureCommonInfo info = {};
            info.PathListInfo.Path           = &dll_dir;
            info.PathListInfo.Length         = 1;

            NVSDK_NGX_Result result = NVSDK_NGX_D3D12_Init_with_ProjectID(
                RHI_VendorTechnology::dlss_project_id,
                NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                RHI_VendorTechnology::dlss_engine_version,
                data_path.c_str(),
                RHI_Context::device,
                &info
            );
            if (NVSDK_NGX_FAILED(result))
            {
                SP_LOG_WARNING("DLSS ngx init failed: 0x%x", static_cast<unsigned int>(result));
                return;
            }

            result = NVSDK_NGX_D3D12_GetCapabilityParameters(&parameters);
            if (NVSDK_NGX_FAILED(result) || !parameters)
            {
                SP_LOG_WARNING("DLSS capability parameters failed: 0x%x", static_cast<unsigned int>(result));
                NVSDK_NGX_D3D12_Shutdown1(RHI_Context::device);
                parameters = nullptr;
                return;
            }

            sdk_ready = true;

            unsigned int available    = 0;
            unsigned int needs_driver = 0;
            int init_result           = 0;
            NVSDK_NGX_Parameter_GetUI(parameters, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
            NVSDK_NGX_Parameter_GetUI(parameters, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_driver);
            NVSDK_NGX_Parameter_GetI(parameters, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &init_result);
            if (!available)
            {
                SP_LOG_WARNING("DLSS super sampling unavailable, needs_driver=%u, init_result=0x%x", needs_driver, static_cast<unsigned int>(init_result));
            }

            unsigned int rr = 0;
            NVSDK_NGX_Parameter_GetUI(parameters, NVSDK_NGX_Parameter_SuperSamplingDenoising_Available, &rr);
            rr_available = rr != 0;
            if (!rr_available)
            {
                needs_driver = 0;
                init_result  = 0;
                NVSDK_NGX_Parameter_GetUI(parameters, NVSDK_NGX_Parameter_SuperSamplingDenoising_NeedsUpdatedDriver, &needs_driver);
                NVSDK_NGX_Parameter_GetI(parameters, NVSDK_NGX_Parameter_SuperSamplingDenoising_FeatureInitResult, &init_result);
                SP_LOG_INFO("DLSS ray reconstruction unavailable, needs_driver=%u, init_result=0x%x", needs_driver, static_cast<unsigned int>(init_result));
            }
        }

        void set_dlss4_presets()
        {
            const unsigned int preset_quality = static_cast<unsigned int>(NVSDK_NGX_DLSS_Hint_Render_Preset_K);
            const unsigned int preset_perf    = static_cast<unsigned int>(NVSDK_NGX_DLSS_Hint_Render_Preset_M);
            const unsigned int preset_ultra   = static_cast<unsigned int>(NVSDK_NGX_DLSS_Hint_Render_Preset_L);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,             preset_quality);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,          preset_quality);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,         preset_quality);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,     preset_quality);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,      preset_perf);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, preset_ultra);
        }

        // ngx reports the render subrect range each quality mode accepts, the feature is created with the full render
        // size and every frame's subrect (render * resolution scale) has to stay inside the range of its mode
        struct mode_range_t
        {
            NVSDK_NGX_PerfQuality_Value quality = NVSDK_NGX_PerfQuality_Value_Balanced;
            bool valid                          = false;
            unsigned int optimal_width          = 0;
            unsigned int min_width              = 0;
            unsigned int min_height             = 0;
            unsigned int max_width              = 0;
            unsigned int max_height             = 0;
        };

        const NVSDK_NGX_PerfQuality_Value modes[] =
        {
            NVSDK_NGX_PerfQuality_Value_UltraPerformance,
            NVSDK_NGX_PerfQuality_Value_MaxPerf,
            NVSDK_NGX_PerfQuality_Value_Balanced,
            NVSDK_NGX_PerfQuality_Value_MaxQuality,
            NVSDK_NGX_PerfQuality_Value_UltraQuality,
            NVSDK_NGX_PerfQuality_Value_DLAA
        };
        constexpr uint32_t mode_count = static_cast<uint32_t>(size(modes));
        mode_range_t mode_ranges[mode_count];
        uint32_t mode_ranges_output_width  = 0;
        uint32_t mode_ranges_output_height = 0;
        mode_range_t feature_mode;
        uint32_t feature_in_width  = 0;
        uint32_t feature_in_height = 0;

        void query_mode_ranges(uint32_t output_width, uint32_t output_height)
        {
            if (sdk_ready && parameters && mode_ranges_output_width == output_width && mode_ranges_output_height == output_height)
            {
                return;
            }

            for (mode_range_t& range : mode_ranges)
            {
                range = {};
            }
            mode_ranges_output_width  = 0;
            mode_ranges_output_height = 0;
            if (!sdk_ready || !parameters || output_width == 0 || output_height == 0)
            {
                return;
            }
            mode_ranges_output_width  = output_width;
            mode_ranges_output_height = output_height;

            set_dlss4_presets();
            for (uint32_t i = 0; i < mode_count; i++)
            {
                mode_range_t& range         = mode_ranges[i];
                range.quality               = modes[i];
                unsigned int optimal_height = 0;
                float sharpness             = 0.0f;
                NVSDK_NGX_Result result = NGX_DLSS_GET_OPTIMAL_SETTINGS(
                    parameters,
                    output_width,
                    output_height,
                    modes[i],
                    &range.optimal_width, &optimal_height,
                    &range.max_width, &range.max_height,
                    &range.min_width, &range.min_height,
                    &sharpness
                );
                range.valid = NVSDK_NGX_SUCCEED(result) && range.optimal_width != 0 && range.max_width != 0;
                if (range.valid)
                {
                    SP_LOG_INFO(
                        "DLSS quality %d for output %ux%u: optimal %u, render subrect range [%u,%u]x[%u,%u]",
                        static_cast<int>(modes[i]),
                        output_width,
                        output_height,
                        range.optimal_width,
                        range.min_width,
                        range.max_width,
                        range.min_height,
                        range.max_height
                    );
                }
            }
        }

        bool mode_accepts(const mode_range_t& range, uint32_t width, uint32_t height)
        {
            return range.valid && width >= range.min_width && height >= range.min_height && width <= range.max_width && height <= range.max_height;
        }

        // the mode whose optimal size is closest to the subrect, among the modes that take both the full render size
        // the feature is created with and the subrect
        const mode_range_t* select_mode(uint32_t render_width, uint32_t render_height, uint32_t subrect_width, uint32_t subrect_height)
        {
            const mode_range_t* selected = nullptr;
            uint32_t selected_distance   = numeric_limits<uint32_t>::max();
            for (const mode_range_t& range : mode_ranges)
            {
                if (!mode_accepts(range, render_width, render_height) || !mode_accepts(range, subrect_width, subrect_height))
                {
                    continue;
                }

                const uint32_t distance = range.optimal_width > subrect_width ? range.optimal_width - subrect_width : subrect_width - range.optimal_width;
                if (distance < selected_distance)
                {
                    selected          = &range;
                    selected_distance = distance;
                }
            }

            return selected;
        }

        float get_resolution_scale_min(uint32_t render_width, uint32_t render_height, uint32_t output_width, uint32_t output_height)
        {
            query_mode_ranges(output_width, output_height);

            // Fixed-input NGX features are created at the active subrect.
            // A full-size allocation may only be legal in the DLAA mode.
            const float scale = cvar_resolution_scale.GetValue();
            const uint32_t width = Renderer::GetScaledDimension(render_width, scale);
            const uint32_t height = Renderer::GetScaledDimension(render_height, scale);
            float scale_min = numeric_limits<float>::max();
            for (const mode_range_t& range : mode_ranges)
            {
                if (!cvar_dynamic_resolution.GetValueAs<bool>() && mode_accepts(range, width, height))
                    return 0.0f;

                if (mode_accepts(range, render_width, render_height))
                {
                    scale_min = (std::min)(scale_min, common::get_resolution_scale_min(range.min_width, range.min_height, render_width, render_height));
                }
            }

            return scale_min == numeric_limits<float>::max() ? 0.0f : scale_min;
        }

        // snaps a requested render resolution into the nearest ngx-accepted mode range for this output
        bool sanitize_render_resolution(uint32_t& width, uint32_t& height, uint32_t output_width, uint32_t output_height)
        {
            query_mode_ranges(output_width, output_height);

            bool any_valid = false;
            for (const mode_range_t& range : mode_ranges)
            {
                if (!range.valid)
                {
                    continue;
                }
                any_valid = true;
                if (mode_accepts(range, width, height))
                {
                    return true;
                }
            }
            if (!any_valid)
            {
                return false;
            }

            auto align_even_in_range = [](uint32_t value, uint32_t min_v, uint32_t max_v) -> uint32_t
            {
                if ((value & 1u) == 0u)
                {
                    return value;
                }
                if (value + 1u <= max_v)
                {
                    return value + 1u;
                }
                if (value > min_v)
                {
                    return value - 1u;
                }
                return value;
            };

            uint32_t best_w    = width;
            uint32_t best_h    = height;
            uint64_t best_dist = numeric_limits<uint64_t>::max();
            for (const mode_range_t& range : mode_ranges)
            {
                if (!range.valid)
                {
                    continue;
                }

                uint32_t cand_w = (std::clamp)(width,  range.min_width,  range.max_width);
                uint32_t cand_h = (std::clamp)(height, range.min_height, range.max_height);
                cand_w = align_even_in_range(cand_w, range.min_width,  range.max_width);
                cand_h = align_even_in_range(cand_h, range.min_height, range.max_height);

                const uint64_t dx   = cand_w > width  ? cand_w - width  : width  - cand_w;
                const uint64_t dy   = cand_h > height ? cand_h - height : height - cand_h;
                const uint64_t dist = dx + dy;
                if (dist < best_dist)
                {
                    best_dist = dist;
                    best_w    = cand_w;
                    best_h    = cand_h;
                }
            }

            width  = best_w;
            height = best_h;
            return true;
        }

        void feature_create(ID3D12GraphicsCommandList* cmd_list)
        {
            if (!sdk_ready || handle || create_failed || !cmd_list || common::resolution_render_max_width == 0)
            {
                return;
            }

            const bool dynamic_res = cvar_dynamic_resolution.GetValue();
            const uint32_t in_w = dynamic_res ? common::resolution_render_max_width  : common::resolution_render_width;
            const uint32_t in_h = dynamic_res ? common::resolution_render_max_height : common::resolution_render_height;
            query_mode_ranges(common::resolution_output_width, common::resolution_output_height);
            const mode_range_t* mode = select_mode(in_w, in_h, common::resolution_render_width, common::resolution_render_height);
            if (!mode)
            {
                if (!logged_size_reject)
                {
                    SP_LOG_WARNING(
                        "DLSS has no quality mode for render %ux%u with subrect %ux%u and output %ux%u",
                        in_w,
                        in_h,
                        common::resolution_render_width,
                        common::resolution_render_height,
                        common::resolution_output_width,
                        common::resolution_output_height
                    );
                    logged_size_reject = true;
                }
                return;
            }
            feature_mode      = *mode;
            quality           = mode->quality;
            feature_in_width  = in_w;
            feature_in_height = in_h;

            SP_LOG_INFO(
                "DLSS feature %ux%u -> %ux%u, quality %d, subrect %ux%u",
                in_w,
                in_h,
                common::resolution_output_width,
                common::resolution_output_height,
                static_cast<int>(quality),
                common::resolution_render_width,
                common::resolution_render_height
            );

            NVSDK_NGX_DLSS_Create_Params create = {};
            create.Feature.InWidth            = in_w;
            create.Feature.InHeight           = in_h;
            create.Feature.InTargetWidth      = common::resolution_output_width;
            create.Feature.InTargetHeight     = common::resolution_output_height;
            create.Feature.InPerfQualityValue = quality;
            create.InFeatureCreateFlags       = NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
                                                NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                                NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
                                                NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
            create.InEnableOutputSubrects     = false;

            NVSDK_NGX_Result result = NGX_D3D12_CREATE_DLSS_EXT(cmd_list, 1, 1, &handle, parameters, &create);
            if (NVSDK_NGX_FAILED(result))
            {
                SP_LOG_WARNING("DLSS feature creation failed: 0x%x", static_cast<unsigned int>(result));
                handle        = nullptr;
                create_failed = true;
            }
        }

        void rr_create(ID3D12GraphicsCommandList* cmd_list)
        {
            if (!sdk_ready || rr_handle || rr_failed || !cmd_list || common::resolution_render_max_width == 0)
            {
                return;
            }

            const bool dynamic_res = cvar_dynamic_resolution.GetValue();
            const uint32_t in_w    = dynamic_res ? common::resolution_render_max_width  : common::resolution_render_width;
            const uint32_t in_h    = dynamic_res ? common::resolution_render_max_height : common::resolution_render_height;

            // its quality modes accept their own render sizes
            mode_range_t selected;
            uint32_t selected_distance = numeric_limits<uint32_t>::max();
            for (const NVSDK_NGX_PerfQuality_Value mode : modes)
            {
                mode_range_t range;
                range.quality               = mode;
                unsigned int optimal_height = 0;
                float sharpness             = 0.0f;
                const NVSDK_NGX_Result result = NGX_DLSSD_GET_OPTIMAL_SETTINGS(
                    parameters,
                    common::resolution_output_width,
                    common::resolution_output_height,
                    mode,
                    &range.optimal_width, &optimal_height,
                    &range.max_width, &range.max_height,
                    &range.min_width, &range.min_height,
                    &sharpness
                );
                range.valid = NVSDK_NGX_SUCCEED(result) && range.optimal_width != 0 && range.max_width != 0;
                if (!mode_accepts(range, in_w, in_h) || !mode_accepts(range, common::resolution_render_width, common::resolution_render_height))
                {
                    continue;
                }

                const uint32_t width    = common::resolution_render_width;
                const uint32_t distance = range.optimal_width > width ? range.optimal_width - width : width - range.optimal_width;
                if (distance < selected_distance)
                {
                    selected          = range;
                    selected_distance = distance;
                }
            }
            if (!selected.valid)
            {
                SP_LOG_WARNING("DLSS ray reconstruction has no quality mode for render %ux%u and output %ux%u, using the regular denoisers",
                    in_w, in_h, common::resolution_output_width, common::resolution_output_height);
                rr_failed = true;
                return;
            }
            feature_mode      = selected;
            feature_in_width  = in_w;
            feature_in_height = in_h;

            // preset e, the default model leaves worm shaped noise in dim glossy reflections
            const char* preset_names[] =
            {
                NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_DLAA,
                NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Quality,
                NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Balanced,
                NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Performance,
                NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraPerformance
            };
            for (const char* preset_name : preset_names)
            {
                NVSDK_NGX_Parameter_SetUI(parameters, preset_name, NVSDK_NGX_RayReconstruction_Hint_Render_Preset_E);
            }

            NVSDK_NGX_DLSSD_Create_Params create = {};
            create.InDenoiseMode        = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
            create.InRoughnessMode      = NVSDK_NGX_DLSS_Roughness_Mode_Packed;
            create.InUseHWDepth         = NVSDK_NGX_DLSS_Depth_Type_HW;
            create.InWidth              = in_w;
            create.InHeight             = in_h;
            create.InTargetWidth        = common::resolution_output_width;
            create.InTargetHeight       = common::resolution_output_height;
            create.InPerfQualityValue   = selected.quality;
            create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
                                          NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                          NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
                                          NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;

            const NVSDK_NGX_Result result = NGX_D3D12_CREATE_DLSSD_EXT(cmd_list, 1, 1, &rr_handle, parameters, &create);
            if (NVSDK_NGX_FAILED(result))
            {
                SP_LOG_WARNING("DLSS ray reconstruction creation failed: 0x%x, using the regular denoisers", static_cast<unsigned int>(result));
                rr_handle = nullptr;
                rr_failed = true;
                return;
            }
            SP_LOG_INFO("DLSS ray reconstruction %ux%u -> %ux%u, quality %d", in_w, in_h,
                common::resolution_output_width, common::resolution_output_height, static_cast<int>(selected.quality));
        }
    }

    namespace nvidia
    {
        // gi is restir sized, reflections and shadows are render sized
        // every preset owns its own instance, CommandBufferD3D12Desc carries no queue type so nri derives it from the
        // command list it is handed, and an instance fed from two list types would see its internal textures left in
        // non pixel only by one dispatch and claimed as non pixel plus pixel by the next
        struct nrd_pool
        {
            nrd::Integration integration;
            bool initialized             = false;
            uint32_t width               = 0;
            uint32_t height              = 0;
            bool reset_history           = false;
            uint32_t last_frame_index    = UINT32_MAX;
            uint32_t last_settings_frame = UINT32_MAX;
            uint32_t rect_width_prev     = 0;
            uint32_t rect_height_prev    = 0;
            RHI_Queue_Type queue_type    = RHI_Queue_Type::Max;
            ID3D12CommandQueue* queue    = nullptr;
            nrd_common::view_history view_history;
        };

        nrd_pool pool_reference;
        nrd_pool pool_gi;
        nrd_pool pool_reflections;
        nrd_pool pool_reflections_right; // stereo, the right eye needs its own temporal history
        nrd_pool pool_shadows;

        nrd::Resource make_resource(RHI_Texture* texture, bool storage)
        {
            nrd::Resource resource = {};
            resource.d3d12.resource = static_cast<ID3D12Resource*>(texture->GetRhiResource());
            resource.d3d12.format   = static_cast<DXGIFormat>(d3d12_format[rhi_format_to_index(texture->GetFormat())]);
            // prebuilt NRI_D3D12.lib emits legacy ResourceBarrier; every resource enters and exits through COMMON
            // as required by the D3D12 enhanced <-> legacy barrier interop spec
            resource.state          = nri::AccessLayoutStage{ nri::AccessBits::NONE, nri::Layout::PRESENT, nri::StageBits::NONE };
            resource.userArg        = texture;
            return resource;
        }

        void pool_destroy(nrd_pool& pool)
        {
            if (pool.initialized)
            {
                pool.integration.Destroy();
                pool.initialized = false;
            }
            pool.width               = 0;
            pool.height              = 0;
            pool.last_frame_index    = UINT32_MAX;
            pool.last_settings_frame = UINT32_MAX;
            pool.rect_width_prev     = 0;
            pool.rect_height_prev    = 0;
            pool.view_history        = {};
        }

        void context_destroy()
        {
            pool_destroy(pool_reference);
            pool_destroy(pool_gi);
            pool_destroy(pool_reflections);
            pool_destroy(pool_reflections_right);
            pool_destroy(pool_shadows);
        }

        void request_history_reset()
        {
            pool_gi.reset_history                = true;
            pool_reflections.reset_history       = true;
            pool_reflections_right.reset_history = true;
            pool_shadows.reset_history           = true;
        }

        bool pool_create(nrd_pool& pool, uint32_t resource_width, uint32_t resource_height, Denoise_Signal preset, RHI_Queue_Type queue_type)
        {
            pool_destroy(pool);
            pool.queue_type = queue_type;

            pool.queue = static_cast<ID3D12CommandQueue*>(RHI_Device::GetQueueRhiResource(queue_type));
            if (!RHI_Context::device || !pool.queue || resource_width == 0 || resource_height == 0)
            {
                return false;
            }

            // the family has to describe the queue this preset is actually dispatched from, nri uses it for its own
            // idle waits and for turning access bits into legacy resource states
            nri::QueueFamilyD3D12Desc queue_family = {};
            queue_family.d3d12Queues = &pool.queue;
            queue_family.queueNum    = 1;
            const bool compute_list  = queue_type == RHI_Queue_Type::Compute && d3d12_caps::GetComputeQueueListType() == D3D12_COMMAND_LIST_TYPE_COMPUTE;
            queue_family.queueType   = compute_list ? nri::QueueType::COMPUTE : nri::QueueType::GRAPHICS;

            nri::DeviceCreationD3D12Desc device_desc = {};
            device_desc.d3d12Device                  = RHI_Context::device;
            device_desc.queueFamilies                = &queue_family;
            device_desc.queueFamilyNum               = 1;
            device_desc.disableD3D12EnhancedBarriers = false;

            nrd::DenoiserDesc denoisers[5];
            uint32_t denoiser_count = 1;
            denoisers[0]            = { nrd_common::id_gi, nrd::Denoiser::RELAX_DIFFUSE_SPECULAR };
            const char* pool_name   = "NRD_GI";
            if (preset == Denoise_Signal::Reflections)
            {
                denoisers[0] = { nrd_common::id_reflections, nrd::Denoiser::REBLUR_SPECULAR };
                pool_name    = "NRD_Reflections";
            }
            else if (preset == Denoise_Signal::Reference)
            {
                denoisers[0] = { nrd_common::id_gi, nrd::Denoiser::RELAX_DIFFUSE_SPECULAR };
                pool_name = "NRD_Reference";
            }
            else if (preset == Denoise_Signal::Shadows)
            {
                // translucency carries the colour of glass shadows, see nrd_pack_shadows.hlsl
                denoisers[0] = { nrd_common::id_shadows, nrd::Denoiser::SIGMA_SHADOW_TRANSLUCENCY };
                denoisers[1] = { nrd_common::id_shadows_local0, nrd::Denoiser::SIGMA_SHADOW_TRANSLUCENCY };
                denoisers[2] = { nrd_common::id_shadows_local0 + 1, nrd::Denoiser::SIGMA_SHADOW_TRANSLUCENCY };
                denoisers[3] = { nrd_common::id_shadows_local0 + 2, nrd::Denoiser::SIGMA_SHADOW_TRANSLUCENCY };
                denoisers[4] = { nrd_common::id_shadows_local0 + 3, nrd::Denoiser::SIGMA_SHADOW_TRANSLUCENCY };
                denoiser_count = 5;
                pool_name      = "NRD_Shadows";
            }

            nrd::InstanceCreationDesc instance_desc = {};
            instance_desc.denoisers                 = denoisers;
            instance_desc.denoisersNum              = denoiser_count;

            nrd::IntegrationCreationDesc integration_desc = {};
            strncpy_s(integration_desc.name, pool_name, _TRUNCATE);
            // NRD recycles descriptor pools and constants on NewFrame. Its ring must
            // last until RotateFrameBuffers has waited on the corresponding GPU fence.
            integration_desc.queuedFrameNum                       = renderer_draw_data_buffer_count;
            integration_desc.enableWholeLifetimeDescriptorCaching = false;
            integration_desc.autoWaitForIdle                      = true;
            integration_desc.resourceWidth                        = static_cast<uint16_t>(resource_width);
            integration_desc.resourceHeight                       = static_cast<uint16_t>(resource_height);

            if (pool.integration.RecreateD3D12(integration_desc, instance_desc, device_desc) != nrd::Result::SUCCESS)
            {
                SP_LOG_WARNING("NRD recreate failed");
                return false;
            }

            pool.width       = resource_width;
            pool.height      = resource_height;
            pool.initialized = true;
            return true;
        }

        nrd_pool& pool_for_preset(Denoise_Signal preset, uint32_t eye)
        {
            if (preset == Denoise_Signal::Gi)
            {
                return pool_gi;
            }

            if (preset == Denoise_Signal::Reflections)
            {
                return eye == 1 ? pool_reflections_right : pool_reflections;
            }

            return preset == Denoise_Signal::Reference ? pool_reference : pool_shadows;
        }
    }

    // fsr, the sdk loader picks fsr 4 on supported hardware and fsr 3.1 otherwise
    namespace amd
    {
        HMODULE module          = nullptr;
        ffxFunctions api        = {};
        ffxContext context      = nullptr;
        bool load_attempted     = false;
        bool reset_history      = true;
        bool failed             = false;
        uint32_t render_width   = 0;
        uint32_t render_height  = 0;
        uint32_t output_width   = 0;
        uint32_t output_height  = 0;
        uint32_t jitter_index   = 0;

        void context_destroy()
        {
            if (context)
            {
                RHI_Device::QueueWaitAll();
                api.DestroyContext(&context, nullptr);
                context = nullptr;
            }
            reset_history = true;
        }

        uint32_t to_ffx_format(RHI_Format format)
        {
            switch (format)
            {
                case RHI_Format::R8_Unorm:           return FFX_API_SURFACE_FORMAT_R8_UNORM;
                case RHI_Format::R16_Float:          return FFX_API_SURFACE_FORMAT_R16_FLOAT;
                case RHI_Format::R32_Float:
                case RHI_Format::D32_Float:          return FFX_API_SURFACE_FORMAT_R32_FLOAT;
                case RHI_Format::R16G16_Float:       return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
                case RHI_Format::R11G11B10_Float:    return FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT;
                case RHI_Format::R16G16B16A16_Float: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
                case RHI_Format::R8G8B8A8_Unorm:     return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
                default:                             return FFX_API_SURFACE_FORMAT_UNKNOWN;
            }
        }

        FfxApiResource to_ffx_resource(RHI_Texture* texture, bool output = false)
        {
            FfxApiResource result     = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(texture->GetRhiResource()), output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ);
            result.description.format = to_ffx_format(texture->GetFormat());
            return result;
        }

        bool load()
        {
            if (!load_attempted)
            {
                load_attempted = true;
                module         = LoadLibraryW(L"amd_fidelityfx_loader_dx12.dll");
                if (module)
                {
                    ffxLoadFunctions(&api, module);
                }
                if (!api.CreateContext || !api.DestroyContext || !api.Query || !api.Dispatch || !api.Configure)
                {
                    if (module)
                    {
                        FreeLibrary(module);
                    }
                    module = nullptr;
                    api    = {};
                    SP_LOG_WARNING("FSR upscaling runtime unavailable; run dependency setup");
                }
            }
            return module != nullptr && !failed;
        }

        void shutdown()
        {
            context_destroy();
            if (module)
            {
                FreeLibrary(module);
            }
            module         = nullptr;
            api            = {};
            load_attempted = false;
            failed         = false;
            jitter_index   = 0;
        }

        void request_history_reset()
        {
            reset_history = true;
            failed        = false;
            jitter_index  = 0;
        }
    }
    #endif

    void RHI_VendorTechnology::Initialize()
    {
    #ifdef _WIN32
        // The editor and loading screen do not need NGX. Keep driver startup
        // independent of the pool drained on world switches. Only read NGX
        // parameters after the future publishes the completed capability query.
        if (RHI_Device::Caps().dlss)
            dlss::initialization = ThreadPool::RunDetached(dlss::sdk_init);
    #endif
    }

    void RHI_VendorTechnology::Shutdown()
    {
    #ifdef _WIN32
        amd::shutdown();
        intel::context_destroy();
        dlss::sdk_shutdown();
        nvidia::context_destroy();
        RayReconstruction_ReleaseGuides();
    #endif
    }

    void RHI_VendorTechnology::Tick(Cb_Frame* cb_frame, const Vector2& resolution_render, const Vector2& resolution_output, const float resolution_scale)
    {
    #ifdef _WIN32
        common::cb_frame         = cb_frame;
        common::resolution_scale = resolution_scale;

        common::resolution_render_width  = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution_render.x), resolution_scale);
        common::resolution_render_height = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution_render.y), resolution_scale);

        uint32_t base_render_width  = static_cast<uint32_t>(resolution_render.x);
        uint32_t base_render_height = static_cast<uint32_t>(resolution_render.y);
        uint32_t output_width       = static_cast<uint32_t>(resolution_output.x);
        uint32_t output_height      = static_cast<uint32_t>(resolution_output.y);

        bool base_render_changed = base_render_width  != common::resolution_render_max_width ||
                                   base_render_height != common::resolution_render_max_height;
        bool output_changed      = output_width  != common::resolution_output_width ||
                                   output_height != common::resolution_output_height;

        common::resolution_render_max_width  = base_render_width;
        common::resolution_render_max_height = base_render_height;
        common::resolution_output_width      = output_width;
        common::resolution_output_height     = output_height;

        if (base_render_changed || output_changed)
        {
            RHI_Device::QueueWaitAll();
            // destroy xess on resize and recreate lazily on first XeSS use so startup/dlss users pay zero xess init stall
            intel::context_destroy();
            dlss::feature_destroy();
            dlss::rr_failed       = false;
            common::reset_history = true;
            nvidia::request_history_reset();
            nvidia::context_destroy();
        }
        else if (intel::context && cvar_antialiasing_upsampling.GetValueAs<Renderer_AntiAliasing_Upsampling>() == Renderer_AntiAliasing_Upsampling::AA_Xess_Upscale_Xess &&
                 intel::query_input_range(intel::context, base_render_width, base_render_height, output_width, output_height).quality != intel::quality)
        {
            RHI_Device::QueueWaitAll();
            intel::context_create();
            common::reset_history = true;
        }
        else if ((dlss::handle || dlss::rr_handle) && (!dlss::mode_accepts(dlss::feature_mode, common::resolution_render_width, common::resolution_render_height) ||
                                  (!cvar_dynamic_resolution.GetValue() && (dlss::feature_in_width != common::resolution_render_width || dlss::feature_in_height != common::resolution_render_height))))
        {
            // the resolution scale changed (when drs is off) or left the subrect range of the mode the feature was created with
            RHI_Device::QueueWaitAll();
            dlss::feature_destroy();
            common::reset_history = true;
        }

        if (!cvar_ray_reconstruction.GetValueAs<bool>())
        {
            dlss::rr_failed = false;
        }
        const bool ray_reconstruction = !dlss::rr_failed && RayReconstruction_IsWanted();
        if (ray_reconstruction != dlss::rr_active)
        {
            // only one of the two holds its history and memory, the other side starts clean
            RHI_Device::QueueWaitAll();
            dlss::rr_active = ray_reconstruction;
            dlss::feature_destroy();
            nvidia::context_destroy();
            nvidia::request_history_reset();
            RayReconstruction_ReleaseGuides();
            common::reset_history = true;
        }
    #endif
    }

    void RHI_VendorTechnology::ResetHistory()
    {
    #ifdef _WIN32
        amd::request_history_reset();
        common::reset_history = true;
        nvidia::request_history_reset();
    #endif
    }

    bool RHI_VendorTechnology::FSR_IsAvailable()
    {
    #ifdef _WIN32
        return amd::load();
    #else
        return false;
    #endif
    }

    void RHI_VendorTechnology::FSR_Shutdown()
    {
    #ifdef _WIN32
        amd::shutdown();
    #endif
    }

    void RHI_VendorTechnology::FSR_ResetHistory()
    {
    #ifdef _WIN32
        amd::request_history_reset();
    #endif
    }

    void RHI_VendorTechnology::FSR_GenerateJitterSample(float* x, float* y)
    {
        *x = 0.0f;
        *y = 0.0f;
    #ifdef _WIN32
        if (!amd::load())
            return;

        const Vector2& resolution = Renderer::GetResolutionRender();
        const float scale         = Renderer::GetResolutionScale();
        const uint32_t width      = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution.x), scale);
        const uint32_t height     = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution.y), scale);
        if (!width || !height)
            return;

        int32_t phases                              = 8;
        ffxQueryDescUpscaleGetJitterPhaseCount phase = {};
        phase.header.type                           = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
        phase.renderWidth                           = width;
        phase.displayWidth                          = static_cast<uint32_t>(Renderer::GetResolutionOutput().x);
        phase.pOutPhaseCount                        = &phases;
        amd::api.Query(nullptr, &phase.header);
        if (phases <= 0)
        {
            phases = 8;
        }

        ffxQueryDescUpscaleGetJitterOffset offset = {};
        offset.header.type                        = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
        offset.index                              = static_cast<int32_t>(amd::jitter_index++ % static_cast<uint32_t>(phases));
        offset.phaseCount                         = phases;
        offset.pOutX                              = x;
        offset.pOutY                              = y;
        amd::api.Query(nullptr, &offset.header);
        *x *= -2.0f / static_cast<float>(width);
        *y *=  2.0f / static_cast<float>(height);
    #endif
    }

    bool RHI_VendorTechnology::FSR_Dispatch(RHI_Texture* color, RHI_Texture* depth, RHI_Texture* velocity, RHI_Texture* output, RHI_Texture* reactive)
    {
    #ifdef _WIN32
        if (!amd::load())
            return false;

        Camera* camera = Renderer::GetViewCamera();
        if (!camera)
            return false;

        if (amd::render_width != color->GetWidth() || amd::render_height != color->GetHeight() || amd::output_width != output->GetWidth() || amd::output_height != output->GetHeight())
        {
            amd::context_destroy();
            amd::render_width  = color->GetWidth();
            amd::render_height = color->GetHeight();
            amd::output_width  = output->GetWidth();
            amd::output_height = output->GetHeight();
        }

        if (!amd::context)
        {
            ffxCreateBackendDX12Desc backend = {};
            backend.header.type              = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device                   = RHI_Context::device;

            ffxCreateContextDescUpscaleVersion version = {};
            version.header.type                        = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
            version.header.pNext                       = &backend.header;
            version.version                            = FFX_UPSCALER_VERSION;

            ffxCreateContextDescUpscale create = {};
            create.header.type                 = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
            create.header.pNext                = &version.header;
            create.flags                       = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
            create.maxRenderSize               = { amd::render_width, amd::render_height };
            create.maxUpscaleSize              = { amd::output_width, amd::output_height };
            if (amd::api.CreateContext(&amd::context, &create.header, nullptr) != FFX_API_RETURN_OK)
            {
                SP_LOG_WARNING("FSR upscaling context creation failed; using TAAU");
                amd::context = nullptr;
                amd::failed  = true;
                return false;
            }

            ffxQueryGetProviderVersion provider = {};
            provider.header.type                = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            if (amd::api.Query(&amd::context, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
            {
                SP_LOG_INFO("FSR upscaling selected: %s", provider.versionName);
            }
        }

        RHI_CommandList* cmd = RHI_Device::Cmd();
        RHI_CommandList::RenderPassEnd();
        for (RHI_Texture* input : { color, depth, velocity, reactive })
        {
            cmd->EnsureComputeShaderResource(input);
        }
        cmd->PrepareForExternalWrite(output);
        cmd->FlushBarriers();

        const float scale            = Renderer::GetResolutionScale();
        const uint32_t width         = Renderer::GetScaledDimension(amd::render_width, scale);
        const uint32_t height        = Renderer::GetScaledDimension(amd::render_height, scale);
        const Vector2& jitter        = Renderer::view().jitter_offset;
        ffxDispatchDescUpscale dispatch = {};
        dispatch.header.type             = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        dispatch.commandList             = cmd->GetRhiResource();
        dispatch.color                   = amd::to_ffx_resource(color);
        dispatch.depth                   = amd::to_ffx_resource(depth);
        dispatch.motionVectors           = amd::to_ffx_resource(velocity);
        dispatch.reactive                = amd::to_ffx_resource(reactive);
        dispatch.output                  = amd::to_ffx_resource(output, true);
        dispatch.renderSize              = { width, height };
        dispatch.upscaleSize             = { amd::output_width, amd::output_height };
        // projection shifts screen geometry by (+jitter.x * 0.5 * w, -jitter.y * 0.5 * h); fsr expects that same screen-space shift
        dispatch.jitterOffset            = { jitter.x * 0.5f * width, -jitter.y * 0.5f * height };
        dispatch.motionVectorScale       = { -0.5f * width, 0.5f * height };
        dispatch.frameTimeDelta          = Renderer::view().frame.delta_time_real * 1000.0f;
        dispatch.preExposure             = 1.0f;
        dispatch.reset                   = amd::reset_history;
        // reverse z, near and far swap
        dispatch.cameraNear              = camera->GetFarPlane();
        dispatch.cameraFar               = camera->GetNearPlane();
        dispatch.cameraFovAngleVertical  = camera->GetFovVerticalRad();
        dispatch.viewSpaceToMetersFactor = 1.0f;
        const bool dispatched            = amd::api.Dispatch(&amd::context, &dispatch.header) == FFX_API_RETURN_OK;

        for (RHI_Texture* input : { color, depth, velocity, reactive })
        {
            cmd->AdoptComputeShaderResource(input);
        }
        cmd->AdoptUnorderedAccess(output);
        cmd->restore_after_external_pass();

        amd::reset_history = !dispatched;
        if (!dispatched)
        {
            SP_LOG_WARNING("FSR upscaling dispatch failed; using TAAU");
            amd::failed = true;
        }
        return dispatched;
    #else
        return false;
    #endif
    }

    float RHI_VendorTechnology::XeSS_GetResolutionScaleMin(const Vector2& resolution_render, const Vector2& resolution_output)
    {
    #ifdef _WIN32
        if (!intel::context && common::resolution_output_width > 0 && common::resolution_render_max_width > 0)
        {
            intel::context_create();
        }
        const uint32_t render_width  = static_cast<uint32_t>(resolution_render.x);
        const uint32_t render_height = static_cast<uint32_t>(resolution_render.y);
        const intel::input_range_t& range = intel::query_input_range(intel::context, render_width, render_height, static_cast<uint32_t>(resolution_output.x), static_cast<uint32_t>(resolution_output.y));
        if (range.valid && !cvar_dynamic_resolution.GetValueAs<bool>() && range.width >= range.minimum.x && range.height >= range.minimum.y)
            return 0.0f;
        return range.valid ? common::get_resolution_scale_min(range.minimum.x, range.minimum.y, render_width, render_height) : 0.0f;
    #else
        return 0.0f;
    #endif
    }

    bool RHI_VendorTechnology::DLSS_IsReady()
    {
    #ifdef _WIN32
        return !dlss::initialization.valid() || dlss::initialization.wait_for(chrono::seconds(0)) == future_status::ready;
    #else
        return true;
    #endif
    }

    float RHI_VendorTechnology::DLSS_GetResolutionScaleMin(const Vector2& resolution_render, const Vector2& resolution_output)
    {
    #ifdef _WIN32
        if (!DLSS_IsReady())
            return 0.0f;
        return dlss::get_resolution_scale_min(
            static_cast<uint32_t>(resolution_render.x),
            static_cast<uint32_t>(resolution_render.y),
            static_cast<uint32_t>(resolution_output.x),
            static_cast<uint32_t>(resolution_output.y)
        );
    #else
        return 0.0f;
    #endif
    }

    bool RHI_VendorTechnology::DLSS_SanitizeRenderResolution(uint32_t& width, uint32_t& height, uint32_t output_width, uint32_t output_height)
    {
    #ifdef _WIN32
        return DLSS_IsReady() && dlss::sanitize_render_resolution(width, height, output_width, output_height);
    #else
        return false;
    #endif
    }

    void RHI_VendorTechnology::XeSS_GenerateJitterSample(float* x, float* y)
    {
    #ifdef _WIN32
        // generate a single halton value for a given base and index
        auto get_corput = [](uint32_t index, uint32_t base) -> float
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

        static vector<pair<float, float>> halton_points;
        static size_t halton_index = 0;

        // restart the sequence whenever history is wiped so the first accumulated frame
        // samples a known sub-pixel position rather than continuing from an arbitrary phase
        if (common::reset_history)
        {
            halton_index = 0;
        }

        if (halton_points.empty())
        {
            const uint32_t xess_sample_limit = 96;

            uint32_t base_x      = 2;
            uint32_t base_y      = 3;
            uint32_t start_index = 1;
            halton_points.reserve(xess_sample_limit);
            for (uint32_t i = start_index; i < start_index + xess_sample_limit; ++i)
            {
                float jitter_x = get_corput(i, base_x) - 0.5f;
                float jitter_y = get_corput(i, base_y) - 0.5f;
                halton_points.emplace_back(jitter_x, jitter_y);
            }
        }

        auto jitter = halton_points[halton_index];

        intel::jitter.x = jitter.first;
        intel::jitter.y = jitter.second;

        *x =  2.0f * jitter.first  / static_cast<float>(common::resolution_render_width);
        *y = -2.0f * jitter.second / static_cast<float>(common::resolution_render_height);

        uint32_t sample_count_at_current_quality_level = intel::get_sample_count();
        halton_index = (halton_index + 1) % sample_count_at_current_quality_level;
    #endif
    }

    bool RHI_VendorTechnology::XeSS_Dispatch(
        RHI_Texture* tex_color,
        RHI_Texture* tex_depth,
        RHI_Texture* tex_velocity,
        RHI_Texture* tex_output,
        RHI_Texture* tex_reactive
    )
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
    #ifdef _WIN32
        if (!intel::context)
        {
            intel::context_create();
            if (!intel::context)
            {
                return false;
            }
        }

        const auto& range = intel::input_range;
        if (!range.valid || range.quality != intel::quality ||
            common::resolution_render_width < range.minimum.x || common::resolution_render_height < range.minimum.y ||
            common::resolution_render_width > range.maximum.x || common::resolution_render_height > range.maximum.y)
        {
            return false;
        }

        // d3d12 xess wants non_pixel_shader_resource for inputs and unordered_access for output,
        // shader_read includes pixel which xess silently strips, desyncing our state tracker
        RHI_Texture* tex_mask = tex_reactive;
        cmd_list->EnsureComputeShaderResource(tex_color);
        cmd_list->EnsureComputeShaderResource(tex_velocity);
        cmd_list->EnsureComputeShaderResource(tex_depth);
        cmd_list->EnsureComputeShaderResource(tex_mask);
        cmd_list->PrepareForExternalWrite(tex_output);
        cmd_list->FlushBarriers();

        intel::params_execute                              = {};
        intel::params_execute.pColorTexture                = static_cast<ID3D12Resource*>(tex_color->GetRhiResource());
        intel::params_execute.pVelocityTexture             = static_cast<ID3D12Resource*>(tex_velocity->GetRhiResource());
        intel::params_execute.pDepthTexture                = static_cast<ID3D12Resource*>(tex_depth->GetRhiResource());
        intel::params_execute.pExposureScaleTexture        = nullptr; // ignored, autoexposure flag is set
        intel::params_execute.pResponsivePixelMaskTexture  = static_cast<ID3D12Resource*>(tex_mask->GetRhiResource());
        intel::params_execute.pOutputTexture               = static_cast<ID3D12Resource*>(tex_output->GetRhiResource());
        intel::params_execute.jitterOffsetX                = intel::jitter.x;
        intel::params_execute.jitterOffsetY                = intel::jitter.y;
        intel::params_execute.exposureScale                = intel::exposure_scale;
        intel::params_execute.resetHistory                 = common::reset_history ? 1 : 0;
        intel::params_execute.inputWidth                   = common::resolution_render_width;
        intel::params_execute.inputHeight                  = common::resolution_render_height;
        intel::params_execute.inputColorBase               = { 0, 0 };
        intel::params_execute.inputMotionVectorBase        = { 0, 0 };
        intel::params_execute.inputDepthBase               = { 0, 0 };
        intel::params_execute.inputResponsiveMaskBase      = { 0, 0 };
        intel::params_execute.reserved0                    = { 0, 0 };
        intel::params_execute.outputColorBase              = { 0, 0 };
        intel::params_execute.pDescriptorHeap              = nullptr;
        intel::params_execute.descriptorHeapOffset         = 0;

        common::reset_history = false;

        ID3D12GraphicsCommandList* d3d12_cmd_list = static_cast<ID3D12GraphicsCommandList*>(cmd_list->GetRhiResource());
        xess_result_t result = xessD3D12Execute(intel::context, d3d12_cmd_list, &intel::params_execute);
        if (result != XESS_RESULT_SUCCESS)
        {
            SP_LOG_WARNING("XeSS dispatch failed with result %d", static_cast<int>(result));
        }

        // xess may have rebarriered, adopt the states it leaves so later transitions use a correct state_before
        cmd_list->AdoptComputeShaderResource(tex_color);
        cmd_list->AdoptComputeShaderResource(tex_velocity);
        cmd_list->AdoptComputeShaderResource(tex_depth);
        cmd_list->AdoptComputeShaderResource(tex_mask);
        cmd_list->AdoptUnorderedAccess(tex_output);

        // xess binds its own descriptor heap when pDescriptorHeap is null, restore engine heaps/root sig state
        cmd_list->restore_after_external_pass();
        return result == XESS_RESULT_SUCCESS;
    #else
        return false;
    #endif
    }

    void RHI_VendorTechnology::DLSS_GenerateJitterSample(float* x, float* y)
    {
    #ifdef _WIN32
        auto get_corput = [](uint32_t index, uint32_t base) -> float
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

        static vector<pair<float, float>> halton_points;
        static size_t halton_index = 0;

        if (common::reset_history)
        {
            halton_index = 0;
        }

        if (halton_points.empty())
        {
            halton_points.reserve(common::halton_sample_limit);
            for (uint32_t i = 1; i < 1 + common::halton_sample_limit; ++i)
            {
                halton_points.emplace_back(get_corput(i, 2) - 0.5f, get_corput(i, 3) - 0.5f);
            }
        }

        const uint32_t sample_count = common::get_upscaler_sample_count();
        if (halton_index >= sample_count)
        {
            halton_index = 0;
        }

        auto sample = halton_points[halton_index];
        dlss::jitter.x = sample.first;
        dlss::jitter.y = sample.second;
        common::write_projection_jitter(sample.first, sample.second, x, y);
        halton_index = (halton_index + 1) % sample_count;
    #endif
    }

    bool RHI_VendorTechnology::DLSS_Dispatch(
        RHI_Texture* tex_color,
        RHI_Texture* tex_depth,
        RHI_Texture* tex_velocity,
        RHI_Texture* tex_output,
        RHI_Texture* tex_bias
    )
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
    #ifdef _WIN32
        if (!DLSS_IsReady() || !dlss::sdk_ready || !cmd_list)
        {
            return false;
        }

        ID3D12GraphicsCommandList* d3d12_cmd_list = static_cast<ID3D12GraphicsCommandList*>(cmd_list->GetRhiResource());
        dlss::feature_create(d3d12_cmd_list);
        if (!dlss::handle)
        {
            return false;
        }

        cmd_list->EnsureComputeShaderResource(tex_color);
        cmd_list->EnsureComputeShaderResource(tex_velocity);
        cmd_list->EnsureComputeShaderResource(tex_depth);
        if (tex_bias)
        {
            cmd_list->EnsureComputeShaderResource(tex_bias);
        }
        cmd_list->PrepareForExternalWrite(tex_output);
        cmd_list->FlushBarriers();

        const float render_w = static_cast<float>(common::resolution_render_width);
        const float render_h = static_cast<float>(common::resolution_render_height);

        NVSDK_NGX_D3D12_DLSS_Eval_Params eval = {};
        eval.Feature.pInColor                 = static_cast<ID3D12Resource*>(tex_color->GetRhiResource());
        eval.Feature.pInOutput                = static_cast<ID3D12Resource*>(tex_output->GetRhiResource());
        eval.pInDepth                         = static_cast<ID3D12Resource*>(tex_depth->GetRhiResource());
        eval.pInMotionVectors                 = static_cast<ID3D12Resource*>(tex_velocity->GetRhiResource());
        eval.InJitterOffsetX                  = dlss::jitter.x;
        eval.InJitterOffsetY                  = dlss::jitter.y;
        eval.InRenderSubrectDimensions.Width  = common::resolution_render_width;
        eval.InRenderSubrectDimensions.Height = common::resolution_render_height;
        eval.InReset                          = common::reset_history ? 1 : 0;
        // engine velocity is unjittered ndc curr minus prev, y up
        // dlss wants pixel motion as prev equals curr plus mv, y down
        eval.InMVScaleX                       = -0.5f * render_w;
        eval.InMVScaleY                       =  0.5f * render_h;
        eval.InPreExposure                    = 1.0f;
        eval.InExposureScale                  = 1.0f;
        if (tex_bias)
        {
            eval.pInBiasCurrentColorMask = static_cast<ID3D12Resource*>(tex_bias->GetRhiResource());
        }
        if (common::cb_frame)
        {
            eval.InFrameTimeDeltaInMsec = common::cb_frame->delta_time * 1000.0f;
        }

        common::reset_history = false;

        NVSDK_NGX_Result result = NGX_D3D12_EVALUATE_DLSS_EXT(d3d12_cmd_list, dlss::handle, dlss::parameters, &eval);
        if (NVSDK_NGX_FAILED(result))
        {
            if (!dlss::logged_dispatch_error)
            {
                SP_LOG_WARNING(
                    "DLSS dispatch failed: 0x%x, color %ux%u output %ux%u subrect %ux%u",
                    static_cast<unsigned int>(result),
                    tex_color->GetWidth(),
                    tex_color->GetHeight(),
                    tex_output->GetWidth(),
                    tex_output->GetHeight(),
                    eval.InRenderSubrectDimensions.Width,
                    eval.InRenderSubrectDimensions.Height
                );
                dlss::logged_dispatch_error = true;
            }
            cmd_list->AdoptComputeShaderResource(tex_color);
            cmd_list->AdoptComputeShaderResource(tex_velocity);
            cmd_list->AdoptComputeShaderResource(tex_depth);
            if (tex_bias)
            {
                cmd_list->AdoptComputeShaderResource(tex_bias);
            }
            cmd_list->AdoptUnorderedAccess(tex_output);
            cmd_list->restore_after_external_pass();
            return false;
        }

        cmd_list->AdoptComputeShaderResource(tex_color);
        cmd_list->AdoptComputeShaderResource(tex_velocity);
        cmd_list->AdoptComputeShaderResource(tex_depth);
        if (tex_bias)
        {
            cmd_list->AdoptComputeShaderResource(tex_bias);
        }
        cmd_list->AdoptUnorderedAccess(tex_output);
        cmd_list->restore_after_external_pass();
        return true;
    #else
        return false;
    #endif
    }

    #ifdef _WIN32
    bool RHI_VendorTechnology::RayReconstruction_IsSupported()
    {
        return RHI_Device::Caps().dlss && DLSS_IsReady() && dlss::sdk_ready && dlss::rr_available;
    }

    bool RHI_VendorTechnology::RayReconstruction_IsActive()
    {
        return dlss::rr_active && !Renderer::IsSecondaryViewActive();
    }

    bool RHI_VendorTechnology::RayReconstruction_Dispatch(RHI_Texture* color, RHI_Texture* depth, RHI_Texture* velocity, RHI_Texture* output)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        if (!RayReconstruction_IsActive() || !cmd_list || !common::cb_frame)
        {
            return false;
        }

        ID3D12GraphicsCommandList* d3d12_cmd_list = static_cast<ID3D12GraphicsCommandList*>(cmd_list->GetRhiResource());
        dlss::rr_create(d3d12_cmd_list);
        if (!dlss::rr_handle)
        {
            return false;
        }

        const auto& guides = m_ray_reconstruction_guides;
        RHI_Texture* inputs[] = { color, depth, velocity, guides.diffuse_albedo.get(), guides.specular_albedo.get(), guides.normal_roughness.get(), guides.hit_distance.get() };
        for (RHI_Texture* input : inputs)
        {
            cmd_list->EnsureComputeShaderResource(input);
        }
        cmd_list->PrepareForExternalWrite(output);
        cmd_list->FlushBarriers();

        // ngx reads row major matrices, the engine stores columns, the projection goes in without its jitter
        const Vector2& jitter_ndc = Renderer::view().jitter_offset;
        Matrix world_to_view      = Matrix::Transpose(common::cb_frame->view);
        Matrix view_to_clip       = Matrix::Transpose(common::cb_frame->projection * Matrix::CreateTranslation(Vector3(-jitter_ndc.x, -jitter_ndc.y, 0.0f)));

        const auto resource = [](RHI_Texture* texture)
        {
            return static_cast<ID3D12Resource*>(texture->GetRhiResource());
        };
        NVSDK_NGX_D3D12_DLSSD_Eval_Params eval = {};
        eval.pInColor                          = resource(color);
        eval.pInOutput                         = resource(output);
        eval.pInDepth                          = resource(depth);
        eval.pInMotionVectors                  = resource(velocity);
        eval.pInDiffuseAlbedo                  = resource(guides.diffuse_albedo.get());
        eval.pInSpecularAlbedo                 = resource(guides.specular_albedo.get());
        eval.pInNormals                        = resource(guides.normal_roughness.get());
        eval.pInRoughness                      = resource(guides.normal_roughness.get());
        eval.pInSpecularHitDistance            = resource(guides.hit_distance.get());
        eval.pInWorldToViewMatrix              = const_cast<float*>(world_to_view.Data());
        eval.pInViewToClipMatrix               = const_cast<float*>(view_to_clip.Data());
        eval.InJitterOffsetX                   = dlss::jitter.x;
        eval.InJitterOffsetY                   = dlss::jitter.y;
        eval.InRenderSubrectDimensions.Width   = common::resolution_render_width;
        eval.InRenderSubrectDimensions.Height  = common::resolution_render_height;
        eval.InReset                           = common::reset_history ? 1 : 0;
        eval.InMVScaleX                        = -0.5f * static_cast<float>(common::resolution_render_width);
        eval.InMVScaleY                        =  0.5f * static_cast<float>(common::resolution_render_height);
        eval.InPreExposure                     = 1.0f;
        eval.InExposureScale                   = 1.0f;
        eval.InFrameTimeDeltaInMsec            = common::cb_frame->delta_time * 1000.0f;

        const NVSDK_NGX_Result result = NGX_D3D12_EVALUATE_DLSSD_EXT(d3d12_cmd_list, dlss::rr_handle, dlss::parameters, &eval);
        for (RHI_Texture* input : inputs)
        {
            cmd_list->AdoptComputeShaderResource(input);
        }
        cmd_list->AdoptUnorderedAccess(output);
        cmd_list->restore_after_external_pass();
        if (NVSDK_NGX_FAILED(result))
        {
            SP_LOG_WARNING("DLSS ray reconstruction dispatch failed: 0x%x, using the regular denoisers", static_cast<unsigned int>(result));
            dlss::rr_failed = true;
            return false;
        }
        common::reset_history = false;
        return true;
    }
    #endif

    // metalfx is apple only
    float RHI_VendorTechnology::MetalFx_GetResolutionScaleMin(const Vector2& resolution_render, const Vector2& resolution_output)
    {
        return 0.0f;
    }

    bool RHI_VendorTechnology::MetalFx_Dispatch(RHI_Texture* tex_color, RHI_Texture* tex_depth, RHI_Texture* tex_velocity, RHI_Texture* tex_output)
    {
        return false;
    }

    void RHI_VendorTechnology::Denoise_ReleaseGi()
    {
    #ifdef _WIN32
        nvidia::pool_destroy(nvidia::pool_gi);
    #endif
    }

    bool RHI_VendorTechnology::NRD_Dispatch(
        Denoise_Signal preset,
        RHI_Texture* tex_mv,
        RHI_Texture* tex_normal_roughness,
        RHI_Texture* tex_view_z,
        RHI_Texture* tex_signal_in,
        RHI_Texture* tex_signal_out,
        const math::Vector3* light_direction,
        uint32_t shadow_denoiser_index,
        uint32_t eye,
        RHI_Texture* tex_specular_in,
        RHI_Texture* tex_specular_out,
        bool checkerboard,
        RHI_Texture* tex_translucency,
        uint32_t reference_samples
    )
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
    #ifdef _WIN32
        if (!common::cb_frame || !tex_mv || !tex_normal_roughness || !tex_view_z || !tex_signal_in || !tex_signal_out)
        {
            return false;
        }

        if (preset == Denoise_Signal::Shadows && (!light_direction || !tex_translucency))
        {
            return false;
        }

        const bool has_specular = preset == Denoise_Signal::Gi || preset == Denoise_Signal::Reference;

        nvidia::nrd_pool& pool          = nvidia::pool_for_preset(preset, eye);
        const RHI_Queue_Type queue_type = cmd_list->GetQueue()->GetType();
        const uint32_t width            = tex_mv->GetWidth();
        const uint32_t height           = tex_mv->GetHeight();
        if (!pool.initialized || pool.width != width || pool.height != height || pool.queue_type != queue_type)
        {
            RHI_Device::QueueWaitAll();
            if (!nvidia::pool_create(pool, width, height, preset, queue_type))
            {
                return false;
            }
            pool.reset_history = true;
        }

        // prebuilt NRI_D3D12.lib emits legacy ResourceBarrier, so all inputs and outputs enter/exit through COMMON
        // to obey the D3D12 enhanced <-> legacy barrier interop spec
        const bool include_pixel_stage = static_cast<ID3D12GraphicsCommandList*>(cmd_list->GetRhiResource())->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE;
        if (has_specular)
        {
            if (!tex_specular_in || !tex_specular_out)
                return false;
            d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_specular_in);
            cmd_list->PrepareForExternalWrite(tex_specular_out);
            d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_specular_out);
        }
        d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_mv);
        d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_normal_roughness);
        d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_view_z);
        d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_signal_in);
        if (preset == Denoise_Signal::Shadows)
        {
            d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_translucency);
        }
        cmd_list->PrepareForExternalWrite(tex_signal_out);
        d3d12_legacy_interop::PrepareCommonLayout(cmd_list, tex_signal_out);
        cmd_list->FlushBarriers();

        const uint32_t engine_frame = common::cb_frame->frame;
        if (pool.last_frame_index != engine_frame)
        {
            pool.integration.NewFrame();
            pool.last_frame_index = engine_frame;
        }

        const bool already_set = pool.last_settings_frame == engine_frame;
        const bool reset_history = preset == Denoise_Signal::Reference
            ? pool.reset_history
            : nrd_common::resolve_history_reset(pool.reset_history, engine_frame, pool.last_settings_frame);
        if (preset == Denoise_Signal::Reference)
        {
            pool.last_settings_frame = engine_frame;
        }
        pool.reset_history = false;

        // setcommonsettings once per pool per frame, nrd integration asserts frameindex advances by 1
        if (!already_set || reset_history || preset == Denoise_Signal::Reference)
        {
            const uint32_t rect_width = preset == Denoise_Signal::Gi
                ? nrd_common::get_gi_rect_dimension(width, common::cb_frame->resolution_render.x, common::cb_frame->resolution_scale)
                : preset == Denoise_Signal::Reference ? width : RHI_Device::ScaleDimension(width, common::resolution_scale);
            const uint32_t rect_height = preset == Denoise_Signal::Gi
                ? nrd_common::get_gi_rect_dimension(height, common::cb_frame->resolution_render.y, common::cb_frame->resolution_scale)
                : preset == Denoise_Signal::Reference ? height : RHI_Device::ScaleDimension(height, common::resolution_scale);
            const bool has_prev        = pool.rect_width_prev != 0 && pool.rect_height_prev != 0 && !reset_history && preset != Denoise_Signal::Reference;

            nrd::CommonSettings common_settings = {};
            nrd_common::fill_common_settings(
                common_settings,
                common::cb_frame,
                width,
                height,
                rect_width,
                rect_height,
                has_prev ? pool.rect_width_prev : rect_width,
                has_prev ? pool.rect_height_prev : rect_height,
                reset_history,
                preset,
                eye,
                pool.view_history
            );
            if (pool.integration.SetCommonSettings(common_settings) != nrd::Result::SUCCESS)
            {
                SP_LOG_WARNING("NRD SetCommonSettings failed");
                return false;
            }
            pool.rect_width_prev  = rect_width;
            pool.rect_height_prev = rect_height;
        }

        nrd::Identifier denoiser_id = nrd_common::id_gi;
        nrd::ResourceSnapshot snapshot = {};
        snapshot.restoreInitialState = true;
        snapshot.SetResource(nrd::ResourceType::IN_MV, nvidia::make_resource(tex_mv, false));
        snapshot.SetResource(nrd::ResourceType::IN_NORMAL_ROUGHNESS, nvidia::make_resource(tex_normal_roughness, false));
        snapshot.SetResource(nrd::ResourceType::IN_VIEWZ, nvidia::make_resource(tex_view_z, false));

        if (preset == Denoise_Signal::Gi)
        {
            denoiser_id = nrd_common::id_gi;
            nrd::RelaxSettings relax = {};
            nrd_common::fill_preset_gi(relax, common::cb_frame->delta_time_real);
            if (pool.integration.SetDenoiserSettings(denoiser_id, &relax) != nrd::Result::SUCCESS)
            {
                return false;
            }
            snapshot.SetResource(nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST, nvidia::make_resource(tex_signal_in, false));
            snapshot.SetResource(nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST, nvidia::make_resource(tex_signal_out, true));
            snapshot.SetResource(nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST, nvidia::make_resource(tex_specular_in, false));
            snapshot.SetResource(nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST, nvidia::make_resource(tex_specular_out, true));
        }
        else if (preset == Denoise_Signal::Reference)
        {
            denoiser_id = nrd_common::id_gi;
            nrd::RelaxSettings relax = {};
            nrd_common::fill_preset_reference(relax, reference_samples);
            if (pool.integration.SetDenoiserSettings(denoiser_id, &relax) != nrd::Result::SUCCESS)
            {
                return false;
            }
            snapshot.SetResource(nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST, nvidia::make_resource(tex_signal_in, false));
            snapshot.SetResource(nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST, nvidia::make_resource(tex_signal_out, true));
            snapshot.SetResource(nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST, nvidia::make_resource(tex_specular_in, false));
            snapshot.SetResource(nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST, nvidia::make_resource(tex_specular_out, true));
        }
        else if (preset == Denoise_Signal::Reflections)
        {
            denoiser_id = nrd_common::id_reflections;
            nrd::ReblurSettings reblur = {};
            nrd_common::fill_preset_reflections(reblur, common::cb_frame->delta_time_real, checkerboard);
            if (pool.integration.SetDenoiserSettings(denoiser_id, &reblur) != nrd::Result::SUCCESS)
            {
                return false;
            }
            snapshot.SetResource(nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST, nvidia::make_resource(tex_signal_in, false));
            snapshot.SetResource(nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST, nvidia::make_resource(tex_signal_out, true));
        }
        else
        {
            denoiser_id = shadow_denoiser_index == 0
                ? nrd_common::id_shadows
                : nrd_common::id_shadows_local0 + (shadow_denoiser_index - 1);
            const float light_dir[3] = { light_direction->x, light_direction->y, light_direction->z };
            nrd::SigmaSettings sigma = {};
            nrd_common::fill_preset_shadows(
                sigma,
                light_dir,
                shadow_denoiser_index != 0,
                common::cb_frame->delta_time_real
            );
            if (pool.integration.SetDenoiserSettings(denoiser_id, &sigma) != nrd::Result::SUCCESS)
            {
                return false;
            }
            snapshot.SetResource(nrd::ResourceType::IN_PENUMBRA, nvidia::make_resource(tex_signal_in, false));
            snapshot.SetResource(nrd::ResourceType::IN_TRANSLUCENCY, nvidia::make_resource(tex_translucency, false));
            snapshot.SetResource(nrd::ResourceType::OUT_SHADOW_TRANSLUCENCY, nvidia::make_resource(tex_signal_out, true));
        }

        nri::CommandBufferD3D12Desc cmd_desc = {};
        cmd_desc.d3d12CommandList = static_cast<ID3D12GraphicsCommandList*>(cmd_list->GetRhiResource());

        const nrd::Identifier denoisers[] = { denoiser_id };
        pool.integration.DenoiseD3D12(denoisers, 1, cmd_desc, snapshot);

        // return all legacy-touched NRD inputs and outputs back to COMMON before enhanced barriers resume
        cmd_list->AdoptComputeShaderResource(tex_mv, include_pixel_stage);
        cmd_list->AdoptComputeShaderResource(tex_normal_roughness, include_pixel_stage);
        cmd_list->AdoptComputeShaderResource(tex_view_z, include_pixel_stage);
        cmd_list->AdoptComputeShaderResource(tex_signal_in, include_pixel_stage);
        if (preset == Denoise_Signal::Shadows)
        {
            cmd_list->AdoptComputeShaderResource(tex_translucency, include_pixel_stage);
        }
        if (has_specular)
        {
            cmd_list->AdoptComputeShaderResource(tex_specular_in, include_pixel_stage);
            cmd_list->AdoptUnorderedAccess(tex_specular_out);
        }
        cmd_list->AdoptUnorderedAccess(tex_signal_out);

        auto nri_access_to_legacy_state = [include_pixel_stage](nri::AccessBits access) -> D3D12_RESOURCE_STATES
        {
            if (access == nri::AccessBits::SHADER_RESOURCE_STORAGE)
            {
                return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            if (access == nri::AccessBits::SHADER_RESOURCE)
            {
                return include_pixel_stage
                    ? (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
                    : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
            return D3D12_RESOURCE_STATE_COMMON;
        };

        RHI_Texture* interop_textures[8]        = {};
        D3D12_RESOURCE_STATES interop_states[8] = {};
        uint32_t interop_count                  = 0;
        for (size_t i = 0; i < snapshot.uniqueNum && interop_count < 8; i++)
        {
            const nrd::Resource& res        = snapshot.unique[i];
            interop_textures[interop_count] = static_cast<RHI_Texture*>(res.userArg);
            interop_states[interop_count]   = nri_access_to_legacy_state(res.state.access);
            interop_count++;
        }

        d3d12_legacy_interop::ReturnToCommonLayout(cmd_list, interop_textures, interop_states, interop_count);
        cmd_list->restore_after_external_pass();
        return true;
    #else
        return false;
    #endif
    }
}
