/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =======================
#include "pch.h"
#ifdef _WIN32
#include "frame_generation_backend.h"
SP_WARNINGS_OFF
#include <xess_fg/xefg_swapchain_d3d12.h>
#include <xell/xell_d3d12.h>
SP_WARNINGS_ON
//==================================

// xess frame generation, xe low latency comes with it because the swapchain needs its frame markers
namespace spartan::frame_generation_d3d12::xefg
{
    void log_message(const char* message, xefg_swapchain_logging_level_t, void*)
    {
        if (message)
        {
            SP_LOG_WARNING("XeSS frame generation: %s", message);
        }
    }

    class XessBackend final : public Backend
    {
        decltype(&xefgSwapChainD3D12CreateContext) fg_create                 = nullptr;
        decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) fg_init           = nullptr;
        decltype(&xefgSwapChainD3D12GetSwapChainPtr) fg_get_swapchain        = nullptr;
        decltype(&xefgSwapChainD3D12TagFrameResource) fg_tag                 = nullptr;
        decltype(&xefgSwapChainTagFrameConstants) fg_constants               = nullptr;
        decltype(&xefgSwapChainSetEnabled) fg_set_enabled                    = nullptr;
        decltype(&xefgSwapChainSetPresentId) fg_set_present_id               = nullptr;
        decltype(&xefgSwapChainGetLastPresentStatus) fg_get_status           = nullptr;
        decltype(&xefgSwapChainSetLoggingCallback) fg_set_logging            = nullptr;
        decltype(&xefgSwapChainDestroy) fg_destroy                           = nullptr;
        decltype(&xefgSwapChainSetLatencyReduction) fg_set_latency           = nullptr;
        decltype(&xefgSwapChainSetUiCompositionState) fg_set_ui_composition  = nullptr;
        decltype(&xellD3D12CreateContext) ll_create                          = nullptr;
        decltype(&xellDestroyContext) ll_destroy                             = nullptr;
        decltype(&xellSetSleepMode) ll_set_sleep_mode                        = nullptr;
        decltype(&xellSleep) ll_sleep                                        = nullptr;
        decltype(&xellAddMarkerData) ll_mark                                 = nullptr;

        xefg_swapchain_handle_t context = nullptr;
        xell_context_handle_t latency   = nullptr;
        uint32_t frame_id               = 0;
        bool enabled                    = false;
        bool prepared                   = false;
        bool submitting                 = false;
        bool logged_running             = false;
        bool logged_error               = false;

        bool check(const xefg_swapchain_result_t result, const char* step)
        {
            // positive values are warnings
            if (result >= XEFG_SWAPCHAIN_RESULT_SUCCESS)
            {
                return true;
            }

            if (!logged_error)
            {
                SP_LOG_WARNING("XeSS frame generation: %s failed (%d)", step, static_cast<int>(result));
                logged_error = true;
            }
            return false;
        }

        void mark(const xell_latency_marker_type_t marker)
        {
            ll_mark(latency, frame_id, marker);
        }

        void begin_submission()
        {
            if (!submitting)
            {
                submitting = true;
                mark(XELL_SIMULATION_END);
                mark(XELL_RENDERSUBMIT_START);
            }
        }

        void set_enabled(const bool value)
        {
            if (enabled == value || !check(fg_set_enabled(context, value ? 1u : 0u), "enabling"))
            {
                return;
            }

            enabled = value;
            if (enabled && !logged_running)
            {
                logged_running = true;
                SP_LOG_INFO("XeSS frame generation is running, x2");
            }
        }

