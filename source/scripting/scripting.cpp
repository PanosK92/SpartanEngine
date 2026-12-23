/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================================
#include "pch.h"
#include "scripting.h"
#include "scripting_internal.h"
#include "scripting_hooks.h"
#include "visual/visual_api_reflection.h"
#include "../world/entity.h"
#include "../world/components/component.h"
#include "../input/input.h"
#include "../core/window.h"
#include "../commands/console/console_commands.h"
#include "../rendering/renderer.h"
#include "../rendering/render_thread.h"
#include "../rhi/device.h"
#include "../rhi/vendor_technology.h"
#include "../file_system/file_system.h"
SP_WARNINGS_OFF
#include <SDL3/SDL.h>
SP_WARNINGS_ON
//=============================================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan::scripting
{
    namespace
    {
        std::unique_ptr<lua_State, decltype(&lua_close)> lua_state(nullptr, lua_close);
        SequencerHooks sequencer_hooks;
        luau::Table companion;
        bool companion_started = false;

        using Upscaler = Renderer_AntiAliasing_Upsampling;

        // Script ticks can overlap the previous frame. Vendor SDK queries
        // and changes to render targets or temporal history must not.
        bool graphics_ready()
        {
            if (RenderThread::IsRenderThread() || !RHI_Device::GetSwapChain())
                return false;

            RenderThread::WaitForIdle();
            return !Renderer::IsStereoView();
        }

        bool supports_upscaler(Upscaler method)
        {
            const auto& caps = RHI_Device::Caps();
            switch (method)
            {
                case Upscaler::AA_Off_Upscale_Linear:
                case Upscaler::AA_Fxaa_Upscale_Linear:
                case Upscaler::AA_Taau_Upscale_Taau:       return true;
                case Upscaler::AA_Xess_Upscale_Xess:       return caps.xess;
                case Upscaler::AA_Fsr_Upscale_Fsr:         return RHI_VendorTechnology::FSR_IsAvailable();
                case Upscaler::AA_MetalFx_Upscale_MetalFx: return caps.metalfx;
                case Upscaler::AA_Dlss_Upscale_Dlss:
                {
                    if (!caps.dlss || !RHI_VendorTechnology::DLSS_IsReady())
                        return false;

                    // The NVIDIA device flag alone does not guarantee NGX
                    // could initialise or expose a mode for this output.
                    const auto& output = Renderer::GetResolutionOutput();
                    const uint32_t width  = static_cast<uint32_t>(output.x);
                    const uint32_t height = static_cast<uint32_t>(output.y);
                    uint32_t w = width;
                    uint32_t h = height;
                    return RHI_VendorTechnology::DLSS_SanitizeRenderResolution(w, h, width, height);
                }
            }
            return false;
        }

        bool supports_aether()
        {
            return RHI_Device::Caps().ray_tracing && !Renderer::IsStereoView();
        }

        // Keep 8x8 groups whole even in the half-width ray tracing passes.
        // Native output and an existing editor allocation are always legal.
        bool valid_game_size(uint32_t w, uint32_t h, uint32_t width, uint32_t height)
        {
            if (w < 64 || h < 64 || w > width || h > height || !RHI_Device::IsValidResolution(w, h))
                return false;
            return (w == width && h == height) ||
                (w % 16 == 0 && h % 8 == 0 && abs(static_cast<float>(w) * height / (static_cast<float>(h) * width) - 1.0f) <= 0.01f);
        }

        // The renderer floors both dimensions after applying a single scale.
        // Pick a value inside the shared interval to keep existing targets.
        bool render_subrect(uint32_t width, uint32_t height, float& scale)
        {
            const auto& target = Renderer::GetResolutionRender();
            if (width > target.x || height > target.y)
                return false;

            const float lower = max(width / target.x, height / target.y);
            const float upper = min((width + 1) / target.x, (height + 1) / target.y);
            scale = min(1.0f, (lower + upper) * 0.5f);
            return Renderer::GetScaledDimension(static_cast<uint32_t>(target.x), scale) == width &&
                   Renderer::GetScaledDimension(static_cast<uint32_t>(target.y), scale) == height;
        }

        void register_graphics(lua_State* state_view)
        {
            visual::table graphics(state_view, "Graphics");
            graphics["GetRenderResolutions"] = [](lua_State* lua)
            {
                luau::Table modes = luau::create_table(lua);
                if (!graphics_ready())
                    return modes;

                // These are internal frame sizes, including native output.
                // Display modes can have a different aspect from the viewport.
                const auto& output = Renderer::GetResolutionOutput();
                const uint32_t width  = static_cast<uint32_t>(output.x);
                const uint32_t height = static_cast<uint32_t>(output.y);
                const auto method = cvar_antialiasing_upsampling.GetValueAs<Upscaler>();
                const bool dlss = method == Upscaler::AA_Dlss_Upscale_Dlss && supports_upscaler(method);
                uint32_t count = 0;
                uint32_t last_height = 0;
                if (!width || !height) return modes;
                for (float ratio : { 0.5f, 0.6f, 2.0f / 3.0f, 0.8f, 1.0f })
                {
                    uint32_t w = width, h = height;
                    if (ratio < 1.0f)
                    {
                        // Prefer a uniform scale. For an odd-sized editor viewport
                        // choose the nearest aligned size within the aspect tolerance.
                        float best = numeric_limits<float>::max();
                        const int base = static_cast<int>(roundf(height * ratio / 8.0f));
                        for (int row = max(8, base - 5); row <= base + 5; ++row)
                        {
                            const uint32_t y = row * 8;
                            const uint32_t x = static_cast<uint32_t>(roundf(static_cast<float>(y) * width / height / 16)) * 16;
                            if (y <= last_height || y >= height || x < width / 2 || !valid_game_size(x, y, width, height))
                                continue;
                            const float sx = static_cast<float>(x) / width, sy = static_cast<float>(y) / height;
                            const float score = abs(sy - ratio) + 20.0f * abs(sx - sy);
                            if (score < best) { best = score; w = x; h = y; }
                        }
                        if (h == height) continue;
                    }
                    if (dlss)
                        RHI_VendorTechnology::DLSS_SanitizeRenderResolution(w, h, width, height);
                    if (h <= last_height || !valid_game_size(w, h, width, height))
                        continue;

                    modes.set(++count, luau::create_table_with(lua, "width", w, "height", h));
                    last_height = h;
                }
                return modes;
            };
            graphics["GetRenderResolution"] = [](lua_State* state)
            {
                const auto& render = Renderer::GetResolutionRender();
                const auto& requested = Renderer::GetResolutionRenderRequested();
                // The SDK may clamp a subrect to its minimum input dimensions.
                // Query it only while the previous frame is not using the SDK.
                const float scale = cvar_resolution_scale.GetValue() < 1.0f && graphics_ready()
                    ? Renderer::GetResolutionScale() : 1.0f;
                return luau::create_table_with(state,
                    "width",           Renderer::GetScaledDimension(static_cast<uint32_t>(render.x), scale),
                    "height",          Renderer::GetScaledDimension(static_cast<uint32_t>(render.y), scale),
                    "requestedWidth",  static_cast<uint32_t>(requested.x),
                    "requestedHeight", static_cast<uint32_t>(requested.y));
            };
            graphics["SetRenderResolution"] = [](uint32_t width, uint32_t height, std::optional<bool> resize_targets)
            {
                if (width < 64 || height < 64 || !RHI_Device::IsValidResolution(width, height) || !graphics_ready())
                    return false;
                const auto& output = Renderer::GetResolutionOutput();
                if (!resize_targets.value_or(false) && !valid_game_size(width, height, static_cast<uint32_t>(output.x), static_cast<uint32_t>(output.y)))
                    return false;

                // Scale within the allocated targets, as dynamic resolution does.
                // Only a larger/incompatible request or an explicit allocation
                // restore (e.g. Play/Stop) needs a resource resize.
                float scale = 1.0f;
                const bool reuse = !resize_targets.value_or(false) && render_subrect(width, height, scale);
                auto& console = ConsoleRegistry::Get();
                console.SetValueFromString("r.upscaler_max_input_height", "0");
                console.SetValueFromString("r.dynamic_resolution", "0");
                const auto& target = Renderer::GetResolutionRender();
                Renderer::SetResolutionRender(reuse ? static_cast<uint32_t>(target.x) : width,
                                              reuse ? static_cast<uint32_t>(target.y) : height);
                cvar_resolution_scale.SetValue(reuse ? scale : 1.0f);
                RHI_VendorTechnology::ResetHistory();
                Renderer::ResetTaauHistory();
                return true;
            };

            // Saves the next frame as a numbered png in the player's pictures folder. The hud is part of the
            // picture, so scripts that want it out stop drawing it until IsPhotoPending clears.
            graphics["TakePhoto"] = [](const std::string& album) -> std::optional<std::string>
            {
                if (album.empty() || album.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_- ") != std::string::npos)
                    return std::nullopt;
                if (Renderer::GetScreenshotSavesInFlight() > 0)
                    return std::nullopt;

                // the file system calls take plain ascii paths, anything else stays next to the game
                const char* pictures = SDL_GetUserFolder(SDL_FOLDER_PICTURES);
                std::string directory = pictures ? pictures : "";
                if (std::any_of(directory.begin(), directory.end(), [](unsigned char c) { return c > 127; }))
                    directory.clear();
                directory += album + "/";

                std::string path;
                for (uint32_t index = 1; path.empty() || FileSystem::Exists(path); index++)
                {
                    char name[32];
                    snprintf(name, sizeof(name), "photo_%04u.png", index);
                    path = directory + name;
                }
                if (!Renderer::Screenshot(path))
                    return std::nullopt;
                return path;
            };
            graphics["IsPhotoPending"] = [](const std::string& path)
            {
                return Renderer::GetScreenshotSavesInFlight() > 0 || !FileSystem::Exists(path);
            };

            graphics["GetUpscalers"] = [](lua_State* lua)
            {
                luau::Table options = luau::create_table(lua);
                if (!graphics_ready())
                    return options;

                uint32_t count = 0;
                const auto add = [&](Upscaler method, const char* label)
                {
                    if (supports_upscaler(method))
                        options.set(++count, luau::create_table_with(lua, "id", static_cast<uint32_t>(method), "label", label));
                };
                add(Upscaler::AA_Off_Upscale_Linear,      "Off (bilinear)");
                add(Upscaler::AA_Fxaa_Upscale_Linear,     "FXAA");
                add(Upscaler::AA_Taau_Upscale_Taau,       "TAAU");
                add(Upscaler::AA_Xess_Upscale_Xess,       "Intel XeSS");
                add(Upscaler::AA_Dlss_Upscale_Dlss,       "NVIDIA DLSS");
                add(Upscaler::AA_Fsr_Upscale_Fsr,         "AMD FSR");
                add(Upscaler::AA_MetalFx_Upscale_MetalFx, "Apple MetalFX");
                return options;
            };
            graphics["GetUpscaler"] = []() { return cvar_antialiasing_upsampling.GetValueAs<uint32_t>(); };
            graphics["SetUpscaler"] = [](uint32_t id)
            {
                if (!graphics_ready() || !supports_upscaler(static_cast<Upscaler>(id)))
                    return false;

                // Finish pending vendor work before changing the dispatch path.
                if (id == cvar_antialiasing_upsampling.GetValueAs<uint32_t>())
                    return true;
                RHI_Device::QueueWaitAll();
                return ConsoleRegistry::Get().SetValueFromString("r.antialiasing_upsampling", to_string(id));
            };
            graphics["IsAetherSupported"] = &supports_aether;
            // A temporary gameplay override. Zero restores the world's grid.
            graphics["SetAetherProbeSpacing"] = &Renderer::SetGiProbeSpacingOverride;
            graphics["GetAether"] = []()
            {
                return supports_aether() && (cvar_ray_traced_gi.GetValue() == 1.0f) &&
                       !cvar_path_tracing.GetValueAs<bool>() && !cvar_restir_pt.GetValueAs<bool>();
            };
            graphics["SetAether"] = [](bool enabled)
            {
                if (!graphics_ready() || !supports_aether())
                    return false;

                // The editor's Off and Aether modes both use deferred lighting.
                auto& console = ConsoleRegistry::Get();
                console.SetValueFromString("r.restir_pt", "0");
                console.SetValueFromString("r.path_tracing", "0");
                const bool applied = console.SetValueFromString("r.ray_traced_gi", enabled ? "1" : "0");
                RHI_VendorTechnology::ResetHistory();
                Renderer::ResetTaauHistory();
                return applied;
            };
        }

        void companion_call(const char* callback, std::optional<float> dt = std::nullopt)
        {
            if (!companion.valid())
            {
                return;
            }
            auto function = companion.get<luau::Function>(callback);
            if (!function.valid())
            {
                return;
            }
            luau::Result result = dt ? function(companion, *dt) : function(companion);
            if (!result.valid())
            {
                SP_LOG_ERROR("world script %s failed: %s", callback, result.error.c_str());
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
            lua_state.reset(luaL_newstate());
            luaL_openlibs(lua_state.get());
            register_libraries(lua_state.get());
            luau::register_objects(lua_state.get());
        }
        else
        {
            collect_garbage();
        }

        lua_State* state_view = lua_state.get();
        const lua_CFunction print = [](lua_State* state)
        {
            const int count = lua_gettop(state);
            std::string line;
            for (int i = 1; i <= count; ++i)
            {
                if (i > 1) line += "\t";
                lua_getglobal(state, "tostring");
                lua_pushvalue(state, i);
                const int status = lua_pcall(state, 1, 1, 0);
                const char* text = lua_tostring(state, -1);
                line += status == LUA_OK && text ? text : "[tostring error]";
                lua_pop(state, 1);
            }
            SP_LOG_INFO("[Lua] %s", line.c_str());
            return 0;
        };
        lua_pushcfunction(state_view, print, "print");
        lua_setglobal(state_view, "print");
        visual::detail::ParameterCapture args;
        args.type.primitive = "any";
        args.variadic = args.optional = true;
        visual::detail::add_function_raw("", "print", visual::ApiKind::Function, nullptr, &args, 1, nullptr, 0);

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
        InputTable["GetMouseCursorVisible"] = &Input::GetMouseCursorVisible;
        InputTable["SetMouseCursorVisible"] = &Input::SetMouseCursorVisible;
        InputTable["GetGamepadThumbStickLeft"] = &Input::GetGamepadThumbStickLeft;
        InputTable["GetGamepadThumbStickRight"] = &Input::GetGamepadThumbStickRight;
        InputTable["GetGamepadTriggerLeft"] = &Input::GetGamepadTriggerLeft;
        InputTable["GetGamepadTriggerRight"] = &Input::GetGamepadTriggerRight;
        InputTable["IsGamepadConnected"] = &Input::IsGamepadConnected;

        visual::table EngineTable(state_view, "Engine");
        EngineTable["IsEditorVisible"] = []() { return Engine::IsFlagSet(EngineMode::EditorVisible); };
        EngineTable["IsPlaying"]       = []() { return Engine::IsFlagSet(EngineMode::Playing); };
        EngineTable["IsPaused"]        = []() { return Engine::IsFlagSet(EngineMode::Paused); };
        EngineTable["Quit"]            = []() { Window::Close(); };

        visual::table SequencerTable(state_view, "Sequencer");
        SequencerTable["IsAvailable"] = []() { return static_cast<bool>(sequencer_hooks.play); };
        SequencerTable["Play"] = [](const std::string& name, std::optional<Entity*> car) -> bool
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
        ConsoleTable["Get"] = [](const std::string& name) -> luau::Value
        {
            optional<string> value = ConsoleRegistry::Get().GetValueAsString(name);
            if (!value || !lua_state)
            {
                return {};
            }
            return luau::make_value(lua_state.get(), *value);
        };

        register_graphics(state_view);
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
            lua_gc(lua_state.get(), LUA_GCCOLLECT, 0);
        }
    }

    void shutdown()
    {
        companion_clear();
        sequencer_hooks = SequencerHooks();
        visual::detail::reset();
        if (lua_state)
        {
            lua_gc(lua_state.get(), LUA_GCCOLLECT, 0);
            lua_state.reset();
        }
    }

    lua_State* get_state()
    {
        SP_ASSERT(lua_state != nullptr);
        return lua_state.get();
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

        luau::Result result = luau::run_source(lua_state.get(), code);
        if (!result.valid())
        {
            out_error = result.error;
            return false;
        }
        if (result.value.valid())
        {
            auto to_string = luau::globals(lua_state.get()).get<luau::Function>("tostring");
            luau::Result text = to_string(result.value);
            if (text.value.is<std::string>())
                out_result = text.value.as<std::string>();
        }

        return true;
    }

    void companion_load(const std::string& script_path)
    {
        if (!lua_state)
        {
            return;
        }

        luau::Result result = luau::run_file(lua_state.get(), script_path);
        if (!result.valid())
        {
            SP_LOG_ERROR("world script %s failed: %s", script_path.c_str(), result.error.c_str());
            return;
        }
        const auto& returned = result.value;
        if (returned.is<luau::Table>())
        {
            companion = returned.as<luau::Table>();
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
        companion = {};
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
        auto motion = luau::globals(lua_state.get()).get<luau::Table>("CarDriver");
        if (!motion.valid())
        {
            return false;
        }
        auto car_field = motion.get<luau::Value>("car");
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
        auto seated_field = motion.get<luau::Value>("seated");
        if (!seated_field.is<float>())
        {
            return false;
        }
        out_seated = std::clamp(seated_field.as<float>(), 0.0f, 1.0f);
        return true;
    }
}
