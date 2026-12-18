/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "../car/car_physics.h"
#include "mcp_commands_car.h"
#include "mcp/mcp_commands.h"
#include "mcp/mcp_commands_common.h"
#include "car/ai_driver.h"
#include "car/car.h"
#include "car/car_simulation.h"
#include "car/car_engine_sound_synthesis.h"
#include "car/racing_line.h"
#include "car/car_state.h"
#include "car/car_dirt.h"
#include "car/car_rain.h"
#include "car/car_presets.h"
#include "file_system/file_system.h"
#include "world/world.h"
#include "world/entity.h"
#include "world/components/physics.h"
#include "world/components/spline.h"
#include "world/components/race_driver.h"
#include "world/roads/road_race.h"
#include "world/components/camera.h"
#include "rendering/renderer.h"
#include "physics/physics_world.h"
#include "world/components/render.h"
#include "core/progress_tracker.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iomanip>

namespace spartan
{
    namespace
    {
        using namespace mcp_common;
        const char* car_view_to_name(CarView view)
        {
            switch (view)
            {
            case CarView::Chase: return "chase";
            case CarView::Hood:     return "hood";
            case CarView::Interior: return "interior";
            case CarView::Wheel:    return "wheel";
            }
            return "chase";
        }

        bool car_view_from_name(const std::string& name, CarView& view)
        {
            const std::string lower = to_lower_copy(name);
            if (lower == "chase")
            {
                view = CarView::Chase;
                return true;
            }
            if (lower == "hood")
            {
                view = CarView::Hood;
                return true;
            }
            if (lower == "interior" || lower == "cockpit" || lower == "cabin")
            {
                view = CarView::Interior;
                return true;
            }
            if (lower == "wheel")
            {
                view = CarView::Wheel;
                return true;
            }
            return false;
        }

        Car* find_car_from_request(const McpRequest& request, std::string& error)
        {
            const std::optional<std::string> id_arg = get_argument(request, "id");
            if (id_arg)
            {
                Entity* entity = get_entity_from_request(request, error);
                if (entity == nullptr)
                {
                    return nullptr;
                }

                for (Car* car : Car::GetAll())
                {
                    if (car == nullptr)
                    {
                        continue;
                    }
                    Entity* root = car->GetRootEntity();
                    Entity* body = car->GetBodyEntity();
                    if (root == entity || body == entity)
                    {
                        return car;
                    }
                    // prefab worlds parent the vehicle under an entity like player_car
                    if (root && root->GetParent() == entity)
                    {
                        return car;
                    }
                }

                error = "entity is not a drivable car";
                return nullptr;
            }

            Car* occupied = nullptr;
            Car* first_drivable = nullptr;
            int drivable_count = 0;
            for (Car* car : Car::GetAll())
            {
                if (car == nullptr || !car->IsDrivable() || !car->GetRootEntity())
                {
                    continue;
                }
                if (car->IsOccupied())
                {
                    if (occupied != nullptr)
                    {
                        error = "multiple occupied cars, pass id";
                        return nullptr;
                    }
                    occupied = car;
                }
                drivable_count++;
                if (first_drivable == nullptr)
                {
                    first_drivable = car;
                }
            }

            if (occupied != nullptr)
            {
                return occupied;
            }
            if (drivable_count == 1)
            {
                return first_drivable;
            }
            if (drivable_count == 0)
            {
                error = "no cars in world";
                return nullptr;
            }

            error = "multiple cars, pass id";
            return nullptr;
        }

        constexpr float tire_psi_per_bar = 14.503774f;

