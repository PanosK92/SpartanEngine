/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===========================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "mcp_commands_components.h"
#include "../car/car_physics.h"
#include "../commands/command_stack.h"
#include "../core/engine.h"
#include "../core/progress_tracker.h"
#include "../core/thread_pool.h"
#include "../core/timer.h"
#include "../core/window.h"
#include "../input/input.h"
#include "../math/vector2.h"
#include "../physics/physics_world.h"
#include "../profiling/profiler.h"
#include "../profiling/world_work.h"
#include "../rendering/renderer.h"
#include "../rhi/device.h"
#include "../rhi/shader.h"
#include "../scripting/scripting.h"
#include "../world/components/camera.h"
#include "../world/components/physics.h"
#include "../world/entity.h"
#include "../world/world.h"
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
//======================================

// engine state, play mode, undo, input injection, physics and lua
namespace spartan::mcp_engine
{
    using namespace mcp_common;
    using namespace mcp_components;

    namespace
    {
        std::string command_ping()
        {
            return "{\"ok\":true,\"version\":" + json_string(version::c_str()) + "}";
        }

        // edit, starting (play requested, entities still starting, nothing simulates yet), playing, paused
        const char* get_run_mode()
        {
            if (!Engine::IsFlagSet(EngineMode::Playing))
            {
                return "edit";
            }
            if (World::IsPlayBooting())
            {
                return "starting";
            }
            return Engine::IsFlagSet(EngineMode::Paused) ? "paused" : "playing";
        }

        const char* get_world_io()
        {
            if (World::IsSaving())
            {
                return "saving";
            }
            if (World::IsPreparing())
            {
                return "preparing";
            }
            return World::IsLoadingFromFile() ? "loading" : "idle";
        }

        std::string command_engine_status()
        {
            const std::string_view mode     = get_run_mode();
            const std::string_view world_io = get_world_io();
            const bool loading              = ProgressTracker::IsLoading();

            std::string json = "{\"ok\":true";
            json += ",\"version\":" + json_string(version::c_str());
            const std::filesystem::path working = std::filesystem::current_path();
            json += ",\"project_root\":" + json_string(working.generic_string());
            json += ",\"working_directory\":" + json_string(working.generic_string());
            // The loading worker assigns the new world path. Read it once the world is stable.
            const std::string world = world_io == "idle" ? World::GetFilePath() : std::string();
            json += ",\"world_path\":" + json_string(world.empty() ? world : (working / world).lexically_normal().generic_string());
            json += ",\"editor_visible\":" + json_bool(Engine::IsFlagSet(EngineMode::EditorVisible));
            json += ",\"headless\":" + json_bool(Engine::IsHeadless());
            json += ",\"mode\":" + json_string(std::string(mode));
            json += ",\"world_io\":" + json_string(std::string(world_io));
            json += ",\"ready\":" + json_bool(!loading && world_io == "idle" && mode != "starting");
            json += ",\"playing\":" + json_bool(Engine::IsFlagSet(EngineMode::Playing));
            json += ",\"paused\":" + json_bool(Engine::IsFlagSet(EngineMode::Paused));
            json += ",\"loading\":" + json_bool(loading);
            json += ",\"minimized\":" + json_bool(!Engine::IsHeadless() && Window::IsMinimized());
            json += ",\"fps\":" + std::to_string(Profiler::GetFps());
            json += ",\"fps_presented\":" + std::to_string(Profiler::GetFpsPresented());
            json += ",\"frame_generation\":" + json_bool(Profiler::IsFrameGenerating());
            json += ",\"frame_ms\":" + std::to_string(Profiler::GetFrameDurationMs());
            json += ",\"time_seconds\":" + std::to_string(Timer::GetTimeSec());
            json += ",\"frame_number\":" + std::to_string(Renderer::GetFrameNumber());
            if (Renderer::IsPathTracingActive())
                json += ",\"path_tracing_samples\":" + std::to_string(Renderer::GetPathTracingSampleCount());
            json += ",\"jobs_running\":" + json_bool(ThreadPool::AreTasksRunning());
            json += ",\"working_threads\":" + std::to_string(ThreadPool::GetWorkingThreadCount());
            uint32_t shaders_compiling = 0;
            for (const std::shared_ptr<RHI_Shader>& shader : Renderer::GetShaders())
            {
                shaders_compiling += shader && (shader->GetCompilationState() == RHI_ShaderCompilationState::Compiling || shader->IsReloading()) ? 1 : 0;
            }
            json += ",\"shaders_compiling\":" + std::to_string(shaders_compiling);
            json += ",\"pipelines_compiling\":" + std::to_string(RHI_Device::GetPipelineCompilingCount());
            json += "}";
            return json;
        }

