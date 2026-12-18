/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ========
#include "pch.h"
#include "input.h"
SP_WARNINGS_OFF
#include <SDL3/SDL.h>
SP_WARNINGS_ON
//===================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        Controller steering_wheel;
        float steering    = 0.0f;
        float accelerator = 0.0f;
        float brake       = 0.0f;

        bool accelerator_ready = false;
        bool brake_ready = false;

        SDL_Haptic* motor = nullptr;
        SDL_HapticEffect effect = {};
        SDL_HapticEffectID effect_id = -1;
        Uint64 last_sample = 0;
        Uint64 last_start = 0;
        constexpr Uint32 duration_ms = 90;

        float read_pedal(SDL_Joystick* joystick, int axis, bool& ready)
        {
            // SDL can report zero before the first axis event, which
            // would command half pedal. Arm each axis on release.
            if (axis >= SDL_GetNumJoystickAxes(joystick)) return 0.0f;
            const float value = (32767 - SDL_GetJoystickAxis(joystick, axis)) / 65535.0f;
            ready |= value < 0.05f;
            return ready ? value : 0.0f;
        }
    }

    bool Input::IsSteeringWheelConnected()
    {
        return steering_wheel.is_connected && steering_wheel.sdl_pointer && !IsBlockedByUi() && SDL_GetKeyboardFocus();
    }

    void Input::PollSteeringWheel()
    {
        steering = accelerator = brake = 0.0f;
        if (motor && (!IsSteeringWheelConnected() || SDL_GetTicks() - last_sample >= duration_ms))
            DisableSteeringWheelFeedback();
        if (!IsSteeringWheelConnected()) return;

        auto* joystick = static_cast<SDL_Joystick*>(steering_wheel.sdl_pointer);
        const Sint16 raw = SDL_GetJoystickAxis(joystick, 0);
        steering = raw / (raw < 0 ? 32768.0f : 32767.0f);
        // Existing G29 layout, with separate inverted pedal axes.
        accelerator = read_pedal(joystick, 2, accelerator_ready);
        brake = read_pedal(joystick, 3, brake_ready);
    }

    void Input::OnEventSteeringWheel(void* event)
    {
        steering_wheel.type = ControllerType::SteeringWheel;
        const auto& e = *static_cast<SDL_Event*>(event);
        if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST ||
            (e.type == SDL_EVENT_JOYSTICK_REMOVED && e.jdevice.which == steering_wheel.instance_id) ||
            (e.type == SDL_EVENT_GAMEPAD_REMOVED && e.gdevice.which == steering_wheel.instance_id))
            DisableSteeringWheelFeedback();
        CheckDeviceState(event, &steering_wheel);
        if (!steering_wheel.is_connected)
        {
            accelerator_ready = brake_ready = false;
            steering = accelerator = brake = 0.0f;
        }
    }

    void Input::DisableSteeringWheelFeedback()
    {
        if (!motor) return;
        if (effect_id >= 0)
        {
            SDL_StopHapticEffect(motor, effect_id);
            SDL_DestroyHapticEffect(motor, effect_id);
        }
        SDL_CloseHaptic(motor);
        motor = nullptr;
        effect_id = -1;
        effect = {};
    }

    void Input::SetSteeringWheelFeedback(float torque_nm)
    {
        if (!IsSteeringWheelConnected() || !std::isfinite(torque_nm))
        {
            DisableSteeringWheelFeedback();
            return;
        }

        // Explicit opt-in for this drive only. Never arm a wheel on hotplug.
        const Uint64 now = SDL_GetTicks();
        if (GetKeyDown(KeyCode::J) && GetKey(KeyCode::Ctrl_Left) && GetKey(KeyCode::Shift_Left))
        {
            if (motor)
            {
                DisableSteeringWheelFeedback();
                return;
            }
            if (SDL_WasInit(SDL_INIT_HAPTIC) || SDL_InitSubSystem(SDL_INIT_HAPTIC))
                motor = SDL_OpenHapticFromJoystick(static_cast<SDL_Joystick*>(steering_wheel.sdl_pointer));

            if (motor && (SDL_GetHapticFeatures(motor) & SDL_HAPTIC_CONSTANT))
            {
                effect.type = SDL_HAPTIC_CONSTANT;
                effect.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
                effect.constant.length = duration_ms;
                effect_id = SDL_CreateHapticEffect(motor, &effect);
            }
            if (effect_id < 0)
            {
                SP_LOG_ERROR("Unable to create steering wheel force feedback effect on %s", steering_wheel.name.c_str());
                DisableSteeringWheelFeedback();
                return;
            }
            SP_LOG_INFO("Steering wheel feedback enabled on %s", steering_wheel.name.c_str());
            last_sample = now;
            last_start = now;
        }
        if (!motor) return;

        // Limit device output to 15%, smoothly compress high rack loads,
        // and take at least 100 ms to ramp from rest to the output limit.
        const Uint64 elapsed = now - last_sample;
        last_sample = now;
        if (elapsed >= duration_ms)
        {
            DisableSteeringWheelFeedback();
            return;
        }
        constexpr float limit = 0.15f * 32767.0f;
        const float target = limit * tanhf(torque_nm / 8.0f);
        const float step = limit * static_cast<float>(std::min<Uint64>(elapsed, 20)) / 100.0f;
        const float previous = effect.constant.level;
        effect.constant.level = static_cast<Sint16>(std::clamp(target, previous - step, previous + step));

        // Zero torque releases immediately. Finite playback also expires
        // independently of the game loop if a frame stalls.
        if (torque_nm == 0.0f) effect.constant.level = 0;
        const bool changed = previous != effect.constant.level;
        if (changed && !SDL_UpdateHapticEffect(motor, effect_id, &effect))
        {
            DisableSteeringWheelFeedback();
            return;
        }
        if (effect.constant.level && (!previous || now - last_start >= duration_ms / 3))
        {
            if (!SDL_RunHapticEffect(motor, effect_id, 1))
                DisableSteeringWheelFeedback();
            last_start = now;
        }
    }

    float Input::GetSteeringWheelSteering()
    {
        return steering;
    }

    float Input::GetSteeringWheelAccelerator()
    {
        return accelerator;
    }

    float Input::GetSteeringWheelBrake()
    {
        return brake;
    }
}
