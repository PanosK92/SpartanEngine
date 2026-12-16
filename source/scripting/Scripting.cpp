/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================================
#include "pch.h"
#include <sol/sol.hpp>
#include "Scripting.h"
#include "ScriptingInternal.h"
#include "ScriptingHooks.h"
#include "visual/VisualApiReflection.h"
#include "../world/Entity.h"
#include "../world/components/Component.h"
#include "../input/Input.h"
#include "../core/Window.h"
#include "../commands/console/ConsoleCommands.h"
//=============================================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan::scripting
{
    namespace
    {
        std::unique_ptr<sol::state> lua_state;
        SequencerHooks sequencer_hooks;
        sol::table companion;
        bool companion_started = false;

        void companion_call(const char* callback, sol::optional<float> dt = sol::nullopt)
        {
            if (!companion.valid())
            {
                return;
            }
            sol::protected_function function = companion[callback];
            if (!function.valid())
            {
                return;
            }
            sol::protected_function_result result = dt ? function(companion, *dt) : function(companion);
            if (!result.valid())
            {
                sol::error error = result;
                SP_LOG_ERROR("world script %s failed: %s", callback, error.what());
            }
        }
    }

    SequencerHooks& get_sequencer_hooks()
    {
        return sequencer_hooks;
    }

    void initialize()
    {
        visual::detail::reset();
        companion_clear();
        if (!lua_state)
        {
            lua_state = std::make_unique<sol::state>();
        }
        else
        {
            lua_state->collect_gc();
        }

        // Avoid a synchronous major collection in the middle of a vehicle or
        // particle update. Start a cycle at 120% of the live heap and do frequent
        // small steps (2^11 bytes of allocations) as temporary wrappers expire.
        lua_gc(lua_state->lua_state(), LUA_GCINC, 120, 200, 11);

        lua_state->open_libraries(
            sol::lib::base,
            sol::lib::package,
            sol::lib::coroutine,
            sol::lib::string,
            sol::lib::math,
            sol::lib::table,
            sol::lib::io);

        sol::state_view state_view(*lua_state);

        visual::global_function(state_view, "print", [&](sol::this_state s, const sol::variadic_args& args)
        {
            sol::state_view lua(s);
            sol::protected_function tostring_function =
                lua["tostring"];

            std::string line;
            line.reserve(256);
            for (size_t i = 0; i < args.size(); ++i)
            {
                sol::protected_function_result stringified =
                    tostring_function(args[i]);
                if (stringified.valid())
                {
                    if (sol::optional<const char*> text = stringified)
                    {
                        line += *text;
                    }
                    else
                    {
                        line += "[tostring error]";
                    }
                }
                else
                {
                    sol::error error = stringified;
                    line += "[error: ";
                    line += error.what();
                    line += "]";
                }

                if (i < args.size() - 1)
                {
                    line += "\t";
                }
            }

            SP_LOG_INFO("[Lua] %s", line.c_str());
        });

        visual::table Timer(state_view, "Timer");
        Timer["SetFPSLimit"]                    = &Timer::SetFpsLimit;
        Timer["GetFPSLimit"]                    = &Timer::GetFpsLimit;
        Timer["GetTimeMs"]                      = &Timer::GetTimeMs;
        Timer["GetTimeSec"]                     = &Timer::GetTimeSec;
        Timer["GetDeltaTimeMs"]                 = &Timer::GetDeltaTimeMs;
        Timer["GetDeltaTimeSec"]                = &Timer::GetDeltaTimeSec;
        Timer["GetDeltaTimeRealSec"]            = &Timer::GetDeltaTimeRealSec;
        Timer["GetSimTimeSec"]                  = &Timer::GetSimTimeSec;
        Timer["GetTimeScale"]                   = &Timer::GetTimeScale;
        Timer["SetTimeScale"]                   = &Timer::SetTimeScale;
        Timer["GetDeltaTimeSmoothedMs"]         = &Timer::GetDeltaTimeSmoothedMs;
        Timer["GetDeltaTimeSmoothedSec"]        = &Timer::GetDeltaTimeSmoothedSec;

        register_entity(state_view);
        register_components(state_view);
        register_world_helpers(state_view);
        register_hud(state_view);
        register_network(state_view);
        register_car_tuning(state_view);

        visual::enumeration<ComponentType>(state_view, "ComponentType", {
            {"AudioSource",              ComponentType::AudioSource},
            {"Camera",                   ComponentType::Camera},
            {"Light",                    ComponentType::Light},
            {"Physics",                  ComponentType::Physics},
            {"Render",               ComponentType::Render},
            {"Terrain",                  ComponentType::Terrain},
            {"Volume",                   ComponentType::Volume},
            {"Script",                   ComponentType::Script},
            {"ParticleSystem",           ComponentType::ParticleSystem},
            {"Spline",                   ComponentType::Spline},
            {"Text3D",                   ComponentType::Text3D},
            {"Animator",                 ComponentType::Animator},
            {"Ragdoll",                  ComponentType::Ragdoll},
            {"Navigation",               ComponentType::Navigation},
            {"NetworkSync",              ComponentType::NetworkSync},
            {"Destructible",             ComponentType::Destructible},
            {"Water",                    ComponentType::Water}
        });

        visual::enumeration<KeyCode>(state_view, "KeyCode", {
            {"F1", KeyCode::F1}, {"F2", KeyCode::F2}, {"F3", KeyCode::F3}, {"F4", KeyCode::F4}, {"F5", KeyCode::F5},
            {"F6", KeyCode::F6}, {"F7", KeyCode::F7}, {"F8", KeyCode::F8}, {"F9", KeyCode::F9}, {"F10", KeyCode::F10},
            {"F11", KeyCode::F11}, {"F12", KeyCode::F12},
            {"Alpha0", KeyCode::Alpha0}, {"Alpha1", KeyCode::Alpha1}, {"Alpha2", KeyCode::Alpha2}, {"Alpha3", KeyCode::Alpha3},
            {"Alpha4", KeyCode::Alpha4}, {"Alpha5", KeyCode::Alpha5}, {"Alpha6", KeyCode::Alpha6}, {"Alpha7", KeyCode::Alpha7},
            {"Alpha8", KeyCode::Alpha8}, {"Alpha9", KeyCode::Alpha9},
            {"Q", KeyCode::Q}, {"W", KeyCode::W}, {"E", KeyCode::E}, {"R", KeyCode::R}, {"T", KeyCode::T}, {"Y", KeyCode::Y},
            {"U", KeyCode::U}, {"I", KeyCode::I}, {"O", KeyCode::O}, {"P", KeyCode::P}, {"A", KeyCode::A}, {"S", KeyCode::S},
            {"D", KeyCode::D}, {"F", KeyCode::F}, {"G", KeyCode::G}, {"H", KeyCode::H}, {"J", KeyCode::J}, {"K", KeyCode::K},
            {"L", KeyCode::L}, {"Z", KeyCode::Z}, {"X", KeyCode::X}, {"C", KeyCode::C}, {"V", KeyCode::V}, {"B", KeyCode::B},
            {"N", KeyCode::N}, {"M", KeyCode::M},
            {"Esc", KeyCode::Esc}, {"Tab", KeyCode::Tab},
            {"Shift_Left", KeyCode::Shift_Left}, {"Shift_Right", KeyCode::Shift_Right},
            {"Ctrl_Left", KeyCode::Ctrl_Left}, {"Ctrl_Right", KeyCode::Ctrl_Right},
            {"Alt_Left", KeyCode::Alt_Left}, {"Alt_Right", KeyCode::Alt_Right},
            {"Space", KeyCode::Space}, {"CapsLock", KeyCode::CapsLock}, {"Backspace", KeyCode::Backspace},
            {"Enter", KeyCode::Enter}, {"Delete", KeyCode::Delete},
            {"Arrow_Left", KeyCode::Arrow_Left}, {"Arrow_Right", KeyCode::Arrow_Right},
            {"Arrow_Up", KeyCode::Arrow_Up}, {"Arrow_Down", KeyCode::Arrow_Down},
            {"Page_Up", KeyCode::Page_Up}, {"Page_Down", KeyCode::Page_Down},
            {"Home", KeyCode::Home}, {"End", KeyCode::End}, {"Insert", KeyCode::Insert},
            {"Click_Left", KeyCode::Click_Left}, {"Click_Middle", KeyCode::Click_Middle}, {"Click_Right", KeyCode::Click_Right},
            {"DPad_Up", KeyCode::DPad_Up}, {"DPad_Down", KeyCode::DPad_Down}, {"DPad_Left", KeyCode::DPad_Left}, {"DPad_Right", KeyCode::DPad_Right},
            {"Button_South", KeyCode::Button_South}, {"Button_East", KeyCode::Button_East},
            {"Button_West", KeyCode::Button_West}, {"Button_North", KeyCode::Button_North},
            {"Back", KeyCode::Back}, {"Guide", KeyCode::Guide}, {"Start", KeyCode::Start},
            {"Left_Stick", KeyCode::Left_Stick}, {"Right_Stick", KeyCode::Right_Stick},
            {"Left_Shoulder", KeyCode::Left_Shoulder}, {"Right_Shoulder", KeyCode::Right_Shoulder}
            });

        visual::table InputTable(state_view, "Input");
        InputTable["GetKey"]         = &Input::GetKey;
        InputTable["GetKeyDown"]     = &Input::GetKeyDown;
        InputTable["GetKeyUp"]       = &Input::GetKeyUp;
        InputTable["GetMouseDelta"]  = &Input::GetMouseDelta;
        InputTable["GetMouseWheelDelta"] = &Input::GetMouseWheelDelta;
        InputTable["GetGamepadThumbStickLeft"] = &Input::GetGamepadThumbStickLeft;
        InputTable["IsGamepadConnected"] = &Input::IsGamepadConnected;

        visual::table EngineTable(state_view, "Engine");
        EngineTable["IsEditorVisible"] = []() { return Engine::IsFlagSet(EngineMode::EditorVisible); };
        EngineTable["IsPlaying"]       = []() { return Engine::IsFlagSet(EngineMode::Playing); };
        EngineTable["IsPaused"]        = []() { return Engine::IsFlagSet(EngineMode::Paused); };
        EngineTable["Quit"]            = []() { Window::Close(); };

        visual::table SequencerTable(state_view, "Sequencer");
        SequencerTable["IsAvailable"] = []() { return static_cast<bool>(sequencer_hooks.play); };
        SequencerTable["Play"] = [](const std::string& name, sol::optional<Entity*> car) -> bool
        {
            if (!sequencer_hooks.play)
            {
                return false;
            }
            return sequencer_hooks.play(name, car && car.value() ? car.value()->GetObjectId() : 0);
        };
        SequencerTable["Stop"] = []()
        {
            if (sequencer_hooks.stop)
            {
                sequencer_hooks.stop();
            }
        };
        SequencerTable["IsPlaying"]   = []() { return sequencer_hooks.is_playing ? sequencer_hooks.is_playing() : false; };
        SequencerTable["GetTime"]     = []() { return sequencer_hooks.get_time ? sequencer_hooks.get_time() : 0.0f; };
        SequencerTable["GetDuration"] = []() { return sequencer_hooks.get_duration ? sequencer_hooks.get_duration() : 0.0f; };

        visual::table ConsoleTable(state_view, "Console");
        ConsoleTable["Set"] = [](const std::string& name, const std::string& value) -> bool
        {
            return ConsoleRegistry::Get().SetValueFromString(name, value);
        };
        ConsoleTable["Get"] = [](const std::string& name) -> sol::object
        {
            optional<string> value = ConsoleRegistry::Get().GetValueAsString(name);
            if (!value || !lua_state)
            {
                return sol::lua_nil;
            }
            return sol::make_object(*lua_state, *value);
        };

        register_math(state_view);
        register_world(state_view);
        register_car_physics(state_view);
        register_world_systems(state_view);

        visual::detail::finalize(state_view);
    }

    void collect_garbage()
    {
        if (lua_state)
        {
            lua_state->collect_gc();
        }
    }

    void shutdown()
    {
        companion_clear();
        sequencer_hooks = SequencerHooks();
        visual::detail::reset();
        if (lua_state)
        {
            lua_state->collect_gc();
            lua_state.reset();
        }
    }

    sol::state_view get_state()
    {
        SP_ASSERT(lua_state != nullptr);
        return sol::state_view(*lua_state);
    }

    bool execute_snippet(const std::string& code, std::optional<std::string>& out_result, std::string& out_error)
    {
        out_result.reset();
        out_error.clear();

        if (!lua_state)
        {
            out_error = "Lua state is not initialized";
            return false;
        }

        sol::state_view lua(*lua_state);
        sol::protected_function_result result = lua.safe_script(code, sol::script_pass_on_error);
        if (!result.valid())
        {
            const sol::error error = result;
            out_error = error.what();
            return false;
        }

        const sol::object return_value = result;
        if (return_value.valid() && return_value.get_type() != sol::type::lua_nil)
        {
            const sol::protected_function to_string = lua["tostring"];
            const sol::protected_function_result to_string_result = to_string(return_value);
            if (to_string_result.valid())
            {
                if (const sol::optional<std::string> as_string = to_string_result)
                {
                    out_result = *as_string;
                }
            }
        }

        return true;
    }

    void companion_load(const std::string& script_path)
    {
        if (!lua_state)
        {
            return;
        }

        sol::protected_function_result result = sol::state_view(*lua_state).safe_script_file(script_path);
        if (!result.valid())
        {
            sol::error error = result;
            SP_LOG_ERROR("world script %s failed: %s", script_path.c_str(), error.what());
            return;
        }
        sol::object returned = result;
        if (returned.is<sol::table>())
        {
            companion = returned.as<sol::table>();
        }
        SP_LOG_INFO("world script %s configured the world", script_path.c_str());
    }

    void companion_stop()
    {
        if (companion_started)
        {
            companion_started = false;
            companion_call("Stop");
        }
    }

    void companion_clear()
    {
        companion_stop();
        clear_car_tuning();
        companion = sol::lua_nil;
    }

    void companion_input()
    {
        if (companion_started) companion_call("Input");
    }

    void companion_draw()
    {
        if (companion_started) companion_call("Draw");
    }

    void companion_tick(float dt, bool is_playing)
    {
        if (!companion.valid())
        {
            return;
        }
        if (!is_playing)
        {
            companion_stop();
            return;
        }
        if (!companion_started)
        {
            companion_started = true;
            companion_call("Start");
        }
        companion_call("Tick", dt);
    }

    bool read_car_driver_motion(uint64_t car_id, float& out_seated)
    {
        if (!lua_state)
        {
            return false;
        }
        sol::state_view lua(*lua_state);
        if (!lua.lua_state())
        {
            return false;
        }
        sol::object object = lua["CarDriver"];
        if (!object.is<sol::table>())
        {
            return false;
        }
        sol::table motion     = object.as<sol::table>();
        sol::object car_field = motion["car"];
        uint64_t motion_car_id = 0;
        if (car_field.is<std::string>())
        {
            motion_car_id = std::strtoull(car_field.as<std::string>().c_str(), nullptr, 10);
        }
        else if (car_field.is<uint64_t>())
        {
            motion_car_id = car_field.as<uint64_t>();
        }
        if (motion_car_id != car_id)
        {
            return false;
        }
        sol::object seated_field = motion["seated"];
        if (!seated_field.is<float>())
        {
            return false;
        }
        out_seated = std::clamp(seated_field.as<float>(), 0.0f, 1.0f);
        return true;
    }
}
