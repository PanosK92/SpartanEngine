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
#include "../vendor_technology.h"
#include "../../file_system/file_system.h"
SP_WARNINGS_OFF
#include <streamline/sl.h>
#include <streamline/sl_consts.h>
#include <streamline/sl_dlss_g.h>
#include <streamline/sl_reflex.h>
#include <streamline/sl_pcl.h>
#include <streamline/sl_security.h>
SP_WARNINGS_ON
//==================================

// dlss frame generation through nvidia streamline, reflex comes with it because the driver refuses to generate without it
namespace spartan::frame_generation_d3d12::streamline
{
    const sl::ViewportHandle viewport(0u);

    const char* describe(const sl::Result result)
    {
        switch (result)
        {
            case sl::Result::eErrorOSDisabledHWS:           return "turn on hardware-accelerated GPU scheduling in the Windows graphics settings";
            case sl::Result::eErrorDriverOutOfDate:         return "update the NVIDIA driver";
            case sl::Result::eErrorOSOutOfDate:             return "update Windows";
            case sl::Result::eErrorAdapterNotSupported:
            case sl::Result::eErrorNoSupportedAdapterFound:
            case sl::Result::eErrorFeatureNotSupported:     return "it needs a GeForce RTX 40 series GPU or newer";
            default:                                        return "streamline error";
        }
    }

    void log_message(sl::LogType type, const char* message)
    {
        // streamline explains why it skips frames only in its info messages
        static const bool verbose = GetEnvironmentVariableA("SPARTAN_STREAMLINE_LOG", nullptr, 0) != 0;
        if (!message || (type == sl::LogType::eInfo && !verbose))
        {
            return;
        }

        std::string text = message;
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        {
            text.pop_back();
        }
        SP_LOG_WARNING("Streamline: %s", text.c_str());
    }

    sl::float4x4 to_streamline(const math::Matrix& matrix)
    {
        static_assert(sizeof(sl::float4x4) == sizeof(float) * 16);
        float rows[16];
        copy_row_major(matrix, rows);
        sl::float4x4 result;
        memcpy(&result, rows, sizeof(result));
        return result;
    }

    class DlssBackend final : public Backend
    {
        HMODULE module                              = nullptr;
        PFun_slInit* sl_init                        = nullptr;
        PFun_slShutdown* sl_shutdown                = nullptr;
        PFun_slIsFeatureSupported* sl_is_supported  = nullptr;
        PFun_slSetD3DDevice* sl_set_device          = nullptr;
        PFun_slUpgradeInterface* sl_upgrade         = nullptr;
        PFun_slGetFeatureFunction* sl_get_function  = nullptr;
        PFun_slGetNewFrameToken* sl_new_token       = nullptr;
        PFun_slSetConstants* sl_set_constants       = nullptr;
        PFun_slSetTagForFrame* sl_set_tags          = nullptr;
        PFun_slFreeResources* sl_free_resources     = nullptr;
        PFun_slDLSSGSetOptions* dlssg_set_options   = nullptr;
        PFun_slDLSSGGetState* dlssg_get_state       = nullptr;
        PFun_slReflexSetOptions* reflex_set_options = nullptr;
        PFun_slReflexSleep* reflex_sleep            = nullptr;
        PFun_slPCLSetMarker* pcl_set_marker         = nullptr;

        bool initialized             = false;
        bool features_ready          = false;
        sl::FrameToken* token        = nullptr;
        uint32_t frame_index         = 0;
        bool prepared                = false;
        bool submitting              = false;
        bool ran                     = false; // generated on this swapchain, so streamline holds resources for it
        bool logged_error            = false;
        sl::DLSSGMode mode           = sl::DLSSGMode::eOff;
        sl::DLSSGStatus last_status  = sl::DLSSGStatus::eOk;

        bool check(const sl::Result result, const char* step)
        {
            if (result == sl::Result::eOk)
            {
                return true;
            }

            if (!logged_error)
            {
                SP_LOG_WARNING("DLSS frame generation: %s failed (%d), %s", step, static_cast<int>(result), describe(result));
                logged_error = true;
            }
            return false;
        }

        template <typename T>
        bool get_function(const sl::Feature feature, const char* name, T*& function)
        {
            void* address = nullptr;
            const bool ok = check(sl_get_function(feature, name, address), name);
            function      = reinterpret_cast<T*>(address);
            return ok && function;
        }