        // a minimized window stops rendering, so screenshots and frame waits stall until it is restored
        std::string command_window_restore()
        {
            if (Engine::IsHeadless())
            {
                return json_error("headless instances have no visible window");
            }

            const bool was_minimized = Window::IsMinimized();
            if (was_minimized)
            {
                Window::Restore();
            }

            std::string json = "{\"ok\":true";
            json += ",\"was_minimized\":" + json_bool(was_minimized);
            json += ",\"minimized\":" + json_bool(Window::IsMinimized());
            json += "}";
            return json;
        }

        std::string command_engine_set_mode(const McpRequest& request)
        {
            if (const std::optional<std::string> mode = get_argument(request, "mode"))
            {
                if (*mode == "edit")
                {
                    Engine::SetFlag(EngineMode::Playing, false);
                }
                else if (*mode == "play")
                {
                    Engine::SetFlag(EngineMode::Playing, true);
                    Engine::SetFlag(EngineMode::Paused, false);
                }
                else if (*mode == "pause")
                {
                    if (!Engine::IsFlagSet(EngineMode::Playing))
                    {
                        return json_error("pause needs play mode, call engine_set_mode with mode play first");
                    }
                    Engine::SetFlag(EngineMode::Paused, true);
                }
                else if (*mode == "resume")
                {
                    Engine::SetFlag(EngineMode::Playing, true);
                    Engine::SetFlag(EngineMode::Paused, false);
                }
                else
                {
                    return json_error("invalid mode");
                }
            }

            const std::pair<const char*, EngineMode> flags[] =
            {
                { "playing", EngineMode::Playing },
                { "paused", EngineMode::Paused },
                { "editor_visible", EngineMode::EditorVisible }
            };

            for (const auto& [name, flag] : flags)
            {
                if (const std::optional<std::string> value = get_argument(request, name))
                {
                    bool parsed = false;
                    if (!parse_bool(*value, parsed))
                    {
                        return json_error(std::string("invalid ") + name);
                    }
                    if (flag == EngineMode::Paused && parsed && !Engine::IsFlagSet(EngineMode::Playing))
                    {
                        return json_error("paused needs play mode, also pass playing true");
                    }
                    Engine::SetFlag(flag, parsed);
                }
            }

            return command_engine_status();
        }

        std::string command_undo_redo(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("undo and redo require edit mode");
            }

            const std::optional<std::string> action_arg = get_argument(request, "action");
            if (!action_arg)
            {
                return json_error("missing action");
            }

            const std::string action = to_lower_copy(*action_arg);
            if (action == "undo")
            {
                CommandStack::Undo();
            }
            else if (action == "redo")
            {
                CommandStack::Redo();
            }
            else
            {
                return json_error("unknown undo action");
            }

            return "{\"ok\":true,\"action\":" + json_string(action) + "}";
        }

        // only headless instances can be closed remotely, a visible editor may hold a user's unsaved work
        std::string command_engine_quit(const McpRequest& request)
        {
            (void)request;
            if (!Engine::IsHeadless())
            {
                return json_error("engine_quit only closes headless instances, close a visible editor by hand");
            }

            Window::Close();
            return "{\"ok\":true,\"closing\":true}";
        }

