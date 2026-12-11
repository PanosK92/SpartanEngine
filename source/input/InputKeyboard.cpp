/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ========
#include "pch.h"
#include "Input.h"
#include "../core/Engine.h"
SP_WARNINGS_OFF
#include <SDL3/SDL.h>
SP_WARNINGS_ON
//===================

#ifdef _WIN32
extern "C"
{
    __declspec(dllimport) void* __stdcall GetForegroundWindow();
    __declspec(dllimport) unsigned long __stdcall GetWindowThreadProcessId(void* hWnd, unsigned long* lpdwProcessId);
    __declspec(dllimport) unsigned long __stdcall GetCurrentProcessId();
    __declspec(dllimport) short __stdcall GetAsyncKeyState(int vKey);
}
#endif

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        constexpr array<SDL_Scancode, Input::key_index_mouse> keyboard_scancodes =
        {
            // function
            SDL_SCANCODE_F1, SDL_SCANCODE_F2, SDL_SCANCODE_F3, SDL_SCANCODE_F4, SDL_SCANCODE_F5,
            SDL_SCANCODE_F6, SDL_SCANCODE_F7, SDL_SCANCODE_F8, SDL_SCANCODE_F9, SDL_SCANCODE_F10,
            SDL_SCANCODE_F11, SDL_SCANCODE_F12, SDL_SCANCODE_F13, SDL_SCANCODE_F14, SDL_SCANCODE_F15,
            // numbers
            SDL_SCANCODE_0, SDL_SCANCODE_1, SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_4,
            SDL_SCANCODE_5, SDL_SCANCODE_6, SDL_SCANCODE_7, SDL_SCANCODE_8, SDL_SCANCODE_9,
            // keypad
            SDL_SCANCODE_KP_0, SDL_SCANCODE_KP_1, SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_3, SDL_SCANCODE_KP_4,
            SDL_SCANCODE_KP_5, SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_7, SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_9,
            // letters
            SDL_SCANCODE_Q, SDL_SCANCODE_W, SDL_SCANCODE_E, SDL_SCANCODE_R, SDL_SCANCODE_T,
            SDL_SCANCODE_Y, SDL_SCANCODE_U, SDL_SCANCODE_I, SDL_SCANCODE_O, SDL_SCANCODE_P,
            SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D, SDL_SCANCODE_F, SDL_SCANCODE_G,
            SDL_SCANCODE_H, SDL_SCANCODE_J, SDL_SCANCODE_K, SDL_SCANCODE_L,
            SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_C, SDL_SCANCODE_V, SDL_SCANCODE_B,
            SDL_SCANCODE_N, SDL_SCANCODE_M,
            // controls
            SDL_SCANCODE_ESCAPE, SDL_SCANCODE_TAB, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_RSHIFT,
            SDL_SCANCODE_LCTRL, SDL_SCANCODE_RCTRL, SDL_SCANCODE_LALT, SDL_SCANCODE_RALT,
            SDL_SCANCODE_SPACE, SDL_SCANCODE_CAPSLOCK, SDL_SCANCODE_BACKSPACE, SDL_SCANCODE_RETURN,
            SDL_SCANCODE_DELETE, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT, SDL_SCANCODE_UP,
            SDL_SCANCODE_DOWN, SDL_SCANCODE_PAGEUP, SDL_SCANCODE_PAGEDOWN, SDL_SCANCODE_HOME,
            SDL_SCANCODE_END, SDL_SCANCODE_INSERT
        };
    }

    void Input::OnEventKeyboard(void* event)
    {
        SDL_Event* event_sdl = static_cast<SDL_Event*>(event);
        if (!event_sdl || event_sdl->type != SDL_EVENT_KEY_DOWN || event_sdl->key.repeat)
        {
            return;
        }

        const SDL_Scancode scancode         = event_sdl->key.scancode;
        const SDL_Scancode keycode_scancode = SDL_GetScancodeFromKey(event_sdl->key.key, nullptr);
        for (uint32_t i = 0; i < key_index_mouse; i++)
        {
            if (keyboard_scancodes[i] == scancode || (keycode_scancode != SDL_SCANCODE_UNKNOWN && keyboard_scancodes[i] == keycode_scancode))
            {
                m_keys_pressed_event[i] = true;
                return;
            }
        }
    }

    void Input::PollKeyboard()
    {
        // get state
        int num_keys = 0;
        const bool* key_states = SDL_GetKeyboardState(&num_keys);
        SP_ASSERT_MSG(key_states != nullptr, "Failed to get keyboard state");

        for (uint32_t i = 0; i < key_index_mouse; i++)
        {
            m_keys[i] = key_states[keyboard_scancodes[i]];
        }

        #ifdef _WIN32
        // function keys (e.g. F3 telemetry) can be dropped by SDL when an ImGui viewport or Windows hook intercepts WM_KEYDOWN;
        // mirror VK_F1..VK_F15 directly while our process owns the foreground window
        if (!Engine::IsHeadless())
        {
            static bool was_foreground = false;
            unsigned long foreground_pid = 0;
            if (void* foreground = GetForegroundWindow())
            {
                GetWindowThreadProcessId(foreground, &foreground_pid);
            }
            const bool is_foreground = foreground_pid == GetCurrentProcessId();
            constexpr int vk_f1 = 0x70;
            for (uint32_t i = 0; i < 15; i++)
            {
                const short state = GetAsyncKeyState(vk_f1 + static_cast<int>(i));
                if (is_foreground)
                {
                    if ((state & 0x8000) != 0 || (was_foreground && (state & 0x0001) != 0))
                    {
                        m_keys[i] = true;
                    }
                }
            }
            was_foreground = is_foreground;
        }
        #endif
    }
}