        void mark(const sl::PCLMarker marker)
        {
            if (token)
            {
                pcl_set_marker(marker, *token);
            }
        }

        void begin_submission()
        {
            if (!submitting)
            {
                submitting = true;
                mark(sl::PCLMarker::eSimulationEnd);
                mark(sl::PCLMarker::eRenderSubmitStart);
            }
        }

        void set_reflex(const bool enabled)
        {
            sl::ReflexOptions options;
            options.mode = enabled ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eOff;
            check(reflex_set_options(options), "slReflexSetOptions");
        }

        void set_mode(const sl::DLSSGMode mode_new)
        {
            if (mode == mode_new)
            {
                return;
            }

            // menus and videos pause generation often, so its memory stays around
            sl::DLSSGOptions options;
            options.mode                = mode_new;
            options.numFramesToGenerate = 1;
            options.flags               = sl::DLSSGFlags::eRetainResourcesWhenOff;
            if (!check(dlssg_set_options(viewport, options), "slDLSSGSetOptions"))
            {
                return;
            }

            mode = mode_new;
            if (mode_new != sl::DLSSGMode::eOff && !ran)
            {
                ran = true;
                SP_LOG_INFO("DLSS frame generation is running, x2");
            }
        }

        void release_resources()
        {
            set_mode(sl::DLSSGMode::eOff);
            prepared = false;
            if (!ran)
            {
                return;
            }

            sl_free_resources(sl::kFeatureDLSS_G, viewport);
            ran = false;
            if (token)
            {
                // null tags drop the references streamline holds on engine textures
                const sl::ResourceTag tags[] =
                {
                    { nullptr, sl::kBufferTypeDepth,         sl::ResourceLifecycle::eValidUntilPresent },
                    { nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent },
                    { nullptr, sl::kBufferTypeHUDLessColor,  sl::ResourceLifecycle::eValidUntilPresent }
                };
                sl_set_tags(*token, viewport, tags, 3, nullptr);
            }
        }

        bool prepare_features()
        {
            if (features_ready)
            {
                return true;
            }

            features_ready =
                check(sl_set_device(RHI_Context::device), "slSetD3DDevice") &&
                get_function(sl::kFeatureDLSS_G, "slDLSSGSetOptions",  dlssg_set_options) &&
                get_function(sl::kFeatureDLSS_G, "slDLSSGGetState",    dlssg_get_state) &&
                get_function(sl::kFeatureReflex, "slReflexSetOptions", reflex_set_options) &&
                get_function(sl::kFeatureReflex, "slReflexSleep",      reflex_sleep) &&
                get_function(sl::kFeaturePCL,    "slPCLSetMarker",     pcl_set_marker);
            return features_ready;
        }

    public:
        bool load() override
        {
            const std::filesystem::path directory = get_library_directory();
            const std::filesystem::path path      = directory / L"sl.interposer.dll";
            if (!sl::security::verifyEmbeddedSignature(path.c_str()))
            {
                SP_LOG_WARNING("DLSS frame generation is unavailable, sl.interposer.dll is missing or not signed by NVIDIA, run the setup to download it");
                return false;
            }

            module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            const auto resolve = [this](auto& function, const char* name)
            {
                function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(module, name));
                return function != nullptr;
            };
            if (!module ||
                !resolve(sl_init, "slInit") ||
                !resolve(sl_shutdown, "slShutdown") ||
                !resolve(sl_is_supported, "slIsFeatureSupported") ||
                !resolve(sl_set_device, "slSetD3DDevice") ||
                !resolve(sl_upgrade, "slUpgradeInterface") ||
                !resolve(sl_get_function, "slGetFeatureFunction") ||
                !resolve(sl_new_token, "slGetNewFrameToken") ||
                !resolve(sl_set_constants, "slSetConstants") ||
                !resolve(sl_set_tags, "slSetTagForFrame") ||
                !resolve(sl_free_resources, "slFreeResources"))
            {
                SP_LOG_WARNING("DLSS frame generation is unavailable, streamline did not load (windows error %lu)", GetLastError());
                return false;
            }

            const std::filesystem::path data = std::filesystem::path(FileSystem::GetExecutableDirectory()) / "cache";
            std::error_code ignored;
            std::filesystem::create_directories(data, ignored);