        std::string car_status_json(Car* car)
        {
            Entity* root = car->GetRootEntity();
            Physics* physics = root ? root->GetComponent<Physics>() : nullptr;

            std::string json = "{\"ok\":true";
            if (root)
            {
                json += ",\"entity\":" + entity_to_json_compact(root);
            }
            json += ",\"occupied\":" + json_bool(car->IsOccupied()); json += ",\"spectated\":" + json_bool(car->IsSpectated());
            uint32_t decal_count = 0;
            uint32_t scratch_count = 0;
            std::string scratches = "[";
            if (root)
            {
                std::vector<Entity*> receivers;
                root->GetDescendants(&receivers);
                receivers.push_back(root);
                for (Entity* receiver : receivers)
                    if (Render* render = receiver->GetComponent<Render>())
                    {
                        decal_count += render->GetDecalCount();
                        for (const auto& decal : render->GetDecals())
                        {
                            if (decal.parameters.kind != 1) continue;
                            if (scratch_count++) scratches += ",";
                            const auto projector = decal.parameters.world_to_decal.Inverted();
                            const auto position = receiver->GetMatrix() * (projector * math::Vector3::Zero);
                            const auto normal = (receiver->GetMatrix() * (projector * math::Vector3::Forward) - position).Normalized();
                            scratches += "{\"receiver_id\":" + json_string(std::to_string(receiver->GetObjectId()));
                            scratches += ",\"receiver_name\":" + json_string(receiver->GetObjectName());
                            scratches += ",\"position\":" + json_vector3(position);
                            scratches += ",\"normal\":" + json_vector3(normal) + "}";
                        }
                    }
            }
            json += ",\"decal_count\":" + std::to_string(decal_count);
            json += ",\"scratch_count\":" + std::to_string(scratch_count);
            json += ",\"scratches\":" + scratches + "]";
            const bool carries_dirt = root && root == CarRain::GetBakedRoot();
            json += ",\"dirt_atlas\":" + json_bool(carries_dirt);
            json += ",\"dirt_coverage\":" + std::to_string(carries_dirt ? CarDirt::GetCoverage() : 0.0f);
            json += ",\"paint_cut\":" + std::to_string(carries_dirt ? CarDirt::GetDamage(0.0f) : 0.0f);
            json += ",\"paint_to_steel\":" + std::to_string(carries_dirt ? CarDirt::GetDamage(0.85f) : 0.0f);
            json += ",\"mcp_controlled\":" + json_bool(car->IsExternallyControlled());
            json += ",\"view\":" + json_string(car_view_to_name(car->GetCurrentView()));
            json += ",\"show_telemetry\":" + json_bool(car->GetShowTelemetry());
            json += ",\"headlights\":" + std::to_string(static_cast<int>(car->GetHeadlights()));
            json += ",\"rear_lamps\":" + json_bool(car->GetRearLamps());
            json += ",\"playing\":" + json_bool(Engine::IsFlagSet(EngineMode::Playing));
            if (physics && physics->GetBodyType() == BodyType::Custom)
            {
                const math::Vector3 velocity = physics->GetLinearVelocity();
                json += ",\"throttle\":" + std::to_string(CarPhysics::Get(*physics).GetVehicleThrottle());
                json += ",\"brake\":" + std::to_string(CarPhysics::Get(*physics).GetVehicleBrake());
                json += ",\"steering\":" + std::to_string(CarPhysics::Get(*physics).GetVehicleSteering());
                json += ",\"handbrake\":" + std::to_string(CarPhysics::Get(*physics).GetVehicleHandbrake());
                json += ",\"gear\":" + json_string(CarPhysics::Get(*physics).GetCurrentGearString());
                json += ",\"manual_shifting\":" + json_bool(CarPhysics::Get(*physics).GetManualTransmission());
                json += ",\"engine_rpm\":" + std::to_string(CarPhysics::Get(*physics).GetEngineRPM());
                json += ",\"speed_kmh\":" + std::to_string(velocity.Length() * 3.6f);
                json += ",\"position\":" + json_vector3(root->GetPosition());
                json += ",\"linear_velocity\":" + json_vector3(velocity);
                json += ",\"abs_active\":" + json_bool(CarPhysics::Get(*physics).IsAbsActiveAny());
                json += ",\"tc_active\":" + json_bool(CarPhysics::Get(*physics).IsTcActive());
                json += ",\"tire_pressure_bar\":" + std::to_string(CarPhysics::Get(*physics).GetTirePressure());
                json += ",\"tire_pressure_psi\":" + std::to_string(CarPhysics::Get(*physics).GetTirePressure() * tire_psi_per_bar);
                json += ",\"tire_pressure_optimal_bar\":" + std::to_string(CarPhysics::Get(*physics).GetTirePressureOptimal());
            }
            if (const AiDriver* driver = car->GetAiDriver())
            {
                const AiDriverStats& stats = driver->GetStats();
                json += ",\"ai_driver\":{\"track_id\":" + json_string(std::to_string(driver->GetLine()->GetTrackEntityId()));
                json += ",\"difficulty\":" + json_string(AiDifficultyToString(driver->GetSettings().difficulty));
                json += ",\"skill\":" + std::to_string(driver->GetSettings().skill);
                json += ",\"aggression\":" + std::to_string(driver->GetSettings().aggression);
                json += ",\"lap\":" + std::to_string(stats.lap) + ",\"resets\":" + std::to_string(stats.resets);
                json += ",\"overtakes\":" + std::to_string(stats.overtakes);
                json += ",\"lap_time\":" + std::to_string(stats.lap_time) + ",\"last_lap_time\":" + std::to_string(stats.last_lap_time);
                json += ",\"best_lap_time\":" + std::to_string(stats.best_lap_time) + ",\"ideal_lap\":" + std::to_string(stats.ideal_lap);
                json += ",\"distance\":" + std::to_string(stats.distance) + ",\"travelled\":" + std::to_string(stats.travelled) + ",\"line_error\":" + std::to_string(stats.line_error);
                json += ",\"tracking_error\":" + std::to_string(stats.tracking_error) + ",\"max_tracking_error\":" + std::to_string(stats.max_tracking_error);
                json += ",\"road_clearance\":" + std::to_string(stats.road_clearance) + ",\"offroad_time\":" + std::to_string(stats.offroad_time);
                json += ",\"lateral_g\":" + std::to_string(stats.lateral_g) + ",\"longitudinal_g\":" + std::to_string(stats.longitudinal_g);
                json += ",\"following\":" + json_bool(stats.following) + ",\"passing\":" + json_bool(stats.passing);
                json += ",\"defending\":" + json_bool(stats.defending) + ",\"slipstreaming\":" + json_bool(stats.slipstreaming);
                json += ",\"target_kmh\":" + std::to_string(stats.target_kmh) + "}";
            }
            else
            {
                json += ",\"ai_driver\":null";
            }
            json += "}";
            return json;
        }

        // the racing line of a spline road, shared with a race on that road or with earlier drivers so every car races the same line
        std::shared_ptr<RacingLine> find_racing_line(const std::optional<std::string>& track, std::string& error)
        {
            if (!track)
                if (auto course = road_race::ActiveLine())
                    return course;

            Entity* track_entity = nullptr;
            if (track)
            {
                uint64_t id = 0;
                if (parse_uint64(*track, id))
                {
                    track_entity = World::GetEntityById(id);
                }
                else
                {
                    track_entity = find_entity_by_name_unique(*track, true, error);
                    if (!track_entity)
                    {
                        track_entity = find_entity_by_name_unique(*track, false, error);
                    }
                }
                if (!track_entity)
                {
                    error = "track not found";
                    return nullptr;
                }
            }

            for (Entity* entity : World::GetEntities())
            {
                RaceDriver* race = entity ? entity->GetComponent<RaceDriver>() : nullptr;
                if (race && race->GetRacingLine() && (!track_entity || race->GetRacingLine()->GetTrackEntityId() == track_entity->GetObjectId()))
                {
                    return race->GetRacingLine();
                }
            }
            if (!track_entity)
            {
                error = "no race is running, pass track with a spline road id or name";
                return nullptr;
            }
            Spline* road = track_entity->GetComponent<Spline>();
            std::shared_ptr<RacingLine> line = road ? road->GetRacingLine() : nullptr;
            if (!line)
            {
                error = "track is not a spline road with at least three control points";
                return nullptr;
            }
            return line;
        }

