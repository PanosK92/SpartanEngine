/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/


//= INCLUDES =============================
#include "pch.h"
SP_WARNINGS_OFF
#ifdef _WIN32
#include <xess/xess_vk.h>
#define NRD_STATIC_LIBRARY
#include "NRD.h"
#include "NRI.h"
#include "Extensions/NRIHelper.h"
#include "Extensions/NRIWrapperVK.h"
#include "NRDIntegration.hpp"
#include "nvsdk_ngx_vk.h"
#include "nvsdk_ngx_helpers.h"
#include "nvsdk_ngx_helpers_vk.h"
// amd's loader checks PLATFORM_WINDOWS rather than the compiler's _WIN32
#define PLATFORM_WINDOWS
#include <api/include/ffx_api_loader.h>
#undef PLATFORM_WINDOWS
#include <upscalers/include/ffx_upscale.h>
#include <api/include/vk/ffx_api_vk.h>
#endif
SP_WARNINGS_ON
#include "../RHI_VendorTechnology.h"
#include "../RHI_Implementation.h"
#include "../RHI_Device.h"
#include "../RHI_Queue.h"
#include "../RHI_Pipeline.h"
#include "../RHI_Shader.h"
#include "../RHI_CommandList.h"
#include "../RHI_Texture.h"
#include "../RHI_Nrd.h"
#include "../../rendering/Renderer.h"
#include "../../rendering/Renderer_Internal.h"
#include "../../rendering/Renderer_Buffers.h"
#include "../../world/World.h"
#include "../../world/components/Camera.h"
#include <cmath>
#include <filesystem>
#include <future>
//========================================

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
        uint32_t resolution_render_max_width  = 0; // unscaled base render resolution, used for context creation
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
        xess_context_handle_t context           = nullptr;
        xess_vk_init_params_t params_init       = {};
        xess_vk_execute_params_t params_execute = {};
        Vector2 jitter                          = Vector2::Zero;
        const float responsive_mask_value_max   = 1.0f;
        const float exposure_scale              = 1.0f; // neutral, the engine handles exposure separately
        xess_quality_settings_t quality         = XESS_QUALITY_SETTING_BALANCED;

        xess_quality_settings_t get_quality(const float scale_factor)
        {
            struct QualitySetting
            {
                xess_quality_settings_t quality;
                float scale_factor;
            };

            const QualitySetting quality_settings[] =
            {
                { XESS_QUALITY_SETTING_ULTRA_PERFORMANCE,  0.25f }, // ~50% per dimension (0.5 * 0.5)
                { XESS_QUALITY_SETTING_PERFORMANCE,        0.36f }, // ~60% per dimension (0.6 * 0.6)
                { XESS_QUALITY_SETTING_BALANCED,           0.49f }, // ~70% per dimension (0.7 * 0.7)
                { XESS_QUALITY_SETTING_QUALITY,            0.64f }, // ~80% per dimension (0.8 * 0.8)
                { XESS_QUALITY_SETTING_ULTRA_QUALITY,      0.81f }, // ~90% per dimension (0.9 * 0.9)
                { XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS, 0.91f }, // ~95% per dimension (0.95 * 0.95)
                { XESS_QUALITY_SETTING_AA,                 1.0f  }  // 100% (no upscaling)
            };

            // find the quality setting with the closest scale factor
            xess_quality_settings_t closest = XESS_QUALITY_SETTING_BALANCED; // default fallback
            float min_difference = numeric_limits<float>::max();

            for (const auto& setting : quality_settings)
            {
                float difference = abs(scale_factor - setting.scale_factor);
                if (difference < min_difference)
                {
                    min_difference = difference;
                    closest        = setting.quality;
                }
            }

            return closest;
        }

        // input range xess accepts for a render and output size, the scaled render size has to stay inside it
        struct input_range_t
        {
            uint32_t render_width  = 0;
            uint32_t render_height = 0;
            uint32_t output_width  = 0;
            uint32_t output_height = 0;
            bool queried           = false;
            bool valid             = false;
            uint32_t min_width     = 0;
            uint32_t min_height    = 0;
        };
        input_range_t input_range;

        const input_range_t& query_input_range(uint32_t render_width, uint32_t render_height, uint32_t output_width, uint32_t output_height)
        {
            if (input_range.queried &&
                input_range.render_width == render_width && input_range.render_height == render_height &&
                input_range.output_width == output_width && input_range.output_height == output_height)
            {
                return input_range;
            }

            input_range = {};
            if (!context || render_width == 0 || render_height == 0 || output_width == 0 || output_height == 0)
            {
                return input_range;
            }

            input_range.queried       = true;
            input_range.render_width  = render_width;
            input_range.render_height = render_height;
            input_range.output_width  = output_width;
            input_range.output_height = output_height;

            const float scale_factor = static_cast<float>(render_width * render_height) / static_cast<float>(output_width * output_height);
            const xess_2d_t output   = { output_width, output_height };
            xess_2d_t optimal        = {};
            xess_2d_t minimum        = {};
            xess_2d_t maximum        = {};
            if (xessGetOptimalInputResolution(context, &output, get_quality(scale_factor), &optimal, &minimum, &maximum) != XESS_RESULT_SUCCESS)
            {
                SP_LOG_WARNING("XeSS input resolution query failed for output %ux%u", output_width, output_height);
                return input_range;
            }

            input_range.valid      = true;
            input_range.min_width  = minimum.x;
            input_range.min_height = minimum.y;
            SP_LOG_INFO("XeSS output %ux%u: input range [%u,%u]x[%u,%u]", output_width, output_height, minimum.x, maximum.x, minimum.y, maximum.y);
            return input_range;
        }

        void context_destroy()
        {
            if (context)
            {
                xessDestroyContext(context);
                context = nullptr;
            }
        }

        void context_create()
        {
            if (!RHI_Device::Caps().xess)
            {
                return;
            }

            // create
            context_destroy();
            SP_ASSERT(xessVKCreateContext(RHI_Context::instance, RHI_Context::device_physical, RHI_Context::device, &context) == xess_result_t::XESS_RESULT_SUCCESS);

            // calculate the scaling factor using the base (unscaled) render resolution
            uint32_t render_area = common::resolution_render_max_width * common::resolution_render_max_height;
            uint32_t output_area = common::resolution_output_width * common::resolution_output_height;
            float scale_factor   = static_cast<float>(render_area) / static_cast<float>(output_area);

            // initialize
            intel::params_init.outputResolution.x = common::resolution_output_width;
            intel::params_init.outputResolution.y = common::resolution_output_height;
            intel::quality                        = intel::get_quality(scale_factor);
            intel::params_init.qualitySetting     = intel::quality;
            // xess computes its own exposure, feeding it the tonemapper's value would lag its training assumptions
            intel::params_init.initFlags          = XESS_INIT_FLAG_USE_NDC_VELOCITY | XESS_INIT_FLAG_INVERTED_DEPTH | XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE | XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;
            intel::params_init.creationNodeMask   = 0;
            intel::params_init.visibleNodeMask    = 0;
            intel::params_init.tempBufferHeap     = VK_NULL_HANDLE;
            intel::params_init.bufferHeapOffset   = 0;
            intel::params_init.tempTextureHeap    = VK_NULL_HANDLE;
            intel::params_init.textureHeapOffset  = 0;
            intel::params_init.pipelineCache      = VK_NULL_HANDLE;
            SP_ASSERT(xessVKInit(intel::context, &intel::params_init) == xess_result_t::XESS_RESULT_SUCCESS);

            // configure
            SP_ASSERT(xessSetVelocityScale(intel::context, -1.0f, -1.0f) == xess_result_t::XESS_RESULT_SUCCESS);
            SP_ASSERT(xessSetMaxResponsiveMaskValue(intel::context, intel::responsive_mask_value_max) == xess_result_t::XESS_RESULT_SUCCESS);
        }

        uint32_t get_sample_count()
        {
            uint32_t count = 0;

            switch (quality)
            {
            case XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS:
            case XESS_QUALITY_SETTING_ULTRA_QUALITY:
                count = 48;
                break;
            case XESS_QUALITY_SETTING_QUALITY:
                count = 48;
                break;
            case XESS_QUALITY_SETTING_BALANCED:
                count = 64;
                break;
            case XESS_QUALITY_SETTING_PERFORMANCE:
                count = 80;
                break;
            case XESS_QUALITY_SETTING_ULTRA_PERFORMANCE:
                count = 96;
                break;
            case XESS_QUALITY_SETTING_AA:
                count = 32;
                break;
            }

            return count;
        }

        xess_vk_image_view_info to_xess_image_view(RHI_Texture* texture)
        {
            xess_vk_image_view_info view_info          = {};
            view_info.image                            = static_cast<VkImage>(texture->GetRhiResource()); 
            view_info.imageView                        = static_cast<VkImageView>(texture->GetRhiSrv());
            view_info.subresourceRange                 = {};
            view_info.subresourceRange.aspectMask      = texture->IsDepthFormat() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            view_info.subresourceRange.aspectMask     |= texture->IsStencilFormat() ? VK_IMAGE_ASPECT_STENCIL_BIT : 0;
            view_info.subresourceRange.baseMipLevel    = 0;
            view_info.subresourceRange.levelCount      = 1;
            view_info.subresourceRange.baseArrayLayer  = 0;
            view_info.subresourceRange.layerCount      = 1;
            view_info.format                           = vulkan_format[static_cast<uint32_t>(texture->GetFormat())];
            view_info.width                            = texture->GetWidth();
            view_info.height                           = texture->GetHeight();
        
            return view_info;
        }
    }

    namespace dlss
    {
        bool sdk_ready                        = false;
        bool create_failed                    = false;
        bool pending_gpu_init                 = false;
        bool logged_size_reject               = false;
        bool logged_dispatch_error            = false;
        NVSDK_NGX_Parameter* parameters       = nullptr;
        NVSDK_NGX_Handle* handle              = nullptr;
        Vector2 jitter                        = Vector2::Zero;
        wstring data_path;
        wstring library_path;
        const wchar_t* dll_dir                = nullptr;
        NVSDK_NGX_PerfQuality_Value quality   = NVSDK_NGX_PerfQuality_Value_Balanced;

        NVSDK_NGX_Resource_VK to_ngx(RHI_Texture* texture, bool read_write)
        {
            // ngx wants a 2d mip 0 view, not an array or mip chain
            void* view = nullptr;
            if (texture->GetType() == RHI_Texture_Type::Type2DArray && texture->GetRhiSrvLayer(0))
            {
                view = texture->GetRhiSrvLayer(0);
            }
            else if (texture->HasPerMipViews() && texture->GetRhiSrvMip(0))
            {
                view = texture->GetRhiSrvMip(0);
            }
            else
            {
                view = texture->GetRhiSrv();
            }

            VkImageSubresourceRange range = {};
            range.aspectMask              = texture->IsDepthFormat() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            range.levelCount              = 1;
            range.layerCount              = 1;

            return NVSDK_NGX_Create_ImageView_Resource_VK(
                static_cast<VkImageView>(view),
                static_cast<VkImage>(texture->GetRhiResource()),
                range,
                vulkan_format[rhi_format_to_index(texture->GetFormat())],
                texture->GetWidth(),
                texture->GetHeight(),
                read_write
            );
        }

        void feature_destroy()
        {
            if (handle)
            {
                NVSDK_NGX_VULKAN_ReleaseFeature(handle);
                handle = nullptr;
            }
            create_failed          = false;
            pending_gpu_init       = false;
            logged_size_reject     = false;
            logged_dispatch_error  = false;
        }

        // ngx init takes seconds (it loads and verifies the dlss dll), so it runs beside the rest of startup
        future<void> sdk_init_task;

        void sdk_wait()
        {
            if (sdk_init_task.valid())
            {
                sdk_init_task.get();
            }
        }

        void sdk_shutdown()
        {
            sdk_wait();
            feature_destroy();
            if (parameters)
            {
                NVSDK_NGX_VULKAN_DestroyParameters(parameters);
                parameters = nullptr;
            }
            if (sdk_ready)
            {
                NVSDK_NGX_VULKAN_Shutdown1(RHI_Context::device);
                sdk_ready = false;
            }
        }

        atomic<bool> logged_drs_override = false;

        void NVSDK_CONV ngx_log_callback(const char* message, NVSDK_NGX_Logging_Level level, NVSDK_NGX_Feature source)
        {
            if (!message || !message[0])
            {
                return;
            }

            if (strstr(message, "Override Reported: ModelPreset") != nullptr && !logged_drs_override.exchange(true))
            {
                SP_LOG_WARNING("DLSS preset is overridden by NVIDIA App / driver profile: %s", message);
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

            NVSDK_NGX_FeatureCommonInfo info          = {};
            info.PathListInfo.Path                    = &dll_dir;
            info.PathListInfo.Length                  = 1;
            info.LoggingInfo.LoggingCallback          = ngx_log_callback;
            info.LoggingInfo.MinimumLoggingLevel      = NVSDK_NGX_LOGGING_LEVEL_ON;
            info.LoggingInfo.DisableOtherLoggingSinks = true;

            NVSDK_NGX_Result result = NVSDK_NGX_VULKAN_Init_with_ProjectID(
                RHI_VendorTechnology::dlss_project_id,
                NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                RHI_VendorTechnology::dlss_engine_version,
                data_path.c_str(),
                RHI_Context::instance,
                RHI_Context::device_physical,
                RHI_Context::device,
                vkGetInstanceProcAddr,
                vkGetDeviceProcAddr,
                &info
            );
            if (NVSDK_NGX_FAILED(result))
            {
                SP_LOG_WARNING("DLSS ngx init failed: 0x%x", static_cast<unsigned int>(result));
                return;
            }

            result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&parameters);
            if (NVSDK_NGX_FAILED(result) || !parameters)
            {
                SP_LOG_WARNING("DLSS capability parameters failed: 0x%x", static_cast<unsigned int>(result));
                NVSDK_NGX_VULKAN_Shutdown1(RHI_Context::device);
                parameters = nullptr;
                return;
            }

            unsigned int available    = 0;
            unsigned int needs_driver = 0;
            int init_result           = 0;
            NVSDK_NGX_Parameter_GetUI(parameters, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
            NVSDK_NGX_Parameter_GetUI(parameters, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_driver);
            NVSDK_NGX_Parameter_GetI(parameters, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &init_result);
            if (!available)
            {
                SP_LOG_WARNING("DLSS super sampling unavailable, needs_driver=%u, init_result=0x%x", needs_driver, static_cast<unsigned int>(init_result));
                NVSDK_NGX_VULKAN_DestroyParameters(parameters);
                NVSDK_NGX_VULKAN_Shutdown1(RHI_Context::device);
                parameters = nullptr;
                return;
            }

            sdk_ready = true;
        }

        uint32_t feature_in_width             = 0;
        uint32_t feature_in_height            = 0;
        int32_t active_preset                 = -1;
        TConsoleVar<int32_t> cvar_dlss_preset("r.dlss_preset", -1, "DLSS render preset override (-1 auto, 0 default, 5 E/CNN, 10 J, 11 K, 12 L, 13 M)");

        void set_dlss4_presets()
        {
            const int32_t override_preset = cvar_dlss_preset.GetValue();
            if (override_preset >= 0)
            {
                const unsigned int preset = static_cast<unsigned int>(override_preset);
                NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,             preset);
                NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,          preset);
                NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,         preset);
                NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,     preset);
                NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,      preset);
                NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, preset);
                active_preset = override_preset;
                return;
            }
            const unsigned int preset_quality = static_cast<unsigned int>(NVSDK_NGX_DLSS_Hint_Render_Preset_K);
            const unsigned int preset_perf    = static_cast<unsigned int>(NVSDK_NGX_DLSS_Hint_Render_Preset_M);
            const unsigned int preset_ultra   = static_cast<unsigned int>(NVSDK_NGX_DLSS_Hint_Render_Preset_L);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,             preset_quality);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,          preset_quality);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,         preset_quality);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,     preset_quality);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,      preset_perf);
            NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, preset_ultra);
            active_preset = -1;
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

        void query_mode_ranges(uint32_t output_width, uint32_t output_height)
        {
            sdk_wait();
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

            float scale_min = numeric_limits<float>::max();
            for (const mode_range_t& range : mode_ranges)
            {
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

        void feature_create(VkCommandBuffer cmd)
        {
            sdk_wait();
            if (!sdk_ready || handle || create_failed || !cmd || common::resolution_render_max_width == 0)
            {
                return;
            }

            const bool dynamic_res = cvar_dynamic_resolution.GetValue();
            const uint32_t in_w = dynamic_res ? common::resolution_render_max_width  : common::resolution_render_width;
            const uint32_t in_h = dynamic_res ? common::resolution_render_max_height : common::resolution_render_height;
            query_mode_ranges(common::resolution_output_width, common::resolution_output_height);
            set_dlss4_presets();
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

            NVSDK_NGX_Result result = NGX_VULKAN_CREATE_DLSS_EXT1(RHI_Context::device, cmd, 1, 1, &handle, parameters, &create);
            if (NVSDK_NGX_FAILED(result))
            {
                SP_LOG_WARNING("DLSS feature creation failed: 0x%x", static_cast<unsigned int>(result));
                handle        = nullptr;
                create_failed = true;
                return;
            }

            pending_gpu_init = true;
        }
    }

    namespace nvidia
    {
        // one nrd instance per preset, sharing reblur and 5 sigma in one pool overflows the descriptor sets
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
            resource.vk.image  = reinterpret_cast<VKNonDispatchableHandle>(texture->GetRhiResource());
            resource.vk.format = static_cast<VKEnum>(vulkan_format[rhi_format_to_index(texture->GetFormat())]);
            // engine parks images in general, nrd descriptors must match or draws hit vuid 09600
            resource.state = storage
                ? nri::AccessLayoutStage{ nri::AccessBits::SHADER_RESOURCE_STORAGE, nri::Layout::GENERAL, nri::StageBits::COMPUTE_SHADER }
                : nri::AccessLayoutStage{ nri::AccessBits::SHADER_RESOURCE, nri::Layout::GENERAL, nri::StageBits::COMPUTE_SHADER };
            resource.userArg   = texture;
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

        bool pool_create(nrd_pool& pool, uint32_t resource_width, uint32_t resource_height, Nrd_Preset preset)
        {
            pool_destroy(pool);

            if (!RHI_Context::device || !RHI_Context::instance || !RHI_Context::device_physical || resource_width == 0 || resource_height == 0)
            {
                return false;
            }

            const nrd::LibraryDesc* library_desc = nrd::GetLibraryDesc();

            nri::QueueFamilyVKDesc queue_family = {};
            queue_family.queueNum    = 1;
            queue_family.queueType   = preset == Nrd_Preset::Reference ? nri::QueueType::GRAPHICS : nri::QueueType::COMPUTE;
            queue_family.familyIndex = RHI_Device::GetQueueIndex(preset == Nrd_Preset::Reference ? RHI_Queue_Type::Graphics : RHI_Queue_Type::Compute);

            nri::DeviceCreationVKDesc device_desc = {};
            device_desc.vkInstance       = RHI_Context::instance;
            device_desc.vkDevice         = RHI_Context::device;
            device_desc.vkPhysicalDevice = RHI_Context::device_physical;
            device_desc.queueFamilies    = &queue_family;
            device_desc.queueFamilyNum   = 1;
            device_desc.minorVersion     = 3;
            device_desc.vkBindingOffsets.sRegister = library_desc->spirvBindingOffsets.samplerOffset;
            device_desc.vkBindingOffsets.tRegister = library_desc->spirvBindingOffsets.textureOffset;
            device_desc.vkBindingOffsets.bRegister = library_desc->spirvBindingOffsets.constantBufferOffset;
            device_desc.vkBindingOffsets.uRegister = library_desc->spirvBindingOffsets.storageTextureAndBufferOffset;

            nrd::DenoiserDesc denoisers[5];
            uint32_t denoiser_count = 1;
            denoisers[0]            = { nrd_common::id_gi, nrd::Denoiser::RELAX_DIFFUSE_SPECULAR };
            const char* pool_name   = "NRD_GI";
            if (preset == Nrd_Preset::Reflections)
            {
                denoisers[0] = { nrd_common::id_reflections, nrd::Denoiser::REBLUR_SPECULAR };
                pool_name    = "NRD_Reflections";
            }
            else if (preset == Nrd_Preset::Reference)
            {
                denoisers[0] = { nrd_common::id_gi, nrd::Denoiser::RELAX_DIFFUSE_SPECULAR };
                pool_name = "NRD_Reference";
            }
            else if (preset == Nrd_Preset::Shadows)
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
            instance_desc.denoisers    = denoisers;
            instance_desc.denoisersNum = denoiser_count;

            nrd::IntegrationCreationDesc integration_desc = {};
            strncpy_s(integration_desc.name, pool_name, _TRUNCATE);
            integration_desc.queuedFrameNum                       = 3;
            integration_desc.enableWholeLifetimeDescriptorCaching = false;
            integration_desc.autoWaitForIdle                      = true;
            integration_desc.resourceWidth                        = static_cast<uint16_t>(resource_width);
            integration_desc.resourceHeight                       = static_cast<uint16_t>(resource_height);

            if (pool.integration.RecreateVK(integration_desc, instance_desc, device_desc) != nrd::Result::SUCCESS)
            {
                SP_LOG_WARNING("NRD recreate failed");
                return false;
            }

            pool.width       = resource_width;
            pool.height      = resource_height;
            pool.initialized = true;
            return true;
        }

        nrd_pool& pool_for_preset(Nrd_Preset preset, uint32_t eye)
        {
            if (preset == Nrd_Preset::Gi)
            {
                return pool_gi;
            }

            if (preset == Nrd_Preset::Reflections)
            {
                return eye == 1 ? pool_reflections_right : pool_reflections;
            }

            return preset == Nrd_Preset::Reference ? pool_reference : pool_shadows;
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
            FfxApiResource result       = {};
            result.resource             = texture->GetRhiResource();
            result.state                = output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
            result.description.type     = FFX_API_RESOURCE_TYPE_TEXTURE2D;
            result.description.format   = to_ffx_format(texture->GetFormat());
            result.description.width    = texture->GetWidth();
            result.description.height   = texture->GetHeight();
            result.description.depth    = 1;
            result.description.mipCount = 1;
            result.description.usage    = output ? FFX_API_RESOURCE_USAGE_UAV : (texture->IsDepthStencilFormat() ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : FFX_API_RESOURCE_USAGE_READ_ONLY);
            return result;
        }

        // the ml provider requires shader read only inputs, engine textures otherwise stay in general,
        // so these temporary layouts live entirely inside the external pass
        void transition_inputs(RHI_CommandList* cmd, initializer_list<RHI_Texture*> inputs, bool restore)
        {
            vector<VkImageMemoryBarrier> barriers;
            for (RHI_Texture* texture : inputs)
            {
                VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                barrier.srcAccessMask        = restore ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                barrier.dstAccessMask        = restore ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT;
                barrier.oldLayout            = restore ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                barrier.newLayout            = restore ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                barrier.srcQueueFamilyIndex  = VK_QUEUE_FAMILY_IGNORED;
                barrier.dstQueueFamilyIndex  = VK_QUEUE_FAMILY_IGNORED;
                barrier.image                = static_cast<VkImage>(texture->GetRhiResource());
                barrier.subresourceRange     = { static_cast<VkImageAspectFlags>(texture->IsDepthStencilFormat() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1 };
                barriers.push_back(barrier);
            }
            vkCmdPipelineBarrier(static_cast<VkCommandBuffer>(cmd->GetRhiResource()), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, static_cast<uint32_t>(barriers.size()), barriers.data());
        }

        bool load()
        {
            if (!load_attempted)
            {
                load_attempted = true;
                module         = LoadLibraryW(L"amd_fidelityfx_loader_vk.dll");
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
    #endif // _WIN32

    void RHI_VendorTechnology::Initialize()
    {
    #ifdef _WIN32
        dlss::sdk_init_task = async(launch::async, dlss::sdk_init);
    #endif
    }

    void RHI_VendorTechnology::Shutdown()
    {
    #ifdef _WIN32
        amd::shutdown();
        intel::context_destroy();
        dlss::sdk_shutdown();
        nvidia::context_destroy();
    #endif
    }

    void RHI_VendorTechnology::Tick(Cb_Frame* cb_frame, const Vector2& resolution_render, const Vector2& resolution_output, const float resolution_scale)
    {
    #ifdef _WIN32
        common::cb_frame         = cb_frame;
        common::resolution_scale = resolution_scale;

        // update per-frame scaled render dimensions (used by dispatch)
        common::resolution_render_width  = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution_render.x), resolution_scale);
        common::resolution_render_height = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution_render.y), resolution_scale);

        // check if the base (unscaled) render or output resolution changed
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
            intel::context_create();
            dlss::feature_destroy();
            common::reset_history = true;
            nvidia::request_history_reset();
            nvidia::context_destroy();
        }
        else if (dlss::handle && (dlss::active_preset != dlss::cvar_dlss_preset.GetValue() ||
                                  !dlss::mode_accepts(dlss::feature_mode, common::resolution_render_width, common::resolution_render_height) ||
                                  (!cvar_dynamic_resolution.GetValue() && (dlss::feature_in_width != common::resolution_render_width || dlss::feature_in_height != common::resolution_render_height))))
        {
            // the preset changed, the resolution scale changed (when drs is off), or the subrect left the feature mode range
            RHI_Device::QueueWaitAll();
            dlss::feature_destroy();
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
            ffxCreateBackendVKDesc backend = {};
            backend.header.type            = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
            backend.deviceContext          = { RHI_Context::device, RHI_Context::device_physical, vkGetDeviceProcAddr };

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
            cmd->PrepareForExternalRead(input);
        }
        cmd->PrepareForExternalWrite(output);
        cmd->FlushBarriers();
        amd::transition_inputs(cmd, { color, depth, velocity, reactive }, false);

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
        amd::transition_inputs(cmd, { color, depth, velocity, reactive }, true);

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
        const uint32_t render_width  = static_cast<uint32_t>(resolution_render.x);
        const uint32_t render_height = static_cast<uint32_t>(resolution_render.y);
        const intel::input_range_t& range = intel::query_input_range(render_width, render_height, static_cast<uint32_t>(resolution_output.x), static_cast<uint32_t>(resolution_output.y));
        return range.valid ? common::get_resolution_scale_min(range.min_width, range.min_height, render_width, render_height) : 0.0f;
    #else
        return 0.0f;
    #endif
    }

    bool RHI_VendorTechnology::DLSS_IsReady()
    {
    #ifdef _WIN32
        return !dlss::sdk_init_task.valid() || dlss::sdk_init_task.wait_for(chrono::seconds(0)) == future_status::ready;
    #else
        return true;
    #endif
    }

    float RHI_VendorTechnology::DLSS_GetResolutionScaleMin(const Vector2& resolution_render, const Vector2& resolution_output)
    {
    #ifdef _WIN32
        if (!DLSS_IsReady())
        {
            return 0.0f;
        }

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
        if (!DLSS_IsReady())
        {
            return false;
        }

        return dlss::sanitize_render_resolution(width, height, output_width, output_height);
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
    
        // static storage for halton points and index
        static vector<pair<float, float>> halton_points;
        static size_t halton_index = 0;

        // restart the sequence whenever history is wiped so the first accumulated frame
        // samples a known sub-pixel position rather than continuing from an arbitrary phase
        if (common::reset_history)
        {
            halton_index = 0;
        }

        // generate halton points (bases 2 and 3, start index 1) if not already done
        if (halton_points.empty())
        {
            const uint32_t xess_sample_limit = 96;

            uint32_t base_x      = 2;
            uint32_t base_y      = 3;
            uint32_t start_index = 1;
            halton_points.reserve(xess_sample_limit);
            for (uint32_t i = start_index; i < start_index + xess_sample_limit; ++i)
            {
                // generate x and y in [0, 1], shift to [-0.5, 0.5] for pixel space
                float jitter_x = get_corput(i, base_x) - 0.5f;
                float jitter_y = get_corput(i, base_y) - 0.5f;
                halton_points.emplace_back(jitter_x, jitter_y);
            }
        }
    
        // get the current jitter sample (pixel space, [-0.5, 0.5])
        auto jitter  = halton_points[halton_index];

        // this is for xessVKExecute which expects [-0.5, 0.5] jitter
        intel::jitter.x = jitter.first;
        intel::jitter.y = jitter.second;

        // write scaled jitter for projection matrix
        *x =  2.0f * jitter.first  / static_cast<float>(common::resolution_render_width);
        *y = -2.0f * jitter.second / static_cast<float>(common::resolution_render_height);

        // advance to the next sample, cycling back to 0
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
            return false;
        }

        const intel::input_range_t& range = intel::query_input_range(
            common::resolution_render_max_width,
            common::resolution_render_max_height,
            common::resolution_output_width,
            common::resolution_output_height
        );
        if (range.valid && (common::resolution_render_width < range.min_width || common::resolution_render_height < range.min_height))
        {
            return false;
        }

        cmd_list->PrepareForExternalRead(tex_reactive);
        cmd_list->PrepareForExternalRead(tex_color);
        cmd_list->PrepareForExternalRead(tex_velocity);
        cmd_list->PrepareForExternalRead(tex_depth);
        cmd_list->PrepareForExternalWrite(tex_output);
        RHI_CommandList::RenderPassEnd();
        cmd_list->FlushBarriers();

        intel::params_execute.colorTexture               = intel::to_xess_image_view(tex_color);
        intel::params_execute.depthTexture               = intel::to_xess_image_view(tex_depth);
        intel::params_execute.velocityTexture            = intel::to_xess_image_view(tex_velocity);
        intel::params_execute.outputTexture              = intel::to_xess_image_view(tex_output);
        intel::params_execute.exposureScaleTexture       = {}; // ignored, autoexposure flag is set
        intel::params_execute.responsivePixelMaskTexture = intel::to_xess_image_view(tex_reactive);
        intel::params_execute.jitterOffsetX              = intel::jitter.x;
        intel::params_execute.jitterOffsetY              = intel::jitter.y;
        intel::params_execute.exposureScale              = intel::exposure_scale;
        intel::params_execute.inputWidth                 = common::resolution_render_width;
        intel::params_execute.inputHeight                = common::resolution_render_height;
        intel::params_execute.inputColorBase             = { 0, 0 };
        intel::params_execute.inputMotionVectorBase      = { 0, 0 };
        intel::params_execute.inputDepthBase             = { 0, 0 };
        intel::params_execute.inputResponsiveMaskBase    = { 0, 0 };
        intel::params_execute.outputColorBase            = { 0, 0 };
        intel::params_execute.reserved0                  = { 0, 0 };

        intel::params_execute.resetHistory = common::reset_history;
        common::reset_history              = false;

        _xess_result_t result = xessVKExecute(intel::context, static_cast<VkCommandBuffer>(cmd_list->GetRhiResource()), &intel::params_execute);
        if (result != XESS_RESULT_SUCCESS)
        {
            SP_LOG_WARNING("XeSS dispatch failed with result %d", static_cast<int>(result));
        }
        cmd_list->AdoptComputeShaderResource(tex_reactive);
        cmd_list->AdoptComputeShaderResource(tex_color);
        cmd_list->AdoptComputeShaderResource(tex_velocity);
        cmd_list->AdoptComputeShaderResource(tex_depth);
        cmd_list->AdoptUnorderedAccess(tex_output);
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
        dlss::sdk_wait();
        if (!dlss::sdk_ready || !cmd_list)
        {
            return false;
        }

        // Feature creation records transfer commands as well as compute work.
        // End rendering before entering the SDK, including its first-frame initialization.
        RHI_CommandList::RenderPassEnd();
        cmd_list->FlushBarriers();
        VkCommandBuffer vk_cmd = static_cast<VkCommandBuffer>(cmd_list->GetRhiResource());
        dlss::feature_create(vk_cmd);
        if (!dlss::handle)
        {
            return false;
        }

        // createfeature gpu work must finish before evaluate, skip this frame
        if (dlss::pending_gpu_init)
        {
            dlss::pending_gpu_init = false;
            common::reset_history  = true;
            return false;
        }

        cmd_list->PrepareForExternalRead(tex_color);
        cmd_list->PrepareForExternalRead(tex_velocity);
        cmd_list->PrepareForExternalRead(tex_depth);
        if (tex_bias)
        {
            cmd_list->PrepareForExternalRead(tex_bias);
        }
        cmd_list->PrepareForExternalWrite(tex_output);
        RHI_CommandList::RenderPassEnd();
        cmd_list->FlushBarriers();

        NVSDK_NGX_Resource_VK color    = dlss::to_ngx(tex_color, false);
        NVSDK_NGX_Resource_VK depth    = dlss::to_ngx(tex_depth, false);
        NVSDK_NGX_Resource_VK velocity = dlss::to_ngx(tex_velocity, false);
        NVSDK_NGX_Resource_VK output   = dlss::to_ngx(tex_output, true);
        NVSDK_NGX_Resource_VK bias     = {};

        const float render_w = static_cast<float>(common::resolution_render_width);
        const float render_h = static_cast<float>(common::resolution_render_height);

        NVSDK_NGX_VK_DLSS_Eval_Params eval    = {};
        eval.Feature.pInColor                 = &color;
        eval.Feature.pInOutput                = &output;
        eval.pInDepth                         = &depth;
        eval.pInMotionVectors                 = &velocity;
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
            bias = dlss::to_ngx(tex_bias, false);
            eval.pInBiasCurrentColorMask = &bias;
        }
        if (common::cb_frame)
        {
            eval.InFrameTimeDeltaInMsec = common::cb_frame->delta_time * 1000.0f;
        }

        common::reset_history = false;

        NVSDK_NGX_Result result = NGX_VULKAN_EVALUATE_DLSS_EXT(vk_cmd, dlss::handle, dlss::parameters, &eval);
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

    // metalfx is apple only
    float RHI_VendorTechnology::MetalFx_GetResolutionScaleMin(const Vector2& resolution_render, const Vector2& resolution_output)
    {
        return 0.0f;
    }

    bool RHI_VendorTechnology::MetalFx_Dispatch(RHI_Texture* tex_color, RHI_Texture* tex_depth, RHI_Texture* tex_velocity, RHI_Texture* tex_output)
    {
        return false;
    }

    bool RHI_VendorTechnology::NRD_Dispatch(
        Nrd_Preset preset,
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

        if (preset == Nrd_Preset::Shadows && (!light_direction || !tex_translucency))
        {
            return false;
        }

        nvidia::nrd_pool& pool = nvidia::pool_for_preset(preset, eye);
        const uint32_t width  = tex_mv->GetWidth();
        const uint32_t height = tex_mv->GetHeight();
        if (!pool.initialized || pool.width != width || pool.height != height)
        {
            RHI_Device::QueueWaitAll();
            if (!nvidia::pool_create(pool, width, height, preset))
            {
                return false;
            }
            pool.reset_history = true;
        }

        const bool has_specular = preset == Nrd_Preset::Gi || preset == Nrd_Preset::Reference;
        if (has_specular)
        {
            if (!tex_specular_in || !tex_specular_out)
                return false;
            cmd_list->PrepareForExternalRead(tex_specular_in);
            cmd_list->PrepareForExternalWrite(tex_specular_out);
        }

        // NRD dispatches outside our resource tracker. A GENERAL-to-GENERAL
        // layout request does not make the packing shader's writes visible.
        cmd_list->PrepareForExternalRead(tex_mv);
        cmd_list->PrepareForExternalRead(tex_normal_roughness);
        cmd_list->PrepareForExternalRead(tex_view_z);
        cmd_list->PrepareForExternalRead(tex_signal_in);
        if (preset == Nrd_Preset::Shadows)
        {
            cmd_list->PrepareForExternalRead(tex_translucency);
        }
        cmd_list->PrepareForExternalWrite(tex_signal_out);
        RHI_CommandList::RenderPassEnd();
        cmd_list->FlushBarriers();

        const uint32_t engine_frame = common::cb_frame->frame;
        if (pool.last_frame_index != engine_frame)
        {
            pool.integration.NewFrame();
            pool.last_frame_index = engine_frame;
        }

        const bool already_set = pool.last_settings_frame == engine_frame;
        const bool reset_history = preset == Nrd_Preset::Reference
            ? pool.reset_history
            : nrd_common::resolve_history_reset(pool.reset_history, engine_frame, pool.last_settings_frame);
        if (preset == Nrd_Preset::Reference)
        {
            pool.last_settings_frame = engine_frame;
        }
        pool.reset_history = false;

        // setcommonsettings once per pool per frame, nrd integration asserts frameindex advances by 1
        if (!already_set || reset_history || preset == Nrd_Preset::Reference)
        {
            const uint32_t rect_width = preset == Nrd_Preset::Gi
                ? nrd_common::get_gi_rect_dimension(width, common::cb_frame->resolution_render.x, common::cb_frame->resolution_scale)
                : preset == Nrd_Preset::Reference ? width : RHI_Device::ScaleDimension(width, common::resolution_scale);
            const uint32_t rect_height = preset == Nrd_Preset::Gi
                ? nrd_common::get_gi_rect_dimension(height, common::cb_frame->resolution_render.y, common::cb_frame->resolution_scale)
                : preset == Nrd_Preset::Reference ? height : RHI_Device::ScaleDimension(height, common::resolution_scale);
            const bool has_prev        = pool.rect_width_prev != 0 && pool.rect_height_prev != 0 && !reset_history && preset != Nrd_Preset::Reference;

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

        if (preset == Nrd_Preset::Gi)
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
        else if (preset == Nrd_Preset::Reference)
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
        else if (preset == Nrd_Preset::Reflections)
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

        nri::CommandBufferVKDesc cmd_desc = {};
        cmd_desc.vkCommandBuffer = cmd_list->GetRhiResource();
        cmd_desc.queueType       = preset == Nrd_Preset::Reference ? nri::QueueType::GRAPHICS : nri::QueueType::COMPUTE;

        const nrd::Identifier denoisers[] = { denoiser_id };
        pool.integration.DenoiseVK(denoisers, 1, cmd_desc, snapshot);
        cmd_list->AdoptComputeShaderResource(tex_mv);
        cmd_list->AdoptComputeShaderResource(tex_normal_roughness);
        cmd_list->AdoptComputeShaderResource(tex_view_z);
        cmd_list->AdoptComputeShaderResource(tex_signal_in);
        if (preset == Nrd_Preset::Shadows)
        {
            cmd_list->AdoptComputeShaderResource(tex_translucency);
        }
        if (has_specular)
        {
            cmd_list->AdoptComputeShaderResource(tex_specular_in);
            cmd_list->AdoptUnorderedAccess(tex_specular_out);
        }
        cmd_list->AdoptUnorderedAccess(tex_signal_out);
        cmd_list->restore_after_external_pass();
        return true;
    #else
        return false;
    #endif
    }
}