            const std::wstring plugin_path = directory.wstring();
            const std::wstring data_path   = data.wstring();
            const wchar_t* plugin_paths[]  = { plugin_path.c_str() };
            const sl::Feature features[]   = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };

            // the engine owns the device, so only the swapchain is hooked, and the shipped plugins are used rather than downloaded ones
            sl::Preferences preferences;
            preferences.pathsToPlugins     = plugin_paths;
            preferences.numPathsToPlugins  = 1;
            preferences.pathToLogsAndData  = data_path.c_str();
            preferences.logMessageCallback = log_message;
            preferences.flags              = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
            preferences.featuresToLoad     = features;
            preferences.numFeaturesToLoad  = static_cast<uint32_t>(std::size(features));
            preferences.engine             = sl::EngineType::eCustom;
            preferences.engineVersion      = RHI_VendorTechnology::dlss_engine_version;
            preferences.projectId          = RHI_VendorTechnology::dlss_project_id;
            preferences.renderAPI          = sl::RenderAPI::eD3D12;
            if (!check(sl_init(preferences, sl::kSDKVersion), "slInit"))
            {
                return false;
            }
            initialized = true;

            LUID luid = RHI_Context::device->GetAdapterLuid();
            sl::AdapterInfo adapter;
            adapter.deviceLUID            = reinterpret_cast<uint8_t*>(&luid);
            adapter.deviceLUIDSizeInBytes = sizeof(luid);
            const sl::Result supported    = sl_is_supported(sl::kFeatureDLSS_G, adapter);
            if (supported != sl::Result::eOk)
            {
                SP_LOG_WARNING("DLSS frame generation is unavailable, %s (%d)", describe(supported), static_cast<int>(supported));
                shutdown();
                return false;
            }