        std::string command_vehicle_ai(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!Engine::IsFlagSet(EngineMode::Playing))
            {
                return json_error("vehicle ai requires play mode");
            }

            // Fleet-wide live difficulty / restart control when all=true is passed
            bool apply_all = false;
            if (const std::optional<std::string> value = get_argument(request, "all"))
            {
                if (!parse_bool(*value, apply_all))
                {
                    return json_error("invalid all");
                }
            }
            if (apply_all)
            {
                if (const std::optional<std::string> diff_str = get_argument(request, "difficulty"))
                {
                    AiDifficulty diff = AiDifficulty::Pro;
                    if (!AiDifficultyFromString(*diff_str, diff))
                    {
                        return json_error("invalid difficulty (use rookie, club, pro, expert, senna)");
                    }
                    RaceDriver::SetAllDifficulty(diff);
                }
                if (const std::optional<std::string> agg_str = get_argument(request, "aggression"))
                {
                    float agg = 0.65f;
                    if (!parse_float(*agg_str, agg))
                    {
                        return json_error("invalid aggression");
                    }
                    for (Entity* entity : World::GetEntities())
                    {
                        RaceDriver* driver = entity && entity->IsActive() ? entity->GetComponent<RaceDriver>() : nullptr;
                        if (driver)
                        {
                            driver->SetAggression(agg);
                        }
                    }
                }
                bool restart = false;
                if (const std::optional<std::string> val = get_argument(request, "restart"))
                {
                    if (parse_bool(*val, restart) && restart)
                    {
                        RaceDriver::RestartAllRaces();
                    }
                }
                return "{\"ok\":true,\"difficulty\":" + json_string(AiDifficultyToString(RaceDriver::GetCurrentRaceDifficulty())) + "}";
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }

            bool stop = false;
            if (const std::optional<std::string> value = get_argument(request, "stop"))
            {
                if (!parse_bool(*value, stop))
                {
                    return json_error("invalid stop");
                }
            }
            if (stop)
            {
                car->SetAiDriver(nullptr);
                return car_status_json(car);
            }

            AiDriver* existing = car->GetAiDriver();
            AiDriverSettings settings = existing ? existing->GetSettings() : AiDriverSettings{};
            const std::optional<std::string> diff_str = get_argument(request, "difficulty");
            if (diff_str)
            {
                AiDifficulty diff = AiDifficulty::Pro;
                if (!AiDifficultyFromString(*diff_str, diff))
                {
                    return json_error("invalid difficulty (use rookie, club, pro, expert, senna)");
                }
                settings.difficulty = diff;
                settings.skill      = AiDifficultyDefaultSkill(diff);
                settings.aggression = AiDifficultyDefaultAggression(diff);
            }

            const std::pair<const char*, float*> floats[] =
            {
                { "skill",        &settings.skill },
                { "aggression",   &settings.aggression },
                { "max_speed",    &settings.max_speed },
                { "launch_delay", &settings.launch_delay }
            };
            for (const auto& [name, target] : floats)
            {
                if (const std::optional<std::string> value = get_argument(request, name))
                {
                    if (!parse_float(*value, *target))
                    {
                        return json_error(std::string("invalid ") + name);
                    }
                    if (!diff_str && std::string(name) == "skill")
                    {
                        settings.difficulty = AiDifficultyFromSkill(settings.skill);
                    }
                }
            }
            const std::pair<const char*, bool*> flags[] = { { "learning", &settings.learning }, { "verbose", &settings.verbose } };
            for (const auto& [name, target] : flags)
            {
                if (const std::optional<std::string> value = get_argument(request, name))
                {
                    if (!parse_bool(*value, *target))
                    {
                        return json_error(std::string("invalid ") + name);
                    }
                }
            }

            const std::optional<std::string> track_arg = get_argument(request, "track");
            if (existing && !track_arg)
            {
                existing->ApplySettings(settings);
                return car_status_json(car);
            }

            std::shared_ptr<RacingLine> line = find_racing_line(track_arg, error);
            if (!line)
            {
                return json_error(error);
            }

            car->SetAiDriver(std::make_unique<AiDriver>(line, settings));
            return car_status_json(car);
        }

        std::string command_vehicle_set_tire_pressure(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }
            Physics* physics = car->GetRootEntity() ? car->GetRootEntity()->GetComponent<Physics>() : nullptr;
            ::car::Simulation* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
            if (!simulation)
            {
                return json_error("vehicle has no simulation, enter play mode first");
            }

            float bar = 0.0f;
            const std::optional<std::string> psi_arg = get_argument(request, "psi");
            const std::optional<std::string> bar_arg = get_argument(request, "bar");
            if (psi_arg.has_value() == bar_arg.has_value())
            {
                return json_error("pass exactly one of psi or bar");
            }
            if (!parse_float(psi_arg ? *psi_arg : *bar_arg, bar) || !std::isfinite(bar) || bar <= 0.0f)
            {
                return json_error("pressure must be a positive number");
            }
            if (psi_arg)
            {
                bar /= tire_psi_per_bar;
            }

