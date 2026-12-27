/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =======================
#include "pch.h"
#ifdef _WIN32
#include "frame_generation_backend.h"
#include "../device.h"
#include "../../display/display.h"
SP_WARNINGS_OFF
// amd's loader checks PLATFORM_WINDOWS rather than the compiler's _WIN32
#define PLATFORM_WINDOWS
#include <api/include/ffx_api_loader.h>
#undef PLATFORM_WINDOWS
#include <framegeneration/include/ffx_framegeneration.h>
#include <framegeneration/include/dx12/ffx_api_framegeneration_dx12.h>
SP_WARNINGS_ON
//==================================

// fsr frame generation, the runtime picks fsr 4 on supported radeon gpus and fsr 3.1 elsewhere
namespace spartan::frame_generation_d3d12::fsr
{
    struct ContextParams
    {
        uint32_t display_width  = 0;
        uint32_t display_height = 0;
        uint32_t render_width   = 0;
        uint32_t render_height  = 0;
        RHI_Format format       = RHI_Format::Max;

        bool operator==(const ContextParams& other) const = default;
    };

    uint32_t to_ffx_format(const RHI_Format format)
    {
        // depth resources are typeless, so the format comes from the engine
        return format == RHI_Format::D32_Float ? FFX_API_SURFACE_FORMAT_R32_FLOAT : ffxApiGetSurfaceFormatDX12(d3d12_format[rhi_format_to_index(format)]);
    }

    FfxApiResource to_ffx_resource(ID3D12Resource* resource, const RHI_Format format)
    {
        FfxApiResource result     = ffxApiGetResourceDX12(resource, FFX_API_RESOURCE_STATE_COMMON);
        result.description.format = to_ffx_format(format);
        return result;
    }

    class FsrBackend final : public Backend
    {
        HMODULE module               = nullptr;
        ffxFunctions ffx             = {};
        ffxContext context_swapchain = nullptr;
        ffxContext context           = nullptr;
        IDXGISwapChain4* swapchain   = nullptr;
        ContextParams created;
        uint64_t frame_id            = 0;
        bool enabled                 = false;
        bool prepared                = false;
        bool logged_create_error     = false;

        // the generation callback can run on the runtime's own thread, so it only reads these
        std::atomic<uint32_t> transfer_function = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        std::atomic<bool> reset_history         = true;
        std::atomic<bool> logged_dispatch_error = false;

        static ffxReturnCode_t generate(ffxDispatchDescFrameGeneration* params, void* user_context)
        {
            FsrBackend& self                   = *static_cast<FsrBackend*>(user_context);
            params->backbufferTransferFunction = self.transfer_function.load(std::memory_order_relaxed);
            params->minMaxLuminance[0]         = 0.0f;
            params->minMaxLuminance[1]         = Display::GetLuminanceMax();
            params->reset                      = self.reset_history.exchange(false, std::memory_order_relaxed);

            const ffxReturnCode_t result = self.ffx.Dispatch(&self.context, &params->header);
            if (result == FFX_API_RETURN_OK)
            {
                RHI_FrameGeneration::OnFramesGenerated(params->numGeneratedFrames);
            }
            else
            {
                self.log_dispatch_error("generation", result);
            }
            return result;
        }

        void log_dispatch_error(const char* step, const ffxReturnCode_t result)
        {
            if (!logged_dispatch_error.exchange(true))
            {
                SP_LOG_WARNING("FSR frame generation: %s failed (%u)", step, static_cast<uint32_t>(result));
            }
        }