            SP_LOG_INFO("DLSS frame generation runtime loaded (streamline %u.%u.%u)", SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);
            return true;
        }

        IDXGISwapChain3* create_swapchain(const SwapchainRequest& request) override
        {
            if (!prepare_features())
            {
                return nullptr;
            }

            // streamline swaps the pointer for its proxy and takes over the reference
            IDXGIFactory4* factory     = request.factory;
            IDXGISwapChain1* base      = nullptr;
            IDXGISwapChain3* swapchain = nullptr;
            factory->AddRef();
            if (check(sl_upgrade(reinterpret_cast<void**>(&factory)), "slUpgradeInterface"))
            {
                const HRESULT result = factory->CreateSwapChainForHwnd(request.queue, request.hwnd, request.desc, nullptr, nullptr, &base);
                if (FAILED(result) || FAILED(base->QueryInterface(IID_PPV_ARGS(&swapchain))))
                {
                    SP_LOG_ERROR("DLSS frame generation swapchain creation failed: 0x%08lx", static_cast<unsigned long>(result));
                    swapchain = nullptr;
                }
            }
            if (base)
            {
                base->Release();
            }
            factory->Release();

            if (swapchain)
            {
                set_reflex(true);
            }
            return swapchain;
        }

        void destroy_swapchain(IDXGISwapChain3* swapchain) override
        {
            release_resources();
            set_reflex(false);
            token = nullptr;
            swapchain->Release();
        }

        void before_resize() override
        {
            release_resources();
        }

        void begin_frame() override
        {
            frame_index++;
            submitting = false;
            prepared   = false;
            if (!check(sl_new_token(token, &frame_index), "slGetNewFrameToken"))
            {
                token = nullptr;
                return;
            }

            reflex_sleep(*token);
            mark(sl::PCLMarker::eSimulationStart);
        }

        bool prepare(const FrameInputs& inputs) override
        {
            if (!token || prepared)
            {
                return prepared;
            }
            begin_submission();

            sl::Constants constants;
            constants.cameraViewToClip     = to_streamline(inputs.projection);
            constants.clipToCameraView     = to_streamline(math::Matrix::Invert(inputs.projection));
            constants.clipToLensClip       = to_streamline(math::Matrix::Identity);
            constants.clipToPrevClip       = to_streamline(inputs.clip_to_previous_clip);
            constants.prevClipToClip       = to_streamline(math::Matrix::Invert(inputs.clip_to_previous_clip));
            constants.jitterOffset         = { inputs.jitter.x, inputs.jitter.y };
            constants.mvecScale            = { inputs.velocity_to_uv.x, inputs.velocity_to_uv.y };
            constants.cameraPinholeOffset  = { 0.0f, 0.0f };
            constants.cameraPos            = { inputs.position.x, inputs.position.y, inputs.position.z };
            constants.cameraUp             = { inputs.up.x, inputs.up.y, inputs.up.z };
            constants.cameraRight          = { inputs.right.x, inputs.right.y, inputs.right.z };
            constants.cameraFwd            = { inputs.forward.x, inputs.forward.y, inputs.forward.z };
            constants.cameraNear           = inputs.near_plane;
            constants.cameraFar            = inputs.far_plane;
            constants.cameraFOV            = inputs.fov_vertical;
            constants.cameraAspectRatio    = inputs.aspect_ratio;
            constants.depthInverted        = sl::Boolean::eTrue;
            constants.cameraMotionIncluded = sl::Boolean::eTrue;
            constants.motionVectors3D      = sl::Boolean::eFalse;
            constants.reset                = inputs.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
            if (!check(sl_set_constants(constants, *token, viewport), "slSetConstants"))
            {
                return false;
            }

            // later passes reuse both textures, so streamline copies them on this command list
            sl::Resource depth(sl::ResourceType::eTex2d, inputs.depth, static_cast<uint32_t>(D3D12_RESOURCE_STATE_COMMON));
            sl::Resource velocity(sl::ResourceType::eTex2d, inputs.velocity, static_cast<uint32_t>(D3D12_RESOURCE_STATE_COMMON));
            const sl::Extent extent{ 0, 0, inputs.render_width, inputs.render_height };
            const sl::ResourceTag tags[] =
            {
                { &depth,    sl::kBufferTypeDepth,         sl::ResourceLifecycle::eOnlyValidNow, &extent },
                { &velocity, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &extent }
            };
            prepared = check(sl_set_tags(*token, viewport, tags, 2, inputs.cmd_list), "slSetTagForFrame");
            return prepared;
        }

        void end_frame(ID3D12Resource* hudless, const RHI_Format, const math::Rectangle& rect) override
        {
            if (!token || !prepared || !hudless)
            {
                set_mode(sl::DLSSGMode::eOff);
                return;
            }

            sl::Resource image(sl::ResourceType::eTex2d, hudless, static_cast<uint32_t>(D3D12_RESOURCE_STATE_COMMON));
            const sl::Extent extent{ static_cast<uint32_t>(rect.y), static_cast<uint32_t>(rect.x), static_cast<uint32_t>(rect.width), static_cast<uint32_t>(rect.height) };
            const sl::ResourceTag tags[] =
            {
                { &image,  sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &extent },
                { nullptr, sl::kBufferTypeBackbuffer,   sl::ResourceLifecycle::eValidUntilPresent, &extent }
            };
            const bool tagged = check(sl_set_tags(*token, viewport, tags, 2, nullptr), "slSetTagForFrame");
            set_mode(tagged ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff);
        }

        void before_present() override
        {
            begin_submission();
            mark(sl::PCLMarker::eRenderSubmitEnd);
            mark(sl::PCLMarker::ePresentStart);
        }

        void after_present() override
        {
            mark(sl::PCLMarker::ePresentEnd);

            sl::DLSSGState state;
            if (mode == sl::DLSSGMode::eOff || dlssg_get_state(viewport, state, nullptr) != sl::Result::eOk)
            {
                return;
            }

            if (state.numFramesActuallyPresented > 1)
            {
                RHI_FrameGeneration::OnFramesGenerated(state.numFramesActuallyPresented - 1);
            }

            if (state.status != last_status)
            {
                last_status = state.status;
                if (state.status != sl::DLSSGStatus::eOk)
                {
                    SP_LOG_WARNING("DLSS frame generation was paused by the driver, status 0x%x", static_cast<uint32_t>(state.status));
                }
            }
        }

        void shutdown() override
        {
            if (initialized)
            {
                sl_shutdown();
                initialized    = false;
                features_ready = false;
            }
        }
    };
}

namespace spartan::frame_generation_d3d12
{
    Backend& get_dlss()
    {
        static streamline::DlssBackend backend;
        return backend;
    }
}
#endif
