/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===============
#include "core/definitions.h"
#include "../math/vector2.h"
#include "event.h"
//==========================

namespace spartan
{
    enum class KeyCode
    {
        // keyboard
        F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12, F13, F14, F15,
        Alpha0, Alpha1, Alpha2, Alpha3, Alpha4, Alpha5, Alpha6, Alpha7, Alpha8, Alpha9,
        Keypad0, Keypad1, Keypad2, Keypad3, Keypad4, Keypad5, Keypad6, Keypad7, Keypad8, Keypad9,
        Q, W, E, R, T, Y, U, I, O, P,
        A, S, D, F, G, H, J, K, L,
        Z, X, C, V, B, N, M,
        Esc,
        Tab,
        Shift_Left, Shift_Right,
        Ctrl_Left, Ctrl_Right,
        Alt_Left, Alt_Right,
        Space,
        CapsLock,
        Backspace,
        Enter,
        Delete,
        Arrow_Left, Arrow_Right, Arrow_Up, Arrow_Down,
        Page_Up, Page_Down,
        Home,
        End,
        Insert,

        // mouse
        Click_Left,
        Click_Middle,
        Click_Right,

        // gamepad - xbox as basis but works with other brands (like playstation)
        DPad_Up,
        DPad_Down,
        DPad_Left,
        DPad_Right,
        Button_South,
        Button_East,
        Button_West,
        Button_North,
        Back,
        Guide,
        Start,
        Left_Stick,
        Right_Stick,
        Left_Shoulder,
        Right_Shoulder,
        Misc1,    // xbox series x share button, ps5 microphone button, nintendo switch pro capture button
        Paddle1,  // xbox elite paddle P1
        Paddle2,  // xbox elite paddle P3
        Paddle3,  // xbox elite paddle P2
        Paddle4,  // xbox elite paddle P4
        Touchpad, // ps4/Pps5 touchpad button
    };

    enum class ControllerType
    {
        Gamepad,
        SteeringWheel,
        Max
    };

    struct Controller
    {
        void* sdl_pointer    = nullptr;
        bool is_connected    = false;
        std::string name     = "";
        uint32_t instance_id = 0;
        ControllerType type  = ControllerType::Max;
    };

    class Input
    {
    public:
        // one flat block of key states, mouse buttons and gamepad buttons continue where the keyboard ends
        static constexpr uint32_t key_count         = 107;
        static constexpr uint32_t key_index_mouse   = 83;
        static constexpr uint32_t key_index_gamepad = 86;

        static void Initialize();
        static void Tick();
        static void PreTick();

        // polling driven input
        static void PollMouse();
        static void PollKeyboard();
        static void PollGamepad();
        static void PollSteeringWheel();

        // event driven input
        static void OnEvent(sp_variant data);
        static void OnEventKeyboard(void* event);
        static void OnEventMouse(void* event);
        static void OnEventGamepad(void* event);
        static void OnEventSteeringWheel(void* event);

        // returns true while a button is held down
        static bool GetKey(const KeyCode key);
        // returns true during the frame the user pressed down the button
        static bool GetKeyDown(const KeyCode key);
        // returns true during the frame the user pressed down the button, even when ui text input is active
        static bool GetKeyDownUnblocked(const KeyCode key);
        // returns true during the frame the user releases the button
        static bool GetKeyUp(const KeyCode key);
        // returns true while any key or button is held, whether the ui takes it or not.
        static bool IsAnyKeyHeldUnblocked();
        // Hide one button from subsequent gameplay queries for this frame.
        static void ConsumeKey(KeyCode key);
        // Map a gameplay query to a physical key until the next input tick.
        static void RemapKey(KeyCode key, KeyCode physical);
        static void SetBlockedByUi(bool blocked);
        static bool IsBlockedByUi();

        // virtual input for automation (mcp), merged into the polled state every tick so every consumer
        // sees it like a real device, the os cursor, other applications and imgui never see it
        // an injected key stays down for at least one tick, so a short tap still produces GetKeyDown
        static void InjectKey(const KeyCode key, const float seconds);
        // delta is in pixels (x right, y down) and is spread evenly over the seconds given
        static void InjectMouseMotion(const math::Vector2& delta, const float seconds);
        static void InjectMouseWheel(const math::Vector2& delta);
        static void ClearInjected();
        static bool GetInjectedKey(const KeyCode key, float& seconds_left);
        static math::Vector2 GetInjectedMouseMotionRemaining();
        // an injected mouse button counts as pressed over the viewport
        static bool IsInjectingMouseButton();
        static const char* GetKeyName(const KeyCode key);
        static bool GetKeyFromName(const std::string& name, KeyCode& key);

        // mouse
        static void SetMouseCursorVisible(const bool visible);
        static bool GetMouseCursorVisible();
        static void SetMouseIsInViewport(const bool is_in_viewport);
        static bool GetMouseIsInViewport();
        static const math::Vector2& GetMousePosition();
        static void SetMousePosition(const math::Vector2& position);
        static const math::Vector2& GetMouseDelta();
        static const math::Vector2& GetMouseWheelDelta();
        static void SetEditorViewportOffset(const math::Vector2& offset);
        static const math::Vector2 GetMousePositionRelativeToWindow();
        static const math::Vector2 GetMousePositionRelativeToEditorViewport();

        // gamepad
        static bool IsGamepadConnected();
        static const math::Vector2& GetGamepadThumbStickLeft();
        // Same sample normalized to [-1, 1] before the general stick dead zone.
        static const math::Vector2& GetGamepadThumbStickLeftRaw();
        static const math::Vector2& GetGamepadThumbStickRight();
        static float GetGamepadTriggerLeft();
        static float GetGamepadTriggerRight();
        // Normalized driving feedback; adaptive triggers are used on native PS5 pads.
        static void GamepadDrivingFeedback(float low, float high, float brake_resistance,
            float throttle_resistance, bool abs, bool traction_control, float rpm, bool limiter);
        static void GamepadStopFeedback();

        // steering wheel
        static bool IsSteeringWheelConnected();
        static float GetSteeringWheelSteering();
        static float GetSteeringWheelAccelerator();
        static float GetSteeringWheelBrake();
        static void SetSteeringWheelFeedback(float torque_nm);
        static void DisableSteeringWheelFeedback();

        // vibrate the gamepad
        // motor speed range is from 0.0 to 1.0f
        // the left motor is the low-frequency rumble motor
        // the right motor is the high-frequency rumble motor
        // the two motors are not the same, and they create different vibration effects
        static bool GamepadVibrate(const float left_motor_speed, const float right_motor_speed);

    private:
        static void CheckDeviceState(void* event, Controller* controller);
        static void ClearInjectedMouse();
        static double GetInjectionTime();

        // the polling lives in InputKeyboard, InputMouse, InputGamepad and InputSteeringWheel, so this state is shared
        static std::array<bool, key_count> m_keys;
        static std::array<bool, key_count> m_keys_pressed_event;
        static bool m_blocked_by_ui;
    };
}
