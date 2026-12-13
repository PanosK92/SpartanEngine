/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/


//= INCLUDES =========================
#include "pch.h"
#include "Window.h"
#include "GameManifest.h"
#include "../input/Input.h"
#include "../display/Display.h"
#include "../rhi/RHI_Device.h"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif
SP_WARNINGS_OFF
#include <SDL3/SDL.h>
#include <freetype/freetype.h>
#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif
#pragma comment(lib, "winmm.lib") 
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "version.lib")
SP_WARNINGS_ON
//====================================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan
{
    namespace
    { 
        std::string m_title;
        math::Vector2 m_position = math::Vector2::Zero;
        uint32_t width           = 1280;
        uint32_t height          = 720;
        float dpi_scale          = 1.0f;
        bool wants_to_close      = false;
        bool fullscreen_toggle_pending = false;
        SDL_Window* window             = nullptr;

        // splash-screen
        bool m_show_splash_screen          = true;
        SDL_Window* m_splash_screen_window = nullptr;

        void draw_splash_version(SDL_Surface* surface)
        {
            FT_Library library = nullptr;
            FT_Face face       = nullptr;
            if (FT_Init_FreeType(&library) != 0)
            {
                return;
            }

            if (FT_New_Face(library, "data/fonts/OpenSans/OpenSans-Bold.ttf", 0, &face) != 0)
            {
                FT_Done_FreeType(library);
                return;
            }

            constexpr int font_size = 20;
            constexpr int margin_x  = 14;
            constexpr int margin_y  = 12;
            FT_Set_Pixel_Sizes(face, 0, font_size);

            const char* text = version::c_str();
            int pen_x        = margin_x;
            int pen_y        = surface->h - margin_y;

            for (const char* p = text; *p != '\0'; ++p)
            {
                if (FT_Load_Char(face, static_cast<FT_ULong>(*p), FT_LOAD_RENDER) != 0)
                {
                    continue;
                }

                FT_GlyphSlot glyph = face->glyph;
                for (unsigned int row = 0; row < glyph->bitmap.rows; ++row)
                {
                    for (unsigned int col = 0; col < glyph->bitmap.width; ++col)
                    {
                        const int x = pen_x + glyph->bitmap_left + static_cast<int>(col);
                        const int y = pen_y - glyph->bitmap_top + static_cast<int>(row);
                        if (x < 0 || y < 0 || x >= surface->w || y >= surface->h)
                        {
                            continue;
                        }

                        const uint8_t coverage = glyph->bitmap.buffer[row * glyph->bitmap.pitch + col];
                        if (coverage == 0)
                        {
                            continue;
                        }

                        uint8_t r = 0;
                        uint8_t g = 0;
                        uint8_t b = 0;
                        uint8_t a = 0;
                        SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, &a);

                        // blend white text over the banner
                        const uint32_t inv = 255 - coverage;
                        r = static_cast<uint8_t>((r * inv + 255 * coverage) / 255);
                        g = static_cast<uint8_t>((g * inv + 255 * coverage) / 255);
                        b = static_cast<uint8_t>((b * inv + 255 * coverage) / 255);
                        SDL_WriteSurfacePixel(surface, x, y, r, g, b, a);
                    }
                }

                pen_x += glyph->advance.x >> 6;
            }

            FT_Done_Face(face);
            FT_Done_FreeType(library);
        }

        // custom title bar
        float titlebar_height       = 40.0f;  // default height, updated by editor
        float titlebar_button_width = 150.0f; // default width, updated by editor  
        const float resize_border   = 8.0f;   // thickness of resize borders
        int titlebar_hovered_frames = 0;      // persistence counter for hover state
        vector<pair<float, float>> titlebar_interactive_spans; // x ranges of titlebar widgets, updated by editor

        bool is_in_titlebar_interactive_span(const int x)
        {
            for (const pair<float, float>& span : titlebar_interactive_spans)
            {
                if (x >= static_cast<int>(span.first) && x < static_cast<int>(span.second))
                {
                    return true;
                }
            }

            return false;
        }

        SDL_HitTestResult hit_test_callback(SDL_Window* win, const SDL_Point* area, void* data)
        {
            int w, h;
            SDL_GetWindowSize(win, &w, &h);

            const int x = area->x;
            const int y = area->y;
            const int resize_margin = static_cast<int>(resize_border * dpi_scale);
            const bool is_maximized = (SDL_GetWindowFlags(win) & SDL_WINDOW_MAXIMIZED) != 0;

            // titlebar buttons take priority so the close button stays clickable at the top right corner
            if (y < static_cast<int>(titlebar_height) && x >= w - static_cast<int>(titlebar_button_width))
            {
                return SDL_HITTEST_NORMAL;
            }

            // resize hit tests, skipped when maximized since resizing is a no op
            if (!is_maximized)
            {
                bool top    = y < resize_margin;
                bool bottom = y >= h - resize_margin;
                bool left   = x < resize_margin;
                bool right  = x >= w - resize_margin;

                if (top && left)
                {
                    return SDL_HITTEST_RESIZE_TOPLEFT;
                }
                if (top && right)
                {
                    return SDL_HITTEST_RESIZE_TOPRIGHT;
                }
                if (bottom && left)
                {
                    return SDL_HITTEST_RESIZE_BOTTOMLEFT;
                }
                if (bottom && right)
                {
                    return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
                }

                if (top)
                {
                    return SDL_HITTEST_RESIZE_TOP;
                }
                if (bottom)
                {
                    return SDL_HITTEST_RESIZE_BOTTOM;
                }
                if (left)
                {
                    return SDL_HITTEST_RESIZE_LEFT;
                }
                if (right)
                {
                    return SDL_HITTEST_RESIZE_RIGHT;
                }
            }

            // widgets must never be caption, windows sends no client mouse moves over caption, so imgui would never
            // see the hover that makes them interactive again, the rest of the titlebar drags when imgui is idle
            if (y < static_cast<int>(titlebar_height) && titlebar_hovered_frames == 0 && !is_in_titlebar_interactive_span(x))
            {
                return SDL_HITTEST_DRAGGABLE;
            }

            return SDL_HITTEST_NORMAL;
        }


        void sdl_initialize_video()
        {
            if (!SDL_WasInit(SDL_INIT_VIDEO))
            {
                if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
                {
                    SP_LOG_ERROR("Failed to initialise SDL video subsystem: %s.", SDL_GetError());
                }
            }
        }

        void sdl_initialize_audio()
        {
            if (!SDL_WasInit(SDL_INIT_AUDIO))
            {
                if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
                {
                    SP_LOG_ERROR("Failed to initialise SDL audio subsystem: %s.", SDL_GetError());
                }
            }
        }

        // hid enumeration is slow, so it waits until the editor is on screen, connected pads then arrive as added events
        void sdl_initialize_gamepads()
        {
            // a headless instance must not pick up the desk's gamepads, stick drift would steer its camera
            if (!SDL_WasInit(SDL_INIT_GAMEPAD) && !Engine::IsHeadless())
            {
                SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
                SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1");
                if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
                {
                    SP_LOG_ERROR("Failed to initialise SDL gamepad subsystem: %s.", SDL_GetError());
                }
            }
        }
    }

    void Window::Initialize()
    {
        // set the process to be per monitor DPI aware - Windows 10 v1607+ (Creators Update)
        #ifdef _WIN32
        #pragma comment(lib, "Shcore.lib")
        if (HMODULE user32 = LoadLibrary(TEXT("user32.dll")))
        {
            typedef DPI_AWARENESS_CONTEXT(WINAPI* pfn)(DPI_AWARENESS_CONTEXT);
            if (pfn SetThreadDpiAwarenessContext = (pfn)GetProcAddress(user32, "SetThreadDpiAwarenessContext"))
            {
                SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
            }
            FreeLibrary(user32);
        }
        #endif

        // keep the desktop compositor active for the editor and splash window on X11
        SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
        sdl_initialize_video();

        const bool headless  = Engine::IsHeadless();
        m_show_splash_screen = !headless;
        #if defined(__EMSCRIPTEN__)
        // every sdl window in the browser is the one canvas, a software splash would claim it before webgpu can
        m_show_splash_screen = false;
        #endif
        // show a splash screen
        if (m_show_splash_screen)
        {
            CreateAndShowSplashScreen();
        }
        Engine::LogStartupStep("splash screen");

        sdl_initialize_audio();

        // a packaged game has no editor title bar to drag, so it gets a regular os window with its own name
        const bool packaged          = GameManifest::IsPackaged();
        const GameManifestData& game = GameManifest::Get();
        m_title                      = packaged ? game.name : string(spartan::version::c_str());

        // set window flags - borderless for custom title bar
        // rhi-specific flags (e.g. SDL_WINDOW_VULKAN) come from RHI_Device, set at compile time per-api
        uint32_t flags = SDL_WINDOW_RESIZABLE | RHI_Device::GetSdlWindowFlags();
        #if defined(__EMSCRIPTEN__)
        // match desktop hidpi backing resolution for sharp taau, keep css pixel density on phones to stay within mobile vram budgets
        if (EM_ASM_INT({ return Math.min(window.screen.width, window.screen.height) >= 768 ? 1 : 0; }))
        {
            flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
        }
        #endif
        if (!packaged)
        {
            flags |= SDL_WINDOW_BORDERLESS;
        }
        if (headless)
        {
            flags |= SDL_WINDOW_HIDDEN;
            if (Engine::HasArgument("--headless-ui"))
            {
                SDL_Rect usable_bounds = {};
                if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable_bounds) && usable_bounds.w > 0 && usable_bounds.h > 0)
                {
                    width  = static_cast<uint32_t>(usable_bounds.w);
                    height = static_cast<uint32_t>(usable_bounds.h);
                }
            }
        }
        else if (!packaged || game.window_mode != GameWindowMode::Windowed)
        {
            flags |= SDL_WINDOW_MAXIMIZED;
        }

        if (packaged && game.window_mode == GameWindowMode::Windowed)
        {
            width  = max(game.window_width, 640u);
            height = max(game.window_height, 360u);
        }

        // create window
        window  = SDL_CreateWindow(
            m_title.c_str(),
            width,
            height,
            flags
        );

        if (!window)
        {
            SP_LOG_ERROR("Could not create window: %s.", SDL_GetError());
            return;
        }

        if (packaged)
        {
            if (game.window_mode == GameWindowMode::Windowed)
            {
                SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
            }
            else if (game.window_mode == GameWindowMode::FullscreenBorderless)
            {
                SDL_SetWindowFullscreenMode(window, nullptr);
                SDL_SetWindowFullscreen(window, true);
            }
        }
        // set up hit test callback for custom title bar dragging and resizing
        else if (!SDL_SetWindowHitTest(window, hit_test_callback, nullptr))
        {
            SP_LOG_WARNING("Failed to set window hit test callback: %s", SDL_GetError());
        }

        if (m_show_splash_screen)
        {
            // hide the window until the engine is able to present
            Hide();

            // show the window and destroy the splash screen, after the first frame has been rendered successfully
            SP_SUBSCRIBE_TO_EVENT(EventType::RendererOnFirstFrameCompleted, SP_EVENT_HANDLER_STATIC(OnFirstFrameCompleted));
        }
 
        // get the DPI scale - has to be done after window creation
        #ifdef _WIN32
        dpi_scale = static_cast<float>(GetDpiForWindow(static_cast<HWND>(GetHandleRaw()))) / 96.0f;
        #endif
    }

    void Window::Shutdown()
    {
        SDL_DestroyWindow(window);
        Input::DisableSteeringWheelFeedback();
        SDL_Quit();
    }

    void Window::Tick()
    {
        // process events
        SDL_Event sdl_event;
        while (SDL_PollEvent(&sdl_event))
        {
            if (sdl_event.window.windowID == SDL_GetWindowID(window))
            {
                switch (sdl_event.type)
                {
                case SDL_EVENT_WINDOW_SHOWN:
                    break;
                case SDL_EVENT_WINDOW_HIDDEN:
                    break;
                case SDL_EVENT_WINDOW_EXPOSED:
                    break;
                case SDL_EVENT_WINDOW_MOVED:
                    break;
                case SDL_EVENT_WINDOW_RESIZED:
                    width  = static_cast<uint32_t>(sdl_event.window.data1);
                    height = static_cast<uint32_t>(sdl_event.window.data2);
                    SP_FIRE_EVENT(EventType::WindowResized);
                    break;
                case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                    // swapchain and render targets must track pixel size, which can change independently of logical size under dpi scaling
                    SP_FIRE_EVENT(EventType::WindowResized);
                    break;
                case SDL_EVENT_WINDOW_MINIMIZED:
                    break;
                case SDL_EVENT_WINDOW_MAXIMIZED:
                    break;
                case SDL_EVENT_WINDOW_RESTORED:
                    break;
                case SDL_EVENT_WINDOW_MOUSE_ENTER:
                    break;
                case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                    break;
                case SDL_EVENT_WINDOW_FOCUS_GAINED:
                    break;
                case SDL_EVENT_WINDOW_FOCUS_LOST:
                    break;
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                    wants_to_close = true;
                    break;
                case SDL_EVENT_WINDOW_HIT_TEST:
                    break;
                case SDL_EVENT_WINDOW_ICCPROF_CHANGED:
                    SP_LOG_INFO("The ICC profile of the window's display has changed");
                    Display::InvalidateProperties();
                    break;
                case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
                    SP_LOG_INFO("Display has been changed, detecting new display modes");
                    Display::Initialize();
                    break;
                case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
                    break;
                case SDL_EVENT_WINDOW_HDR_STATE_CHANGED:
                    Display::InvalidateProperties();
                    break;
                case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
                    break;
                case SDL_EVENT_WINDOW_OCCLUDED:
                    break;
                case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
                    break;
                case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
                    break;
                case SDL_EVENT_KEY_DOWN:
                    break;
                case SDL_EVENT_KEY_UP:
                    break;
                case SDL_EVENT_TEXT_EDITING:
                    break;
                case SDL_EVENT_TEXT_INPUT:
                    break;
                case SDL_EVENT_MOUSE_MOTION:
                    break;
                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                    break;
                case SDL_EVENT_MOUSE_BUTTON_UP:
                    break;
                case SDL_EVENT_MOUSE_WHEEL:
                    break;
                default:
                    SP_LOG_ERROR("Unhandled window event");
                    break;
                }
            }

            SP_FIRE_EVENT_DATA(EventType::Sdl, &sdl_event);
        }

        // handle shortcuts
        {
            // toggle full screen
            if (Input::GetKey(KeyCode::Alt_Right) && Input::GetKeyDown(KeyCode::Enter))
            {
                ToggleFullScreen();
            }
        }
    }

    void Window::Show()
    {
        SP_ASSERT(window);

        SDL_ShowWindow(window);
    }

    void Window::Hide()
    {
        SP_ASSERT(window != nullptr);

        SDL_HideWindow(window);
    }

    void Window::Focus()
    {
       SP_ASSERT(window);

        SDL_RaiseWindow(window);
    }

    void Window::FullScreen()
    {
        SP_ASSERT(window);

        bool was_windowed = !IsFullScreen();

        SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN);

        SP_FIRE_EVENT(EventType::WindowResized);

        if (was_windowed)
        {
            Engine::SetFlag(EngineMode::EditorVisible, false);
            SP_FIRE_EVENT(EventType::WindowFullScreenToggled);
        }
    }

    void Window::Windowed()
    {
        SP_ASSERT(window);

        bool was_fullscreen = IsFullScreen();

        SDL_SetWindowFullscreen(window, 0);

        SP_FIRE_EVENT(EventType::WindowResized);

        if (was_fullscreen)
        {
#ifndef SP_RUNTIME
            Engine::SetFlag(EngineMode::EditorVisible, !GameManifest::IsPackaged());
#endif
            SP_FIRE_EVENT(EventType::WindowFullScreenToggled);
        }
    }

    void Window::ToggleFullScreen()
	{
        fullscreen_toggle_pending = true;
	}

    bool Window::IsFullScreenTogglePending()
    {
        return fullscreen_toggle_pending;
    }

    void Window::ProcessFullScreenToggle()
    {
        if (!fullscreen_toggle_pending)
        {
            return;
        }

        fullscreen_toggle_pending = false;

        if (IsFullScreen())
        {
            Windowed();
        }
        else
        {
            FullScreen();
        }
    }

	void Window::FullScreenBorderless()
    {
        SP_ASSERT(window);

        SDL_SetWindowFullscreen(window, true);
    }

    void Window::Minimize()
    {
        SP_ASSERT(window);

        SDL_MinimizeWindow(window);
    }

    void Window::Maximize()
    {
        SP_ASSERT(window);

        SDL_WindowFlags flags = SDL_GetWindowFlags(window);
        if (flags & SDL_WINDOW_MAXIMIZED)
        {
            SDL_RestoreWindow(window);
        }
        else
        {
            SDL_MaximizeWindow(window);
        }
    }

    void Window::SetSize(const uint32_t width_new, const uint32_t height_new)
    {
        SP_ASSERT(window);

        SDL_SetWindowSize(window, static_cast<int>(width_new), static_cast<int>(height_new));
    }

    uint32_t Window::GetWidth()
    {
        SP_ASSERT(window);

        int width_size = 0;
        SDL_GetWindowSize(window, &width_size, nullptr);
        return static_cast<uint32_t>(width_size);
    }

    uint32_t Window::GetHeight()
    {
        SP_ASSERT(window);

        int height_size = 0;
        SDL_GetWindowSize(window, nullptr, &height_size);
        return static_cast<uint32_t>(height_size);
    }

    uint32_t Window::GetWidthInPixels()
    {
        SP_ASSERT(window);

        int width_size = 0;
        SDL_GetWindowSizeInPixels(window, &width_size, nullptr);
        return static_cast<uint32_t>(width_size);
    }

    uint32_t Window::GetHeightInPixels()
    {
        SP_ASSERT(window);

        int height_size = 0;
        SDL_GetWindowSizeInPixels(window, nullptr, &height_size);
        return static_cast<uint32_t>(height_size);
    }

    float Window::GetDpiScale()
    {
        return dpi_scale;
    }

    void* Window::GetHandleSDL()
    {
        return window;
    }

    void* Window::GetHandleRaw()
    {
        SDL_PropertiesID props = SDL_GetWindowProperties(window);
        
        // windows
        if (void* handle = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr))
        {
            return handle;
        }
        
        // wayland
        if (void* handle = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr))
        {
            return handle;
        }
        
        // x11
        if (Uint64 x11_window = SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0))
        {
            return reinterpret_cast<void*>(x11_window);
        }

        return nullptr;
    }

    void Window::Close()
    {
        wants_to_close = true;
    }

    bool Window::IsMinimized()
    {
        return SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED;
    }

    bool Window::IsFullScreen()
    {
        return SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN;
    }

    bool Window::WantsToClose()
    {
        return wants_to_close;
    }

    void Window::CreateAndShowSplashScreen()
    {
        // load splash screen image
        SDL_Surface* image = SDL_LoadBMP("data/textures/banner.bmp");
        if (!image)
        {
            SP_LOG_ERROR("Failed to load splash screen image: %s", SDL_GetError());
            return;
        }

        // create splash screen window centered on screen
        m_splash_screen_window = SDL_CreateWindow(
            "splash_screen",
            image->w,
            image->h,
            SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALWAYS_ON_TOP
        );
        if (!m_splash_screen_window)
        {
            SP_LOG_ERROR("Failed to create splash screen window: %s", SDL_GetError());
            SDL_DestroySurface(image);
            return;
        }

        // get window surface
        SDL_Surface* window_surface = SDL_GetWindowSurface(m_splash_screen_window);
        if (!window_surface)
        {
            SP_LOG_ERROR("Failed to get window surface: %s", SDL_GetError());
            SDL_DestroyWindow(m_splash_screen_window);
            SDL_DestroySurface(image);
            return;
        }

        // blit image to window surface
        if (!SDL_BlitSurface(image, nullptr, window_surface, nullptr))
        {
            SP_LOG_ERROR("Failed to blit surface: %s", SDL_GetError());
            SDL_DestroyWindow(m_splash_screen_window);
            SDL_DestroySurface(image);
            return;
        }

        draw_splash_version(window_surface);

        // update window surface to display the image
        if (!SDL_UpdateWindowSurface(m_splash_screen_window))
        {
            SP_LOG_ERROR("Failed to update window surface: %s", SDL_GetError());
            SDL_DestroyWindow(m_splash_screen_window);
            SDL_DestroySurface(image);
            return;
        }

        SDL_DestroySurface(image);
    }

    void Window::OnFirstFrameCompleted()
    {
        // show engine window
        Show();

        // hide and destroy splash screen window
        SDL_DestroyWindow(m_splash_screen_window);
        m_splash_screen_window = nullptr;

        sdl_initialize_gamepads();
    }

    void Window::SetSplashScreenVisible(bool visible)
    {
        if (!m_splash_screen_window)
        {
            return;
        }

        if (visible)
        {
            SDL_ShowWindow(m_splash_screen_window);
        }
        else
        {
            SDL_HideWindow(m_splash_screen_window);
        }
    }

    void Window::PumpEvents()
    {
        SDL_PumpEvents();
    }

    void Window::SetTitleBarHeight(float height)
    {
        titlebar_height = height;
    }

    void Window::SetTitleBarButtonWidth(float width)
    {
        titlebar_button_width = width;
    }

    void Window::SetTitleBarInteractiveSpans(const vector<pair<float, float>>& spans)
    {
        titlebar_interactive_spans = spans;
    }

    bool Window::IsMaximized()
    {
        return SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED;
    }

    void Window::Restore()
    {
        SP_ASSERT(window);
        SDL_RestoreWindow(window);
    }

    void Window::SetTitleBarHovered(bool hovered)
    {
        // use persistence to avoid timing issues between sdl hit test and imgui frame
        // when hovered, set counter high; when not hovered, decrement until zero
        const int persistence_frames = 3;
        if (hovered)
        {
            titlebar_hovered_frames = persistence_frames;
        }
        else if (titlebar_hovered_frames > 0)
        {
            titlebar_hovered_frames--;
        }
    }
}