        bool tag(const xefg_swapchain_resource_type_t type, ID3D12Resource* resource, const math::Rectangle& rect, ID3D12GraphicsCommandList* cmd_list)
        {
            // a command list means the texture is reused later in the frame, so the library copies it now
            xefg_swapchain_d3d12_resource_data_t data = {};
            data.type                                 = type;
            data.validity                             = cmd_list ? XEFG_SWAPCHAIN_RV_ONLY_NOW : XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
            data.resourceBase                         = { static_cast<uint32_t>(rect.x), static_cast<uint32_t>(rect.y) };
            data.resourceSize                         = { static_cast<uint32_t>(rect.width), static_cast<uint32_t>(rect.height) };
            data.pResource                            = resource;
            data.incomingState                        = D3D12_RESOURCE_STATE_COMMON;
            return check(fg_tag(context, cmd_list, frame_id, &data), "resource tagging");
        }

        void destroy_contexts()
        {
            // frame generation uses low latency, so low latency goes last
            if (context)
            {
                check(fg_destroy(context), "destruction");
                context = nullptr;
            }
            if (latency)
            {
                ll_destroy(latency);
                latency = nullptr;
            }
            enabled        = false;
            prepared       = false;
            logged_running = false;
        }

    public:
        bool load() override
        {
            const auto open = [](const wchar_t* name)
            {
                return LoadLibraryExW((get_library_directory() / name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            };
            const auto resolve = [](HMODULE module, auto& function, const char* name)
            {
                function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(module, name));
                return function != nullptr;
            };

            HMODULE xell = open(L"libxell.dll");
            HMODULE xefg = xell ? open(L"libxess_fg.dll") : nullptr;
            if (!xefg ||
                !resolve(xefg, fg_create, "xefgSwapChainD3D12CreateContext") ||
                !resolve(xefg, fg_init, "xefgSwapChainD3D12InitFromSwapChainDesc") ||
                !resolve(xefg, fg_get_swapchain, "xefgSwapChainD3D12GetSwapChainPtr") ||
                !resolve(xefg, fg_tag, "xefgSwapChainD3D12TagFrameResource") ||
                !resolve(xefg, fg_constants, "xefgSwapChainTagFrameConstants") ||
                !resolve(xefg, fg_set_enabled, "xefgSwapChainSetEnabled") ||
                !resolve(xefg, fg_set_present_id, "xefgSwapChainSetPresentId") ||
                !resolve(xefg, fg_get_status, "xefgSwapChainGetLastPresentStatus") ||
                !resolve(xefg, fg_set_logging, "xefgSwapChainSetLoggingCallback") ||
                !resolve(xefg, fg_destroy, "xefgSwapChainDestroy") ||
                !resolve(xefg, fg_set_latency, "xefgSwapChainSetLatencyReduction") ||
                !resolve(xefg, fg_set_ui_composition, "xefgSwapChainSetUiCompositionState") ||
                !resolve(xell, ll_create, "xellD3D12CreateContext") ||
                !resolve(xell, ll_destroy, "xellDestroyContext") ||
                !resolve(xell, ll_set_sleep_mode, "xellSetSleepMode") ||
                !resolve(xell, ll_sleep, "xellSleep") ||
                !resolve(xell, ll_mark, "xellAddMarkerData"))
            {
                SP_LOG_WARNING("XeSS frame generation is unavailable, libxess_fg.dll or libxell.dll did not load (windows error %lu), run the setup to download them", GetLastError());
                return false;
            }

            SP_LOG_INFO("XeSS frame generation runtime loaded (libxess_fg.dll)");
            return true;
        }

        IDXGISwapChain3* create_swapchain(const SwapchainRequest& request) override
        {
            const xefg_swapchain_result_t created = fg_create(RHI_Context::device, &context);
            if (created < XEFG_SWAPCHAIN_RESULT_SUCCESS)
            {
                SP_LOG_WARNING("XeSS frame generation is unavailable, %s (%d)", created == XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DRIVER ? "update the graphics driver" : "this GPU can't run it", static_cast<int>(created));
                context = nullptr;
                return nullptr;
            }
            fg_set_logging(context, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, log_message, nullptr);

            xell_sleep_params_t sleep = {};
            sleep.bLowLatencyMode     = 1;
            const xell_result_t low_latency = ll_create(RHI_Context::device, &latency);
            if (low_latency != XELL_RESULT_SUCCESS || ll_set_sleep_mode(latency, &sleep) != XELL_RESULT_SUCCESS)
            {
                SP_LOG_WARNING("XeSS frame generation is unavailable, xe low latency failed (%d)", static_cast<int>(low_latency));
                destroy_contexts();
                return nullptr;
            }

            xefg_swapchain_d3d12_init_params_t params = {};
            params.initFlags                          = XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
            params.maxInterpolatedFrames              = 1;
            params.uiMode                             = XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_HUDLESS;
            IDXGISwapChain3* swapchain                = nullptr;
            if (!check(fg_set_latency(context, latency), "latency setup") ||
                !check(fg_init(context, request.hwnd, request.desc, nullptr, request.queue, request.factory, &params), "swapchain creation") ||
                !check(fg_get_swapchain(context, IID_PPV_ARGS(&swapchain)), "swapchain access"))
            {
                destroy_contexts();
                return nullptr;
            }

            // lifts the ui from the backbuffer instead of interpolating it
            check(fg_set_ui_composition(context, XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED), "ui composition");
            return swapchain;
        }

        void destroy_swapchain(IDXGISwapChain3* swapchain) override
        {
            set_enabled(false);
            swapchain->Release();
            destroy_contexts();
        }

        void before_resize() override
        {
            set_enabled(false);
            prepared = false;
        }

        void begin_frame() override
        {
            frame_id++;
            submitting = false;
            prepared   = false;
            ll_sleep(latency, frame_id);
            mark(XELL_SIMULATION_START);
        }

        bool prepare(const FrameInputs& inputs) override
        {
            if (prepared)
            {
                return true;
            }
            begin_submission();

            xefg_swapchain_frame_constant_data_t constants = {};
            copy_row_major(inputs.view, constants.viewMatrix);
            copy_row_major(inputs.projection, constants.projectionMatrix);
            constants.jitterOffsetX      = inputs.jitter.x;
            constants.jitterOffsetY      = inputs.jitter.y;
            constants.motionVectorScaleX = inputs.velocity_to_uv.x * static_cast<float>(inputs.render_width);
            constants.motionVectorScaleY = inputs.velocity_to_uv.y * static_cast<float>(inputs.render_height);
            constants.resetHistory       = inputs.reset ? 1u : 0u;
            constants.frameRenderTime    = inputs.delta_time_ms;

            const math::Rectangle area(0.0f, 0.0f, static_cast<float>(inputs.render_width), static_cast<float>(inputs.render_height));
            prepared =
                check(fg_constants(context, frame_id, &constants), "frame constants") &&
                tag(XEFG_SWAPCHAIN_RES_DEPTH, inputs.depth, area, inputs.cmd_list) &&
                tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, inputs.velocity, area, inputs.cmd_list);
            return prepared;
        }

        void end_frame(ID3D12Resource* hudless, const RHI_Format, const math::Rectangle& rect) override
        {
            const bool tagged =
                prepared && hudless &&
                tag(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, hudless, rect, nullptr) &&
                tag(XEFG_SWAPCHAIN_RES_BACKBUFFER, nullptr, rect, nullptr);
            set_enabled(tagged);
        }

        void before_present() override
        {
            begin_submission();
            mark(XELL_RENDERSUBMIT_END);
            mark(XELL_PRESENT_START);
            check(fg_set_present_id(context, frame_id), "present id");
        }

        void after_present() override
        {
            mark(XELL_PRESENT_END);

            xefg_swapchain_present_status_t status = {};
            if (!enabled || fg_get_status(context, &status) < XEFG_SWAPCHAIN_RESULT_SUCCESS)
            {
                return;
            }

            if (status.framesPresented > 1)
            {
                RHI_FrameGeneration::OnFramesGenerated(status.framesPresented - 1);
            }
            check(status.frameGenResult, "interpolation");
        }
    };
}

namespace spartan::frame_generation_d3d12
{
    Backend& get_xess()
    {
        static xefg::XessBackend backend;
        return backend;
    }
}
#endif
