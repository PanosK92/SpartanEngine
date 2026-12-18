/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============
#include "pch.h"
#include "display.h"
#include "window.h"
#include "../core/thread_pool.h"
SP_WARNINGS_OFF
#if defined(_WIN32)
// used by GetLuminanceMax() and GetSdrWhiteNits()
#include <Windows.h>
#include <dxgi.h>
#include <dxgi1_6.h>
#include <wrl.h>
#endif
#include <SDL3/SDL_video.h>
#include <algorithm>
#include <cmath>
#include <future>
SP_WARNINGS_ON
//==========================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan
{
    namespace
    {
        vector<DisplayMode> display_modes;
        bool display_modes_enumerated = false;
        bool luminance_max_valid = false;
        bool sdr_white_nits_valid = false;
        constexpr float fallback_peak_nits = 350.0f;
        float luminance_max = fallback_peak_nits;
        float sdr_white_nits = 203.0f;

        float cache_luminance_max(const float value)
        {
            luminance_max = value;
            luminance_max_valid = true;
            return value;
        }

        float cache_sdr_white_nits(const float value)
        {
            sdr_white_nits = value;
            sdr_white_nits_valid = true;
            return value;
        }

        // creating a dxgi factory and walking its outputs is slow, so startup runs it beside the device creation
        future<float> luminance_max_task;

        float query_luminance_max()
        {
            #if defined(_WIN32)
            #pragma comment(lib, "dxgi.lib")

            // Match the monitor used for SDR white. On hybrid systems it may
            // be attached to a different adapter from the one rendering.
            const HMONITOR monitor = MonitorFromWindow(static_cast<HWND>(Window::GetHandleRaw()), MONITOR_DEFAULTTONEAREST);
            if (!monitor)
            {
                return fallback_peak_nits;
            }

            Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
            {
                SP_LOG_ERROR("Failed to create DXGI factory");
                return fallback_peak_nits;
            }

            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i)
            {
                Microsoft::WRL::ComPtr<IDXGIOutput> output;
                for (UINT j = 0; SUCCEEDED(adapter->EnumOutputs(j, &output)); ++j)
                {
                    Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
                    DXGI_OUTPUT_DESC1 desc = {};
                    if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc)) || desc.Monitor != monitor)
                    {
                        continue;
                    }

                    // Match the GT7 paper white floor and the ST 2084 ceiling.
                    if (std::isfinite(desc.MaxLuminance) && desc.MaxLuminance > 0.0f)
                    {
                        return std::clamp(desc.MaxLuminance, 250.0f, 10000.0f);
                    }
                }
            }
            #endif

            return fallback_peak_nits;
        }
    }

    void Display::RegisterDisplayMode(const uint32_t width, const uint32_t height, float hz, uint32_t display_index)
    {
        SP_ASSERT_MSG(width  != 0,    "width can't be zero");
        SP_ASSERT_MSG(height != 0,    "height can't be zero");
        SP_ASSERT_MSG(hz     != 0.0f, "hz can't be zero");

        // early exit if the display mode is already registered
        for (const DisplayMode& display_mode : display_modes)
        {
            if (display_mode.width         == width  &&
                display_mode.height        == height &&
                display_mode.hz            == hz     &&
                display_mode.display_id == display_index)
            {
                return;
            }
        }

        // add the new display mode
        display_modes.emplace_back(width, height, hz, display_index);

        // sort display modes based on width, descending order
        sort(display_modes.begin(), display_modes.end(), [](const DisplayMode& display_mode_a, const DisplayMode& display_mode_b)
        {
            return display_mode_a.width > display_mode_b.width;
        });
    }

    void Display::Initialize()
    {
        InvalidateProperties();
        display_modes.clear();
        display_modes_enumerated = false;
        luminance_max_task       = ThreadPool::RunDetached(query_luminance_max);

        // log display info, the max luminance is still being queried in the background
        SP_LOG_INFO("name: %s, hz: %.1f, gamma: %.1f, hdr: %s", GetName(), GetRefreshRate(), GetGamma(), GetHdr() ? "true" : "false");
    }

    const vector<DisplayMode>& Display::GetDisplayModes()
    {
        // enumerating the modes takes the os a while and only the resolution list needs them, so it happens on first use
        if (!display_modes_enumerated)
        {
            display_modes_enumerated = true;

            const uint32_t display_id = GetId();
            int display_mode_count    = 0;
            SDL_DisplayMode** modes   = SDL_GetFullscreenDisplayModes(display_id, &display_mode_count);
            if (!modes || display_mode_count <= 0)
            {
                SP_LOG_ERROR("Failed to get display modes: %s", SDL_GetError());
            }
            else
            {
                for (int i = 0; i < display_mode_count; i++)
                {
                    const SDL_DisplayMode* mode = modes[i];
                    RegisterDisplayMode(mode->w, mode->h, mode->refresh_rate, display_id);
                }
            }
            SDL_free(modes);
        }

        return display_modes;
    }
    
    uint32_t Display::GetWidth()
    {
        const SDL_DisplayMode* display_mode = SDL_GetCurrentDisplayMode(GetId());
        SP_ASSERT_MSG(display_mode, "Failed to get display mode");
        return display_mode->w;
    }

    uint32_t Display::GetHeight()
    {
        const SDL_DisplayMode* display_mode = SDL_GetCurrentDisplayMode(GetId());
        SP_ASSERT_MSG(display_mode, "Failed to get display mode");
        return display_mode->h;
    }

    float Display::GetRefreshRate()
    {
        const SDL_DisplayMode* display_mode = SDL_GetCurrentDisplayMode(GetId());
        SP_ASSERT_MSG(display_mode, "Failed to get display mode");
        return display_mode->refresh_rate;
    }

    uint32_t Display::GetId()
    {
        SDL_Window* window = static_cast<SDL_Window*>(Window::GetHandleSDL());
        const SDL_DisplayID id = window ? SDL_GetDisplayForWindow(window) : 0;

        // SDL3 display IDs are nonzero; zero means no display, not the primary display
        return id != 0 ? id : SDL_GetPrimaryDisplay();
    }

    bool Display::GetHdr()
    {
        SDL_PropertiesID props = SDL_GetDisplayProperties(GetId());
        return SDL_GetBooleanProperty(props, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
    }
  
    float Display::GetLuminanceMax()
    {
        if (luminance_max_valid)
        {
            return luminance_max;
        }

        if (luminance_max_task.valid())
        {
            return cache_luminance_max(luminance_max_task.get());
        }

        return cache_luminance_max(query_luminance_max());
    }

    float Display::GetSdrWhiteNits()
    {
        if (sdr_white_nits_valid)
        {
            return sdr_white_nits;
        }

        // bt.2408 reference white, used when the os does not expose a user sdr white level
        float value = 203.0f;

        #if defined(_WIN32)
        UINT path_count = 0;
        UINT mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS || path_count == 0)
        {
            return cache_sdr_white_nits(value);
        }

        vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
        vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) != ERROR_SUCCESS)
        {
            return cache_sdr_white_nits(value);
        }

        MONITORINFOEXW monitor_info = {};
        monitor_info.cbSize = sizeof(monitor_info);
        const HMONITOR monitor = MonitorFromWindow(
            static_cast<HWND>(Window::GetHandleRaw()),
            MONITOR_DEFAULTTONEAREST
        );
        const bool monitor_valid =
            monitor &&
            GetMonitorInfoW(
                monitor,
                reinterpret_cast<MONITORINFO*>(
                    &monitor_info
                )
            );

        for (UINT i = 0; i < path_count; i++)
        {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {};
            source.header.type =
                DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.size = sizeof(source);
            source.header.adapterId =
                paths[i].sourceInfo.adapterId;
            source.header.id = paths[i].sourceInfo.id;
            if (
                monitor_valid &&
                (
                    DisplayConfigGetDeviceInfo(
                        &source.header
                    ) != ERROR_SUCCESS ||
                    wcscmp(
                        source.viewGdiDeviceName,
                        monitor_info.szDevice
                    ) != 0
                )
            )
            {
                continue;
            }

            DISPLAYCONFIG_SDR_WHITE_LEVEL sdr = {};
            sdr.header.type      = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            sdr.header.size      = sizeof(sdr);
            sdr.header.adapterId = paths[i].targetInfo.adapterId;
            sdr.header.id        = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&sdr.header) == ERROR_SUCCESS && sdr.SDRWhiteLevel > 0)
            {
                // stored as (nits / 80) * 1000
                value = (static_cast<float>(sdr.SDRWhiteLevel) / 1000.0f) * 80.0f;
                break;
            }
        }
        #endif

        return cache_sdr_white_nits(value);
    }

    void Display::InvalidateProperties()
    {
        // A pending startup query may describe the previous HDR state.
        luminance_max_task = {};
        luminance_max_valid = false;
        sdr_white_nits_valid = false;
    }
    
    float Display::GetGamma()
    {
        // no good way to do that, so just return a default value
        // this needs to be calibrated per display by the user
        return 2.2f;
    }

    const char* Display::GetName()
    {
        return SDL_GetDisplayName(GetId());
    }
}