            simulation->set_tire_pressure(bar);
            return car_status_json(car);
        }

        std::string command_vehicle_list()
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string json = "{\"ok\":true,\"cars\":[";
            bool first = true;
            for (Car* car : Car::GetAll())
            {
                if (car == nullptr || !car->IsDrivable() || car->GetRootEntity() == nullptr)
                {
                    continue;
                }
                if (!first)
                {
                    json += ",";
                }
                first = false;

                Entity* root = car->GetRootEntity();
                Physics* physics = root->GetComponent<Physics>();
                Entity* parent = root->GetParent();
                json += "{";
                json += "\"id\":" + json_string(std::to_string(root->GetObjectId()));
                json += ",\"name\":" + json_string(root->GetObjectName());
                if (parent)
                {
                    json += ",\"parent_id\":" + json_string(std::to_string(parent->GetObjectId()));
                    json += ",\"parent_name\":" + json_string(parent->GetObjectName());
                }
                json += ",\"occupied\":" + json_bool(car->IsOccupied()); json += ",\"spectated\":" + json_bool(car->IsSpectated());
                json += ",\"mcp_controlled\":" + json_bool(car->IsExternallyControlled());
                json += ",\"view\":" + json_string(car_view_to_name(car->GetCurrentView()));
                json += ",\"position\":" + json_vector3(root->GetPosition());
                if (physics)
                {
                    json += ",\"speed_kmh\":" + std::to_string(physics->GetLinearVelocity().Length() * 3.6f);
                }
                json += "}";
            }
            json += "]}";
            return json;
        }

        std::string command_vehicle_get(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }
            return car_status_json(car);
        }

        std::string command_vehicle_dyno(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading()) return json_error("world is loading");
            std::string error;
            Car* vehicle = find_car_from_request(request, error);
            if (!vehicle || !vehicle->GetRootEntity()) return json_error(error);
            auto* physics = vehicle->GetRootEntity()->GetComponent<Physics>();
            auto* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
            if (!simulation) return json_error("vehicle has no simulation");
            auto& d = simulation->dyno;
            const std::string action = get_argument(request, "action").value_or("status");
            if (action == "stop")
            {
                if (!d.mounted) return json_error("vehicle is not mounted on the dyno");
                simulation->stop_dyno();
            }
            else if (action == "start")
            {
                if (!d.mounted || !Engine::IsFlagSet(EngineMode::Playing)) return json_error("load Dyno world and enter play mode first");
                if (d.running) return json_error("dyno is already running");
                auto read = [&](const char* key, float& target)
                {
                    if (const auto value = get_argument(request, key)) return parse_float(*value, target) && std::isfinite(target);
                    return true;
                };
                float start = d.start_rpm, end = d.end_rpm, seconds = d.sweep_seconds, throttle = d.throttle;
                float gear = static_cast<float>(d.gear - 1);
                bool sweep = d.sweep;
                if (!read("start_rpm", start) || !read("end_rpm", end) || !read("seconds", seconds)
                    || !read("throttle", throttle) || !read("gear", gear)
                    || gear < 1 || gear > simulation->get_spec().gear_count - 2 || floorf(gear) != gear)
                    return json_error("invalid dyno parameters");
                if (const auto value = get_argument(request, "sweep"))
                    if (!parse_bool(*value, sweep)) return json_error("invalid sweep boolean");
                d.start_rpm = start; d.end_rpm = end; d.sweep_seconds = seconds; d.throttle = throttle;
                d.gear = static_cast<int>(gear) + 1; d.sweep = sweep;
                if (!simulation->start_dyno()) return json_error(d.status);
            }
            else if (action == "select")
            {
                if (!d.mounted || d.running) return json_error("select requires an idle mounted dyno");
                const auto name = get_argument(request, "car");
                const car::car_definition* definition = nullptr;
                for (const auto& entry : car::preset_registry)
                    if (name && *name == entry.name) definition = entry.definition;
                if (!definition) return json_error("unknown car; use the exact catalog name");
                if (definition != vehicle->GetDefinition())
                {
                    if (!d.samples.empty()) { d.previous_samples = d.samples; d.previous_car = d.car_name; }
                    d.samples.clear();
                    simulation->mount_dyno(false);
                    vehicle->LoadDefinition(definition);
                    simulation->mount_dyno(true);
                    d.car_name = simulation->get_spec().name;
                    d.export_path.clear(); d.status = "Ready";
                }
            }
            else if (action != "status") return json_error("action must be status, start, stop or select");
            std::string json = "{\"ok\":true,\"fixture\":\"speed_controlled_hub\",\"running\":" + std::string(d.running ? "true" : "false");
            json += ",\"status\":" + json_string(d.status) + ",\"car\":" + json_string(d.car_name);
            json += ",\"time_s\":" + std::to_string(d.time) + ",\"samples\":" + std::to_string(d.samples.size());
            json += ",\"csv\":" + json_string(d.export_path);
            if (!d.samples.empty())
            {
                const auto& s = d.samples.back();
                json += ",\"rpm\":" + std::to_string(s.rpm) + ",\"axle_kw\":" + std::to_string(s.axle_kw);
                json += ",\"axle_nm\":" + std::to_string(s.axle_nm) + ",\"combustion_kw\":" + std::to_string(s.combustion_kw);
                json += ",\"engine_net_nm\":" + std::to_string(s.engine_net_nm) + ",\"engine_net_kw\":" + std::to_string(s.engine_net_kw);
            }
            return json + "}";
        }

        std::string command_vehicle_enter(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!Engine::IsFlagSet(EngineMode::Playing))
            {
                return json_error("vehicle enter requires play mode");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }

            bool mcp_controlled = true;
            if (const std::optional<std::string> value = get_argument(request, "mcp_controlled"))
            {
                if (!parse_bool(*value, mcp_controlled))
                {
                    return json_error("invalid mcp_controlled");
                }
            }

            if (!car->IsOccupied())
            {
                car->Enter();
            }
            if (!car->IsOccupied())
            {
                return json_error("failed to enter car");
            }

            car->SetExternallyControlled(mcp_controlled);
            return car_status_json(car);
        }

        std::string command_vehicle_exit(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }

            if (car->IsOccupied())
            {
                car->Exit();
            }
            car->SetExternallyControlled(false);
            return car_status_json(car);
        }

        std::string command_vehicle_spectate(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!Engine::IsFlagSet(EngineMode::Playing))
            {
                return json_error("vehicle spectate requires play mode");
            }

            // stop: true hands the camera back to the player on foot
            bool stop = false;
            if (const std::optional<std::string> value = get_argument(request, "stop"))
            {
                if (!parse_bool(*value, stop))
                {
                    return json_error("invalid stop");
                }
            }
            if (stop)
            {
                if (Car* viewed = Car::GetViewed(); viewed && viewed->IsSpectated())
                {
                    viewed->StopSpectating();
                }
                return "{\"ok\":true,\"spectating\":false}";
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }
            if (car->IsOccupied())
            {
                return json_error("the player drives this car, spectate another one");
            }

            bool telemetry = true;
            if (const std::optional<std::string> value = get_argument(request, "telemetry"))
            {
                if (!parse_bool(*value, telemetry))
                {
                    return json_error("invalid telemetry");
                }
            }
            car->Spectate();
            if (!car->IsSpectated())
            {
                return json_error("failed to spectate car");
            }
            car->SetShowTelemetry(telemetry);
            return car_status_json(car);
        }

        std::string command_vehicle_set_input(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!Engine::IsFlagSet(EngineMode::Playing))
            {
                return json_error("vehicle input requires play mode");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }
            if (!car->IsOccupied())
            {
                return json_error("car is not occupied, call vehicle_enter first");
            }

            car->SetExternallyControlled(true);

            if (const std::optional<std::string> value = get_argument(request, "throttle"))
            {
                float parsed = 0.0f;
                if (!parse_float(*value, parsed))
                {
                    return json_error("invalid throttle");
                }
                car->SetThrottle(std::clamp(parsed, 0.0f, 1.0f));
            }
            if (const std::optional<std::string> value = get_argument(request, "brake"))
            {
                float parsed = 0.0f;
                if (!parse_float(*value, parsed))
                {
                    return json_error("invalid brake");
                }
                car->SetBrake(std::clamp(parsed, 0.0f, 1.0f));
            }
            if (const std::optional<std::string> value = get_argument(request, "steering"))
            {
                float parsed = 0.0f;
                if (!parse_float(*value, parsed))
                {
                    return json_error("invalid steering");
                }
                car->SetSteering(std::clamp(parsed, -1.0f, 1.0f));
            }
            if (const std::optional<std::string> value = get_argument(request, "handbrake"))
            {
                float parsed = 0.0f;
                if (!parse_float(*value, parsed))
                {
                    return json_error("invalid handbrake");
                }
                car->SetHandbrake(std::clamp(parsed, 0.0f, 1.0f));
            }

            return car_status_json(car);
        }

        std::string command_vehicle_shift(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!Engine::IsFlagSet(EngineMode::Playing))
            {
                return json_error("vehicle shift requires play mode");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }

            Entity* root = car->GetRootEntity();
            Physics* physics = root ? root->GetComponent<Physics>() : nullptr;
            if (!physics || physics->GetBodyType() != BodyType::Custom)
            {
                return json_error("vehicle physics not found");
            }

            const std::optional<std::string> action_arg = get_argument(request, "action");
            if (!action_arg)
            {
                return json_error("missing action");
            }

            const std::string action = to_lower_copy(*action_arg);
            if (action == "manual" || action == "automatic")
            {
                CarPhysics::Get(*physics).SetManualTransmission(action == "manual");
                return car_status_json(car);
            }
            if (action != "up" && action != "down" && action != "neutral")
                return json_error("action must be up, down, neutral, manual, or automatic");
            auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
            if (!simulation) return json_error("vehicle simulation not found");
            if (!CarPhysics::Get(*physics).GetManualTransmission())
                return json_error("manual shifting is disabled; select action=manual before requesting a gear");
            if (simulation->get_is_shifting())
                return json_error("gear change already in progress");
            const int previous_gear = simulation->get_current_gear();
            if (action == "up")
            {
                CarPhysics::Get(*physics).ShiftUp();
            }
            else if (action == "down")
            {
                CarPhysics::Get(*physics).ShiftDown();
            }
            else if (action == "neutral")
            {
                CarPhysics::Get(*physics).ShiftToNeutral();
            }
            if (simulation->get_current_gear() == previous_gear && action != "neutral")
                return json_error("gear request exceeds the available gear range");

            car->SetExternallyControlled(true);
            return car_status_json(car);
        }

        std::string command_vehicle_reset(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }

            car->ResetToSpawn();
            car->SetThrottle(0.0f);
            car->SetBrake(0.0f);
            car->SetSteering(0.0f);
            car->SetHandbrake(1.0f);
            return car_status_json(car);
        }

        std::string command_vehicle_set_view(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }

            const std::optional<std::string> view_arg = get_argument(request, "view");
            if (!view_arg)
            {
                return json_error("missing view");
            }

            const std::string view_name = to_lower_copy(*view_arg);
            if (view_name == "cycle" || view_name == "next")
            {
                car->CycleView();
            }
            else
            {
                CarView view = CarView::Chase;
                if (!car_view_from_name(view_name, view))
                {
                    return json_error("view must be chase, hood, interior, wheel, or cycle");
                }
                car->SetView(view);
            }

            return car_status_json(car);
        }

        std::string command_vehicle_set_car(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }

            const std::optional<std::string> name = get_argument(request, "car");
            if (!name)
            {
                return json_error("missing car, a catalog name or a .car file name");
            }

            const std::string wanted = to_lower_copy(*name);
            const car::car_definition* definition = nullptr;
            for (const car::preset_entry& entry : car::preset_registry)
            {
                const std::string stem = to_lower_copy(FileSystem::GetFileNameWithoutExtensionFromFilePath(entry.definition->file_path));
                if (to_lower_copy(entry.name) == wanted || stem == wanted)
                {
                    definition = entry.definition;
                    break;
                }
            }

            if (!definition)
            {
                return json_error("unknown car " + *name + ", the catalog lists the .car files next to the loaded cars");
            }

            // asking for the car it already drives means the .car file was edited, parse it again
            bool reload = definition == car->GetDefinition();
            if (const std::optional<std::string> reload_arg = get_argument(request, "reload"))
            {
                if (!parse_bool(*reload_arg, reload))
                {
                    return json_error("reload must be true or false");
                }
            }
            if (reload)
            {
                const car::car_definition* reloaded = car::load_car_file(definition->file_path, true);
                if (!reloaded)
                {
                    return json_error("failed to reload " + definition->file_path + ", see console_read for the parse or validation error");
                }
                definition = reloaded;
            }

            car->LoadDefinition(definition);
            std::string json = car_status_json(car);
            json.insert(json.size() - 1, ",\"reloaded\":" + json_bool(reload));
            return json;
        }

        std::string command_vehicle_openings(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (car == nullptr)
            {
                return json_error(error);
            }

            const std::optional<std::string> name = get_argument(request, "name");
            if (const std::optional<std::string> action = get_argument(request, "action"))
            {
                const std::string action_name = to_lower_copy(*action);
                if (action_name == "toggle")
                {
                    car->ToggleOpenings();
                }
                else if (action_name == "open" || action_name == "close" || action_name == "set")
                {
                    float target = action_name == "open" ? 1.0f : 0.0f;
                    if (action_name == "set")
                    {
                        const std::optional<std::string> amount = get_argument(request, "amount");
                        if (!amount)
                        {
                            return json_error("set needs amount 0 to 1");
                        }
                        target = std::strtof(amount->c_str(), nullptr);
                    }
                    if (!car->SetOpeningTarget(name ? *name : "all", target))
                    {
                        return json_error("no opening named " + (name ? *name : std::string("all")));
                    }
                }
                else if (action_name != "get")
                {
                    return json_error("action must be get, open, close, set or toggle");
                }
            }

            std::string json = "{\"ok\":true,\"openings\":[";
            bool first = true;
            for (const Car::OpeningStatus& opening : car->GetOpenings())
            {
                json += first ? "" : ",";
                json += "{\"name\":" + json_string(opening.name) + ",\"amount\":" + std::to_string(opening.amount) + ",\"target\":" + std::to_string(opening.target) + "}";
                first = false;
            }
            json += "]}";
            return json;
        }

        std::string command_vehicle_visualization(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading()) return json_error("world is loading");
            std::string error;
            Car* car = find_car_from_request(request, error);
            if (!car) return json_error(error);
            const std::string mode = to_lower_copy(get_argument(request, "mode").value_or(""));
            if (!mode.empty() && mode != "full" && mode != "skeleton" && mode != "meshes")
                return json_error("mode must be full, skeleton, or meshes");
            bool collision = car->GetSkeletonShowCollision();
            if (const auto value = get_argument(request, "collision"))
                if (!parse_bool(*value, collision)) return json_error("invalid collision");
            if (!mode.empty())
                car->SetVisualizationPreset(mode == "full" ? CarVisualizationPreset::Full :
                    mode == "skeleton" ? CarVisualizationPreset::Skeleton : CarVisualizationPreset::PhysicsMeshes);
            car->SetSkeletonShowCollision(collision);
            const char* selected = car->GetVisualizationPreset() == CarVisualizationPreset::Full ? "full" :
                car->GetVisualizationPreset() == CarVisualizationPreset::Skeleton ? "skeleton" : "meshes";
            return std::string("{\"ok\":true,\"mode\":\"") + selected + "\",\"collision\":" + (collision ? "true" : "false") + "}";
        }

        // records what the procedural engine sound actually plays, with its control track, for tools/engine_sound/analyze.py
        std::string command_engine_sound_capture(const McpRequest& request)
        {
            engine_sound::synthesizer& synth = engine_sound::get_synthesizer();
            if (!synth.is_initialized())
            {
                return json_error("engine sound is not running, enter or spectate a car first");
            }

            const std::string action = get_argument(request, "action").value_or("status");
            std::string saved_path;
            if (action == "start")
            {
                float seconds = 10.0f;
                if (const auto value = get_argument(request, "seconds"))
                {
                    if (!parse_float(*value, seconds))
                    {
                        return json_error("invalid seconds");
                    }
                }
                if (!synth.begin_dump(seconds))
                {
                    return json_error("a capture is running or waiting to be saved, or seconds is outside 0-120");
                }
            }
            else if (action == "save")
            {
                if (!synth.dump_ready())
                {
                    return json_error("no finished capture to save");
                }
                std::filesystem::path path = get_argument(request, "path").value_or("engine_sound_capture.wav");
                path = std::filesystem::absolute(path);
                if (path.has_parent_path())
                {
                    std::error_code ignored;
                    std::filesystem::create_directories(path.parent_path(), ignored);
                }
                if (!synth.save_dump(path.string().c_str()))
                {
                    return json_error("failed to write " + path.string());
                }
                const engine_sound::engine_config& cfg = synth.get_config();
                std::filesystem::path meta_path = path;
                meta_path.replace_extension(".json");
                std::ofstream meta(meta_path);
                meta << "{\"car\":" << json_string(get_argument(request, "label").value_or("in-game capture"))
                     << ",\"scenario\":\"capture\",\"sample_rate\":" << synth.get_output_sample_rate()
                     << ",\"cylinders\":" << cfg.cylinder_count << ",\"banks\":" << cfg.bank_count
                     << ",\"idle_rpm\":" << cfg.idle_rpm << ",\"redline_rpm\":" << cfg.redline_rpm
                     << ",\"muffler_level\":" << cfg.muffler_level << ",\"turbo\":" << (cfg.turbo_enabled ? "true" : "false") << "}\n";
                saved_path = path.string();
            }
            else if (action != "status")
            {
                return json_error("action must be status, start or save");
            }

            const engine_sound::debug_data debug = synth.get_debug();
            const float sample_rate = static_cast<float>(std::max(synth.get_output_sample_rate(), 1));
            std::string json = "{\"ok\":true";
            json += ",\"capturing\":" + json_bool(debug.dump_progress < debug.dump_total && !synth.dump_ready());
            json += ",\"ready\":" + json_bool(synth.dump_ready());
            json += ",\"sample_rate\":" + std::to_string(synth.get_output_sample_rate());
            json += ",\"progress_seconds\":" + std::to_string(debug.dump_progress / sample_rate);
            json += ",\"total_seconds\":" + std::to_string(debug.dump_total / sample_rate);
            json += ",\"rpm\":" + std::to_string(debug.rpm);
            json += ",\"load\":" + std::to_string(debug.load);
            json += ",\"output_level\":" + std::to_string(debug.output_level);
            if (!saved_path.empty())
            {
                json += ",\"path\":" + json_string(saved_path);
            }
            json += "}";
            return json;
        }

        std::string command_vehicle_export_hull(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading()) return json_error("world is loading");
            std::string error;
            Car* car = find_car_from_request(request, error);
            if (!car) return json_error(error);
            Entity* entity = car->GetRootEntity();
            Physics* physics = entity ? entity->GetComponent<Physics>() : nullptr;
            auto* sim = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
            const auto* definition = car->GetDefinition();
            if (!sim || !definition) return json_error("vehicle is not assembled");
            if (sim->uses_preset_chassis()) return json_error("This car uses preset dimensions. Run vehicle_validate without use_exported_chassis.");
            const auto id = FileSystem::GetFileNameWithoutExtensionFromFilePath(definition->file_path);
            if (!sim->export_chassis_hulls("car_validation_hulls.csv", id))
                return json_error("could not export a complete cooked chassis");
            return "{\"ok\":true,\"path\":\"car_validation_hulls.csv\"}";
        }

        std::string command_vehicle_telemetry(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (!car)
            {
                return json_error(error);
            }
            Entity* entity = car->GetRootEntity();
            Physics* physics = entity ? entity->GetComponent<Physics>() : nullptr;
            if (!physics)
            {
                return json_error("target car has no vehicle simulation");
            }
            ::car::Simulation* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
            if (!simulation)
            {
                return json_error("target car has no vehicle simulation");
            }

            int max_rows = 5;
            if (const std::optional<std::string> rows_arg = get_argument(request, "max_rows"))
            {
                int32_t parsed = 0;
                if (!parse_int32(*rows_arg, parsed) || parsed < 1 || parsed > 5000)
                {
                    return json_error("max_rows must be between 1 and 5000");
                }
                max_rows = parsed;
            }

            bool include_csv = true;
            if (const std::optional<std::string> include_arg = get_argument(request, "include_csv"))
            {
                if (!parse_bool(*include_arg, include_csv))
                {
                    return json_error("invalid include_csv");
                }
            }

            bool include_skeleton = true;
            if (const auto value = get_argument(request, "include_skeleton"))
                if (!parse_bool(*value, include_skeleton)) return json_error("invalid include_skeleton");
            // a handling run only needs the scalar columns, the skeleton makes each row over a hundred kilobytes
            if (const auto value = get_argument(request, "record_skeleton"))
            {
                bool record_skeleton = true;
                if (!parse_bool(*value, record_skeleton)) return json_error("invalid record_skeleton");
                simulation->set_log_skeleton(record_skeleton);
            }
            std::string csv_text;
            std::string path;
            int total_lines = 0;
            if (const auto value = get_argument(request, "recording"))
            {
                bool recording = false;
                if (!parse_bool(*value, recording)) return json_error("invalid recording");
                simulation->set_log_to_file(recording);
                if (recording && !simulation->open_telemetry_if_needed())
                    return json_error("failed to open telemetry recording");
            }
            // A live skeleton query must not scan a potentially multi-GB recording.
            bool ok = true;
            if (include_csv) ok = simulation->snapshot_telemetry_tail(max_rows, csv_text, path, total_lines);
            else path = simulation->get_telemetry_path();

            std::string json = "{\"ok\":true";
            json += ",\"path\":" + json_string(path);
            json += ",\"log_to_file\":" + json_bool(simulation->get_log_to_file());
            if (include_skeleton) json += ",\"physics_skeleton\":" + simulation->get_physics_telemetry_json();
            json += ",\"total_lines\":" + (include_csv ? std::to_string(total_lines) : "null");
            json += ",\"returned_data_rows\":" + std::to_string(std::max(0, std::min(max_rows, std::max(0, total_lines - 1))));
            json += ",\"file_ready\":" + (include_csv ? json_bool(ok && total_lines > 0) : "null");
            if (include_csv)
            {
                json += ",\"csv\":" + json_string(csv_text);
            }
            if (!ok && total_lines == 0)
            {
                json += ",\"note\":" + json_string("telemetry file not found yet, enter play mode with a drivable car and drive first");
            }
            json += "}";
            return json;
        }

        // keyframes are "time:throttle,brake,steering,handbrake" joined by semicolons, e.g. "0:1,0,0,0;6:0,1,0,0;10:0,0,0,1"
        std::string command_vehicle_maneuver(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!Engine::IsFlagSet(EngineMode::Playing))
            {
                return json_error("vehicle maneuver requires play mode");
            }

            std::string error;
            Car* car = find_car_from_request(request, error);
            if (!car)
            {
                return json_error(error);
            }
            Entity* entity = car->GetRootEntity();
            Physics* physics = entity ? entity->GetComponent<Physics>() : nullptr;
            ::car::Simulation* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
            if (!simulation)
            {
                return json_error("target car has no vehicle simulation");
            }

            bool stop = false;
            if (const auto value = get_argument(request, "stop"))
            {
                if (!parse_bool(*value, stop)) return json_error("invalid stop");
            }
            if (stop)
            {
                simulation->stop_input_script();
            }
            else if (const std::optional<std::string> keyframes_arg = get_argument(request, "keyframes"))
            {
                if (!car->IsOccupied())
                {
                    return json_error("car is not occupied, call vehicle_enter first");
                }
                std::vector<::car::input_keyframe> keyframes;
                std::stringstream stream(*keyframes_arg);
                std::string item;
                while (std::getline(stream, item, ';'))
                {
                    if (item.find_first_not_of(" \t\r\n") == std::string::npos)
                    {
                        continue;
                    }
                    ::car::input_keyframe keyframe;
                    const size_t colon = item.find(':');
                    if (colon == std::string::npos || !parse_float(item.substr(0, colon), keyframe.time))
                    {
                        return json_error("invalid keyframe, expected time:throttle,brake,steering,handbrake");
                    }
                    float values[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                    std::stringstream value_stream(item.substr(colon + 1));
                    std::string value_text;
                    int count = 0;
                    while (count < 4 && std::getline(value_stream, value_text, ','))
                    {
                        if (!parse_float(value_text, values[count]))
                        {
                            return json_error("invalid keyframe value");
                        }
                        count++;
                    }
                    if (count < 3)
                    {
                        return json_error("invalid keyframe, expected time:throttle,brake,steering,handbrake");
                    }
                    keyframe.throttle  = std::clamp(values[0], 0.0f, 1.0f);
                    keyframe.brake     = std::clamp(values[1], 0.0f, 1.0f);
                    keyframe.steering  = std::clamp(values[2], -1.0f, 1.0f);
                    keyframe.handbrake = std::clamp(values[3], 0.0f, 1.0f);
                    keyframes.push_back(keyframe);
                }

                bool record = true;
                if (const auto value = get_argument(request, "record"))
                {
                    if (!parse_bool(*value, record)) return json_error("invalid record");
                }
                bool record_skeleton = false;
                if (const auto value = get_argument(request, "record_skeleton"))
                {
                    if (!parse_bool(*value, record_skeleton)) return json_error("invalid record_skeleton");
                }
                if (record)
                {
                    simulation->set_log_skeleton(record_skeleton);
                }
                car->SetExternallyControlled(true);
                if (!simulation->start_input_script(keyframes, record))
                {
                    return json_error("keyframes must be finite, start at zero or later and be sorted by time");
                }
            }

            std::string json = "{\"ok\":true";
            json += ",\"active\":" + json_bool(simulation->is_input_script_active());
            json += ",\"time\":" + std::to_string(simulation->get_input_script_time());
            json += ",\"duration\":" + std::to_string(simulation->get_input_script_duration());
            json += ",\"recording\":" + json_bool(simulation->get_log_to_file());
            json += ",\"path\":" + json_string(simulation->get_telemetry_path());
            json += "}";
            return json;
        }

    }
    void RegisterCarMcpCommands()
    {
        RegisterMcpCommand("vehicle_list", [](const McpRequest&) { return command_vehicle_list(); });
        RegisterMcpCommand("vehicle_get", command_vehicle_get);
        RegisterMcpCommand("vehicle_dyno", command_vehicle_dyno);
        RegisterMcpCommand("vehicle_enter", command_vehicle_enter);
        RegisterMcpCommand("vehicle_exit", command_vehicle_exit);
        RegisterMcpCommand("vehicle_spectate", command_vehicle_spectate);
        RegisterMcpCommand("vehicle_ai", command_vehicle_ai);
        RegisterMcpCommand("vehicle_set_input", command_vehicle_set_input);
        RegisterMcpCommand("vehicle_set_tire_pressure", command_vehicle_set_tire_pressure);
        RegisterMcpCommand("vehicle_shift", command_vehicle_shift);
        RegisterMcpCommand("vehicle_reset", command_vehicle_reset);
        RegisterMcpCommand("vehicle_set_view", command_vehicle_set_view);
        RegisterMcpCommand("vehicle_openings", command_vehicle_openings);
        RegisterMcpCommand("vehicle_set_car", command_vehicle_set_car);
        RegisterMcpCommand("vehicle_visualization", command_vehicle_visualization);
        RegisterMcpCommand("vehicle_telemetry", command_vehicle_telemetry);
        RegisterMcpCommand("vehicle_maneuver", command_vehicle_maneuver);
        RegisterMcpCommand("vehicle_export_hull", command_vehicle_export_hull);
        RegisterMcpCommand("engine_sound_capture", command_engine_sound_capture);
    }
}