        void configure(ID3D12Resource* hudless, const RHI_Format format, const math::Rectangle& rect)
        {
            // disabling an already disabled context can still wait on the present queue
            const bool enable = hudless != nullptr;
            if (!context || (!enable && !enabled))
            {
                return;
            }

            ffxConfigureDescFrameGeneration config    = {};
            config.header.type                        = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            config.swapChain                          = swapchain;
            config.frameGenerationCallback            = enable ? generate : nullptr;
            config.frameGenerationCallbackUserContext = enable ? this : nullptr;
            config.frameGenerationEnabled             = enable;
            config.allowAsyncWorkloads                = false;
            config.HUDLessColor                       = enable ? to_ffx_resource(hudless, format) : FfxApiResource{};
            config.generationRect.left                = static_cast<int32_t>(rect.x);
            config.generationRect.top                 = static_cast<int32_t>(rect.y);
            config.generationRect.width               = static_cast<int32_t>(rect.width);
            config.generationRect.height              = static_cast<int32_t>(rect.height);
            config.frameID                            = frame_id;

            const ffxReturnCode_t result = ffx.Configure(&context, &config.header);
            if (result == FFX_API_RETURN_OK)
            {
                enabled = enable;
            }
            else
            {
                log_dispatch_error("configure", result);
            }
        }

        void destroy_context()
        {
            if (!context)
            {
                return;
            }

            configure(nullptr, RHI_Format::Max, math::Rectangle());
            ffx.DestroyContext(&context, nullptr);
            context       = nullptr;
            enabled       = false;
            prepared      = false;
            reset_history = true;
        }

        bool create_context(const ContextParams& params)
        {
            ffxCreateBackendDX12Desc backend_desc = {};
            backend_desc.header.type              = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend_desc.device                   = RHI_Context::device;

            ffxCreateContextDescFrameGenerationVersion version_desc = {};
            version_desc.header.type                                = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
            version_desc.header.pNext                               = &backend_desc.header;
            version_desc.version                                    = FFX_FRAMEGENERATION_VERSION;

            const bool hdr                           = params.format != RHI_Format::R8G8B8A8_Unorm;
            ffxCreateContextDescFrameGeneration desc = {};
            desc.header.type                         = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
            desc.header.pNext                        = &version_desc.header;
            desc.flags                               = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | (hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0);
            desc.displaySize                         = { params.display_width, params.display_height };
            desc.maxRenderSize                       = { params.render_width, params.render_height };
            desc.backBufferFormat                    = to_ffx_format(params.format);

            const ffxReturnCode_t result = ffx.CreateContext(&context, &desc.header, nullptr);
            if (result != FFX_API_RETURN_OK)
            {
                context = nullptr;
                if (!logged_create_error)
                {
                    SP_LOG_ERROR("FSR frame generation context creation failed: %u", static_cast<uint32_t>(result));
                    logged_create_error = true;
                }
                return false;
            }

            created               = params;
            logged_create_error   = false;
            logged_dispatch_error = false;
            reset_history         = true;
            transfer_function     = hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;

            ffxQueryGetProviderVersion provider = {};
            provider.header.type                = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            const bool named                    = ffx.Query(&context, &provider.header) == FFX_API_RETURN_OK && provider.versionName;
            SP_LOG_INFO("FSR frame generation is running, x2, provider %s", named ? provider.versionName : "unknown");
            return true;
        }