        std::string input_status_json()
        {
            std::string held;
            for (uint32_t i = 0; i < Input::key_count; i++)
            {
                float seconds_left = 0.0f;
                if (Input::GetInjectedKey(static_cast<KeyCode>(i), seconds_left))
                {
                    held += held.empty() ? "" : ",";
                    held += "{\"key\":" + json_string(Input::GetKeyName(static_cast<KeyCode>(i))) + ",\"seconds_left\":" + json_number(seconds_left) + "}";
                }
            }

            const math::Vector2 motion = Input::GetInjectedMouseMotionRemaining();
            std::string json = "{\"ok\":true,\"held\":[" + held + "]";
            json += ",\"mouse_delta_remaining\":[" + json_number(motion.x) + "," + json_number(motion.y) + "]";
            json += ",\"blocked_by_ui\":" + json_bool(Input::IsBlockedByUi());
            json += ",\"gamepad_connected\":" + json_bool(Input::IsGamepadConnected());
            if (Camera* camera = World::GetCamera())
            {
                json += ",\"camera_controlled\":" + json_bool(camera->GetFlag(CameraFlags::IsControlled));
                json += ",\"degrees_per_pixel\":" + json_number(camera->GetMouseSensitivity());
            }
            json += "}";
            return json;
        }

        // virtual keyboard and mouse, see Input::InjectKey, nothing reaches the os so other windows are safe
        std::string command_input_inject(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            bool release = false;
            if (const std::optional<std::string> value = get_argument(request, "release"))
            {
                if (!parse_bool(*value, release))
                {
                    return json_error("invalid release");
                }
            }

            float duration = 0.1f;
            if (const std::optional<std::string> value = get_argument(request, "duration"))
            {
                if (!parse_float(*value, duration) || duration < 0.0f || duration > 60.0f)
                {
                    return json_error("duration must be 0 to 60 seconds");
                }
            }

            // validate everything before injecting anything
            std::vector<KeyCode> keys;
            if (const std::optional<std::string> value = get_argument(request, "keys"))
            {
                std::stringstream stream(*value);
                std::string part;
                while (std::getline(stream, part, ','))
                {
                    part.erase(0, part.find_first_not_of(" \t"));
                    part.erase(part.find_last_not_of(" \t") + 1);
                    if (part.empty())
                    {
                        continue;
                    }

                    KeyCode key;
                    if (!Input::GetKeyFromName(part, key))
                    {
                        return json_error("unknown key '" + part + "', use KeyCode names such as W, Shift_Left, Space, Arrow_Up, Click_Right");
                    }
                    keys.push_back(key);
                }
            }

            std::optional<math::Vector2> mouse_delta;
            if (const std::optional<std::string> value = get_argument(request, "mouse_delta"))
            {
                math::Vector2 parsed;
                if (!parse_vector2(*value, parsed))
                {
                    return json_error("invalid mouse_delta, expected [x, y] pixels");
                }
                mouse_delta = parsed;
            }

            std::optional<math::Vector2> wheel;
            if (const std::optional<std::string> value = get_argument(request, "wheel"))
            {
                math::Vector2 parsed;
                if (!parse_vector2(*value, parsed))
                {
                    return json_error("invalid wheel, expected [x, y] notches");
                }
                wheel = parsed;
            }

            if (release)
            {
                Input::ClearInjected();
            }
            for (KeyCode key : keys)
            {
                Input::InjectKey(key, duration);
            }
            if (mouse_delta)
            {
                Input::InjectMouseMotion(*mouse_delta, duration);
            }
            if (wheel)
            {
                Input::InjectMouseWheel(*wheel);
            }

            return input_status_json();
        }

