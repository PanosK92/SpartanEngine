/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===========
#include "core/definitions.h"
//======================

namespace spartan
{
    class Window
    {
    public:
        static void Initialize(const std::vector<std::string>& args);
        static void Shutdown();
        static void Tick();

        // behaviour
        static void Show();
        static void Hide();
        static void Focus();
        static void FullScreen();
        static void Windowed();
        static void ToggleFullScreen();
        static void FullScreenBorderless();
        static bool IsFullScreenTogglePending();
        static void ProcessFullScreenToggle();
        static void Minimize();
        static void Maximize();

        // size
        static void SetSize(const uint32_t width_new, const uint32_t height_new);
        static uint32_t GetWidth();
        static uint32_t GetHeight();
        static uint32_t GetWidthInPixels();
        static uint32_t GetHeightInPixels();
        // resolution to render at until the user picks one
        static void GetDefaultRenderSize(uint32_t& width, uint32_t& height);
        static float GetDpiScale();

        // misc
        static void* GetHandleSDL();
        static void* GetHandleRaw();
        static void Close();
        static bool IsMinimized();
        static bool IsMaximized();
        static bool IsFullScreen();
        static bool WantsToClose();
        static void Restore();

        // custom title bar
        static void SetTitleBarHeight(float height);
        static void SetTitleBarButtonWidth(float width);
        static void SetTitleBarInteractiveSpans(const std::vector<std::pair<float, float>>& spans);
        static void SetTitleBarHovered(bool hovered);
        static void PumpEvents();
        // lets other threads finish messages they sent to the window, without consuming input
        static void DeliverSentMessages();

        // splash screen
        static bool IsSplashScreenVisible();
        static void SetSplashScreenVisible(bool visible);

    private:
        static void CreateAndShowSplashScreen();
        static void OnFirstFrameCompleted();
    };
}