    public:
        bool load() override
        {
            module = LoadLibraryExW((get_library_directory() / L"amd_fidelityfx_framegeneration_dx12.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (module)
            {
                ffxLoadFunctions(&ffx, module);
            }

            if (!module || !ffx.CreateContext || !ffx.DestroyContext || !ffx.Configure || !ffx.Query || !ffx.Dispatch)
            {
                SP_LOG_WARNING("FSR frame generation is unavailable, amd_fidelityfx_framegeneration_dx12.dll did not load (windows error %lu), run the setup to download it", GetLastError());
                return false;
            }

            SP_LOG_INFO("FSR frame generation runtime loaded (amd_fidelityfx_framegeneration_dx12.dll)");
            return true;
        }

        IDXGISwapChain3* create_swapchain(const SwapchainRequest& request) override
        {
            DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_desc = {};
            fullscreen_desc.Windowed                        = TRUE;

            ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version_desc = {};
            version_desc.header.type                                             = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
            version_desc.version                                                 = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;

            ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 desc = {};
            desc.header.type                                             = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
            desc.header.pNext                                            = &version_desc.header;
            desc.swapchain                                               = &swapchain;
            desc.hwnd                                                    = request.hwnd;
            desc.desc                                                    = request.desc;
            desc.fullscreenDesc                                          = &fullscreen_desc;
            desc.dxgiFactory                                             = request.factory;
            desc.gameQueue                                               = request.queue;

            const ffxReturnCode_t result = ffx.CreateContext(&context_swapchain, &desc.header, nullptr);
            if (result != FFX_API_RETURN_OK || !swapchain)
            {
                SP_LOG_ERROR("FSR frame generation swapchain creation failed: %u", static_cast<uint32_t>(result));
                context_swapchain = nullptr;
                swapchain         = nullptr;
                return nullptr;
            }

            frame_id = 0;
            return swapchain;
        }

        void destroy_swapchain(IDXGISwapChain3*) override
        {
            destroy_context();
            swapchain->Release();
            swapchain = nullptr;
            ffx.DestroyContext(&context_swapchain, nullptr);
            context_swapchain = nullptr;
        }

        void before_resize() override
        {
            destroy_context();
        }

        bool prepare(const FrameInputs& inputs) override
        {
            const ContextParams params{ inputs.display_width, inputs.display_height, inputs.render_width_max, inputs.render_height_max, inputs.display_format };
            if (context && !(params == created))
            {
                RHI_Device::QueueWaitAll();
                destroy_context();
            }

            if (!context && !create_context(params))
            {
                return false;
            }

            frame_id++;
            if (inputs.reset)
            {
                reset_history = true;
            }

            ffxDispatchDescFrameGenerationPrepareV2 desc = {};
            desc.header.type                             = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
            desc.frameID                                 = frame_id;
            desc.commandList                             = inputs.cmd_list;
            desc.renderSize                              = { inputs.render_width, inputs.render_height };
            desc.jitterOffset                            = { inputs.jitter.x, inputs.jitter.y };
            desc.motionVectorScale                       = { inputs.velocity_to_uv.x * static_cast<float>(inputs.render_width), inputs.velocity_to_uv.y * static_cast<float>(inputs.render_height) };
            desc.frameTimeDelta                          = inputs.delta_time_ms;
            desc.reset                                   = reset_history.load(std::memory_order_relaxed);
            // reverse z, ffx takes the plane that maps to depth 0 as near
            desc.cameraNear                              = inputs.far_plane;
            desc.cameraFar                               = inputs.near_plane;
            desc.cameraFovAngleVertical                  = inputs.fov_vertical;
            desc.viewSpaceToMetersFactor                 = 1.0f;
            desc.depth                                   = to_ffx_resource(inputs.depth, inputs.depth_format);
            desc.motionVectors                           = to_ffx_resource(inputs.velocity, inputs.velocity_format);
            memcpy(desc.cameraPosition, &inputs.position, sizeof(desc.cameraPosition));
            memcpy(desc.cameraUp, &inputs.up, sizeof(desc.cameraUp));
            memcpy(desc.cameraRight, &inputs.right, sizeof(desc.cameraRight));
            memcpy(desc.cameraForward, &inputs.forward, sizeof(desc.cameraForward));

            const ffxReturnCode_t result = ffx.Dispatch(&context, &desc.header);
            prepared                     = result == FFX_API_RETURN_OK;
            if (!prepared)
            {
                log_dispatch_error("prepare", result);
            }
            return prepared;
        }

        void end_frame(ID3D12Resource* hudless, const RHI_Format format, const math::Rectangle& rect) override
        {
            configure(prepared ? hudless : nullptr, format, rect);
            prepared = false;
        }
    };
}

namespace spartan::frame_generation_d3d12
{
    Backend& get_fsr()
    {
        static fsr::FsrBackend backend;
        return backend;
    }
}
#endif