        std::string command_physics_state(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Entity* entity = get_entity_from_request(request, error);
            if (entity == nullptr)
            {
                return json_error(error);
            }

            Physics* physics = entity->GetComponent<Physics>();
            if (physics == nullptr)
            {
                return json_error("physics component not found");
            }

            std::string json = "{\"ok\":true";
            json += ",\"entity\":" + entity_to_json_compact(entity);
            json += ",\"body_type\":" + json_string(body_type_to_name(physics->GetBodyType()));
            json += ",\"enabled\":" + json_bool(physics->IsEnabled());
            json += ",\"static\":" + json_bool(physics->IsStatic());
            json += ",\"kinematic\":" + json_bool(physics->IsKinematic());
            json += ",\"mass\":" + std::to_string(physics->GetMass());
            json += ",\"friction\":" + std::to_string(physics->GetFriction());
            json += ",\"friction_rolling\":" + std::to_string(physics->GetFrictionRolling());
            json += ",\"restitution\":" + std::to_string(physics->GetRestitution());
            json += ",\"center_of_mass\":" + json_vector3(physics->GetCenterOfMass());
            json += ",\"linear_velocity\":" + json_vector3(physics->GetLinearVelocity());
            json += ",\"grounded\":" + json_bool(physics->IsGrounded());
            if (Entity* ground = physics->GetGroundEntity())
            {
                json += ",\"ground_entity\":" + entity_to_json_compact(ground);
            }

            if (physics->GetBodyType() == BodyType::Custom)
            {
                json += ",\"vehicle\":{";
                json += "\"throttle\":" + std::to_string(CarPhysics::Get(*physics).GetVehicleThrottle());
                json += ",\"brake\":" + std::to_string(CarPhysics::Get(*physics).GetVehicleBrake());
                json += ",\"steering\":" + std::to_string(CarPhysics::Get(*physics).GetVehicleSteering());
                json += ",\"handbrake\":" + std::to_string(CarPhysics::Get(*physics).GetVehicleHandbrake());
                json += ",\"gear\":" + json_string(CarPhysics::Get(*physics).GetCurrentGearString());
                json += ",\"manual_shifting\":" + json_bool(CarPhysics::Get(*physics).GetManualTransmission());
                json += ",\"engine_rpm\":" + std::to_string(CarPhysics::Get(*physics).GetEngineRPM());
                json += ",\"boost_pressure\":" + std::to_string(CarPhysics::Get(*physics).GetBoostPressure());
                json += ",\"abs_active\":" + json_bool(CarPhysics::Get(*physics).IsAbsActiveAny());
                json += ",\"tc_active\":" + json_bool(CarPhysics::Get(*physics).IsTcActive());
                json += ",\"wheels\":[";
                for (uint32_t i = 0; i < static_cast<uint32_t>(WheelIndex::Count); i++)
                {
                    if (i != 0)
                    {
                        json += ",";
                    }
                    const WheelIndex wheel = static_cast<WheelIndex>(i);
                    json += "{";
                    json += "\"index\":" + std::to_string(i);
                    json += ",\"grounded\":" + json_bool(CarPhysics::Get(*physics).IsWheelGrounded(wheel));
                    json += ",\"compression\":" + std::to_string(CarPhysics::Get(*physics).GetWheelCompression(wheel));
                    json += ",\"slip_angle\":" + std::to_string(CarPhysics::Get(*physics).GetWheelSlipAngle(wheel));
                    json += ",\"slip_ratio\":" + std::to_string(CarPhysics::Get(*physics).GetWheelSlipRatio(wheel));
                    json += ",\"rpm\":" + std::to_string(CarPhysics::Get(*physics).GetWheelRPM(wheel));
                    json += ",\"temperature\":" + std::to_string(CarPhysics::Get(*physics).GetWheelTemperature(wheel));
                    json += ",\"wear\":" + std::to_string(CarPhysics::Get(*physics).GetWheelWear(wheel));
                    json += ",\"contact_point\":" + json_vector3(CarPhysics::Get(*physics).GetWheelContactPoint(wheel));
                    json += ",\"contact_normal\":" + json_vector3(CarPhysics::Get(*physics).GetWheelContactNormal(wheel));
                    json += "}";
                }
                json += "]}";
            }

            json += "}";
            return json;
        }

        std::string command_context_snapshot()
        {
            std::string json = "{\"ok\":true";
            json += ",\"status\":" + command_engine_status();
            json += ",\"world\":" + mcp_world::command_world_summary();
            json += ",\"selection\":" + mcp_entities::command_selection_get();
            json += ",\"camera\":" + mcp_camera::command_camera_snapshot();
            json += "}";
            return json;
        }

        std::string command_execute_lua(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("lua execution requires edit mode");
            }

            const std::optional<std::string> code = get_argument(request, "code");
            if (!code || code->empty())
            {
                return json_error("missing code");
            }

            std::optional<std::string> return_text;
            std::string lua_error;
            if (!scripting::execute_snippet(*code, return_text, lua_error))
            {
                return json_error("lua error, " + lua_error);
            }

            std::string json = "{\"ok\":true";
            if (return_text)
            {
                json += ",\"result\":" + json_string(*return_text);
            }
            json += "}";
            return json;
        }

        std::string command_world_work_snapshot()
        {
            std::string json = "{\"ok\":true,\"world_tick\":" + std::to_string(World::GetWorkCounterTick());
            const auto& counts = World::GetWorkCounters().values;
            for (size_t i = 0; i < counts.size(); ++i)
            {
                json += ",\"" + std::string(world_work_names[i]) + "\":" + std::to_string(counts[i]);
            }
            return json + "}";
        }

        std::string command_physics_work_snapshot()
        {
            const auto stats = PhysicsWorld::GetStepStatistics();
            std::string json = "{\"ok\":true,\"steps\":" + std::to_string(stats.steps);
            json += ",\"simulated_seconds\":" + std::to_string(stats.simulated_seconds);
            json += ",\"assisted_tasks\":" + std::to_string(stats.assisted_tasks);
            json += ",\"active_bodies\":" + std::to_string(stats.active_bodies);
            json += ",\"active_constraints\":" + std::to_string(stats.active_constraints);
            json += ",\"solver_rows\":" + std::to_string(stats.solver_rows);
            json += ",\"contact_pairs\":" + std::to_string(stats.contact_pairs);
            json += ",\"simulation_ms\":" + std::to_string(stats.simulation_ms);
            json += ",\"callbacks_ms\":" + std::to_string(stats.callbacks_ms);
            json += ",\"wait_ms\":" + std::to_string(stats.wait_ms);
            return json + "}";
        }
    }

    void Register()
    {
        RegisterMcpCommand("ping", [](const McpRequest&) { return command_ping(); });
        RegisterMcpCommand("engine_status", [](const McpRequest&) { return command_engine_status(); });
        RegisterMcpCommand("window_restore", [](const McpRequest&) { return command_window_restore(); });
        RegisterMcpCommand("engine_set_mode", command_engine_set_mode);
        RegisterMcpCommand("undo_redo", command_undo_redo);
        RegisterMcpCommand("context_snapshot", [](const McpRequest&) { return command_context_snapshot(); });
        RegisterMcpCommand("input_inject", command_input_inject);
        RegisterMcpCommand("engine_quit", command_engine_quit);
        RegisterMcpCommand("physics_state", command_physics_state);
        RegisterMcpCommand("execute_lua", command_execute_lua);
        RegisterMcpCommand("world_work_snapshot", [](const McpRequest&) { return command_world_work_snapshot(); });
        RegisterMcpCommand("physics_work_snapshot", [](const McpRequest&) { return command_physics_work_snapshot(); });
        RegisterMcpCommand("progress_snapshot", [](const McpRequest&) { return GetMcpProgressSnapshot(); });
    }
}
