/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================
#include "pch.h"
#include "scripting_internal.h"
#include "visual/visual_api_reflection.h"
#include "../car/car.h"
#include "../car/car_dirt.h"
#include "../car/car_weather.h"
#include "../car/car_physics.h"
#include "../car/car_presets.h"
#include "../car/car_simulation.h"
#include "../file_system/file_system.h"
#include "../../third_party/pugixml/pugixml.hpp"
#include <sstream>
#include <physx/PxPhysicsAPI.h>
#include "../world/entity.h"
#include "../world/components/render.h"
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_stdinc.h>
#include "../physics/physics_world.h"
#include "../core/thread_pool.h"
//==============================

namespace spartan::scripting
{
    namespace
    {
        // nil means the player's car, otherwise the car whose vehicle or body entity was passed
        Car* resolve_car(std::optional<Entity*> entity)
        {
            if (!entity || !entity.value())
            {
                return Car::GetPlayerCar();
            }
            for (Car* car : Car::GetAll())
            {
                if (car && (car->GetRootEntity() == entity.value() || car->GetBodyEntity() == entity.value()))
                {
                    return car;
                }
            }
            return nullptr;
        }

        // Keep Lua references on the script thread. Simulations only hold the parsed
        // catalogue and a plain function pointer used by the tuning commands below.
        luau::Table tuning_rules;
        bool evaluating_tuning = false;
        using preset = ::car::car_preset;
        using profile = ::car::tuning_profile;

        struct tuning_field
        {
            const char* name;
            float preset::* member;
        };

        // Only calibrated scalar parameters can be changed. Geometry, pointers and
        // array lengths always come from the loaded vehicle.
#define TUNABLE(field) { #field, &preset::field }
        constexpr tuning_field tuning_fields[] = {
            TUNABLE(engine_peak_torque), TUNABLE(engine_redline_rpm), TUNABLE(engine_max_rpm),
            TUNABLE(engine_inertia), TUNABLE(engine_friction), TUNABLE(engine_displacement_l), TUNABLE(engine_stroke_mm),
            TUNABLE(engine_reciprocating_mass_scale),
            TUNABLE(boost_max_pressure), TUNABLE(boost_spool_rate), TUNABLE(boost_wastegate_rpm),
            TUNABLE(boost_torque_mult), TUNABLE(boost_min_rpm), TUNABLE(compressor_efficiency),
            TUNABLE(intercooler_effectiveness), TUNABLE(exhaust_muffler_level),
            // what a part changes about the engine's voice
            TUNABLE(engine_bore_mm), TUNABLE(engine_combustion_variation), TUNABLE(intake_valve_duration_deg), TUNABLE(intake_runner_length_m),
            TUNABLE(exhaust_primary_length_m), TUNABLE(exhaust_header_evenness), TUNABLE(exhaust_catalyst_density), TUNABLE(exhaust_overrun_fuel),
            TUNABLE(supercharger_drive_ratio),
            TUNABLE(clutch_max_torque), TUNABLE(clutch_engagement_rate), TUNABLE(driveline_inertia),
            TUNABLE(driveshaft_mass), TUNABLE(driveshaft_stiffness), TUNABLE(final_drive), TUNABLE(shift_time),
            TUNABLE(lsd_lock_ratio_accel), TUNABLE(lsd_lock_ratio_decel), TUNABLE(lsd_preload), TUNABLE(torque_split_front),
            TUNABLE(yaw_control_gain),
            TUNABLE(tire_friction), TUNABLE(tire_optimal_temp), TUNABLE(tire_temp_range),
            TUNABLE(tire_wear_rate), TUNABLE(tire_vertical_stiffness), TUNABLE(tire_hydroplaning_speed),
            TUNABLE(brake_force), TUNABLE(brake_bias_front), TUNABLE(brake_cooling_airflow), TUNABLE(abs_load_sensitivity),
            TUNABLE(front_spring_freq), TUNABLE(rear_spring_freq), TUNABLE(front_arb_stiffness), TUNABLE(rear_arb_stiffness),
            TUNABLE(front_damping_ratio), TUNABLE(rear_damping_ratio), TUNABLE(damping_bump_ratio), TUNABLE(damping_rebound_ratio),
            TUNABLE(front_bump_scale), TUNABLE(rear_bump_scale), TUNABLE(front_rebound_scale), TUNABLE(rear_rebound_scale),
            TUNABLE(ride_offset_front), TUNABLE(ride_offset_rear), TUNABLE(front_camber), TUNABLE(rear_camber),
            TUNABLE(front_toe), TUNABLE(rear_toe), TUNABLE(bushing_stiffness_radial), TUNABLE(bushing_stiffness_axial),
            TUNABLE(bushing_max_deflection), TUNABLE(lift_coeff_front), TUNABLE(lift_coeff_rear), TUNABLE(mass)
        };
#undef TUNABLE

        luau::Table tuning_spec(lua_State* lua, const preset& base)
        {
            auto t = luau::create_table(lua, 0, static_cast<int>(std::size(tuning_fields)) + 20);
            for (const auto& field : tuning_fields) t.set(field.name, base.*field.member);
            t.set("engine_idle_rpm", base.engine_idle_rpm);
            t.set("engine_rotary", base.engine_rotary);
            t.set("turbo_enabled", base.turbo_enabled);
            t.set("yaw_control_enabled", base.yaw_control_enabled);
            t.set("forced_induction", base.forced_induction);
            t.set("supercharger_lobes", base.supercharger_lobes);
            t.set("gearbox_type", base.gearbox_type);
            t.set("diff_type", base.diff_type);
            t.set("drivetrain_type", base.drivetrain_type);
            t.set("engine_stage_max", base.engine_stage_max);
            t.set("suspension_stage_max", base.suspension_stage_max);
            t.set("tires_stage_max", base.tires_stage_max);
            t.set("brakes_stage_max", base.brakes_stage_max);
            t.set("aero_stage_max", base.aero_stage_max);
            t.set("weight_stage_max", base.weight_stage_max);
            t.set("exhaust_stage_max", base.exhaust_stage_max);
            t.set("intake_stage_max", base.intake_stage_max);
            t.set("turbo_stage_max", base.turbo_stage_max);

            // The script sees forward gears numbered from one, with their matching pinions.
            auto ratios = luau::create_table(lua);
            auto pinions = luau::create_table(lua);
            for (int g = 2; g < base.gear_count; ++g)
            {
                ratios.set(g - 1, base.gear_ratios[g]);
                pinions.set(g - 1, base.pinion_ratio(g));
            }
            t.set("gears", ratios);
            t.set("pinions", pinions);
            return t;
        }

        bool apply_tuning(const profile& settings, const preset& base, const ::car::active_upgrades& selected,
                          preset& candidate, ::car::tuning_effects& effects)
        {
            if (!tuning_rules.valid() || evaluating_tuning) return false;
            lua_State* lua = tuning_rules.state();
            auto spec = tuning_spec(lua, base);
            auto stages = luau::create_table(lua);
            auto values = luau::create_table(lua);
            for (const auto& part : settings.parts) stages.set(part.key, selected.stage(part.key));
            for (const auto& [key, value] : selected.settings)
            {
                const auto* entry = settings.find_setting(key);
                if (entry && selected.stage(entry->part) >= entry->min_stage) values.set(key, value);
            }

            auto apply = tuning_rules.get<luau::Function>("apply");
            evaluating_tuning = true;
            auto result = apply(spec, stages, values);
            evaluating_tuning = false;
            if (!result.valid())
            {
                SP_LOG_ERROR("Car tuning evaluation failed: %s", result.error.c_str());
                return false;
            }

            for (const auto& field : tuning_fields)
            {
                auto value = spec.get<std::optional<float>>(field.name);
                if (!value || !std::isfinite(*value)) return false;
                candidate.*field.member = *value;
            }
            candidate.turbo_enabled = spec.get_or("turbo_enabled", base.turbo_enabled);
            candidate.yaw_control_enabled = spec.get_or("yaw_control_enabled", base.yaw_control_enabled);
            candidate.forced_induction = spec.get_or("forced_induction", base.forced_induction);
            candidate.supercharger_lobes = spec.get_or("supercharger_lobes", base.supercharger_lobes);
            candidate.gearbox_type = spec.get_or("gearbox_type", base.gearbox_type);
            candidate.diff_type = spec.get_or("diff_type", base.diff_type);
            if (candidate.forced_induction < 0 || candidate.forced_induction > 3 || candidate.gearbox_type < 0 || candidate.gearbox_type > 3 ||
                candidate.supercharger_lobes < 2 || candidate.supercharger_lobes > 16 ||
                candidate.diff_type < 0 || candidate.diff_type > 2) return false;

            auto ratios = spec.get<std::optional<luau::Table>>("gears");
            if (!ratios) return false;
            for (int g = 2; g < base.gear_count; ++g)
            {
                auto ratio = ratios->get<std::optional<float>>(g - 1);
                if (!ratio || !std::isfinite(*ratio) || *ratio <= 0.0f) return false;
                candidate.gear_ratios[g] = *ratio;
            }
            if (base.final_drive > 0.0f && candidate.final_drive != base.final_drive)
            {
                if (candidate.final_drive <= 0.0f) return false;
                const float scale = candidate.final_drive / base.final_drive;
                for (int g = 0; g < base.gear_count; ++g)
                    candidate.gear_final_drives[g] = base.gear_final_drives[g] * scale;
            }

            effects.replaces_differential = spec.get_or("replaces_differential", false);
            effects.nitrous_flow = spec.get_or("nitrous_flow", 0.0f);
            if (!std::isfinite(effects.nitrous_flow) || effects.nitrous_flow < 0.0f) return false;
            if (auto grip = spec.get<std::optional<luau::Table>>("surface_grip"))
            {
                static constexpr const char* names[] = {"asphalt", "concrete", "wet_asphalt", "gravel", "grass", "ice", "dirt"};
                static_assert(std::size(names) == ::car::surface_count);
                for (size_t i = 0; i < std::size(names); ++i)
                {
                    const float multiplier = grip->get_or(names[i], 1.0f);
                    if (!std::isfinite(multiplier) || multiplier < 0.0f) return false;
                    effects.surface_grip[i] = multiplier;
                }
            }
            return true;
        }

        bool configure_tuning(::car::Simulation& simulation)
        {
            lua_State* lua = tuning_rules.state();
            auto catalog = tuning_rules.get<luau::Function>("catalog");
            const auto& base = simulation.get_base_spec();
            evaluating_tuning = true;
            auto result = catalog(tuning_spec(lua, base));
            evaluating_tuning = false;
            if (!result.valid())
            {
                SP_LOG_ERROR("Car tuning catalogue failed: %s", result.error.c_str());
                return false;
            }
            auto data = result.value.as<std::optional<luau::Table>>();
            if (!data) return false;
            auto parts = data->get<std::optional<luau::Table>>("parts");
            auto settings = data->get<std::optional<luau::Table>>("settings");
            if (!parts || !settings) return false;

            profile entries;
            entries.nitrous_capacity = data->get_or("nitrous_capacity", 0.0f);
            if (!std::isfinite(entries.nitrous_capacity) || entries.nitrous_capacity < 0.0f) return false;
            for (size_t i = 1; i <= parts->size(); ++i)
            {
                auto row = parts->get<std::optional<luau::Table>>(i);
                if (!row) return false;
                auto key = row->get_or("key", std::string{});
                const int maximum = row->get_or("max", -1);
                if (key.empty() || maximum < 0 || entries.find_part(key)) return false;
                entries.parts.push_back({key, maximum, row->get_or("excludes", std::string{}), row->get_or("replace_tires", false)});
            }
            for (size_t i = 1; i <= settings->size(); ++i)
            {
                auto row = settings->get<std::optional<luau::Table>>(i);
                if (!row) return false;
                profile::setting entry;
                entry.key = row->get_or("key", std::string{});
                entry.label = row->get_or("label", std::string{});
                entry.part = row->get_or("part", std::string{});
                entry.min_stage = row->get_or("min_stage", 1);
                entry.minimum = row->get_or("min", 0.0f);
                entry.maximum = row->get_or("max", 0.0f);
                entry.step = row->get_or("step", 0.0f);
                entry.fallback = row->get_or("default", 0.0f);
                if (entry.key.empty() || entries.find_setting(entry.key) || !entries.find_part(entry.part) ||
                    !std::isfinite(entry.minimum) || !std::isfinite(entry.maximum) || !std::isfinite(entry.step) ||
                    !std::isfinite(entry.fallback) || entry.minimum > entry.maximum || entry.step <= 0.0f || entry.min_stage < 0)
                    return false;
                const auto field = row->get_or("field", std::string{});
                if (!field.empty())
                {
                    for (const auto& binding : tuning_fields)
                        if (field == binding.name) entry.field = binding.member;
                    if (!entry.field) return false;
                }
                const int gear = row->get_or("gear", 0);
                if (gear < 0 || (gear && gear > base.gear_count - 2)) return false;
                if (gear) entry.gear = gear + 1;
                entries.settings.push_back(std::move(entry));
            }
            entries.apply = &apply_tuning;
            simulation.set_tuning_profile(std::move(entries));
            return true;
        }

        ::car::Simulation* resolve_simulation(std::optional<Entity*> entity)
        {
            if (evaluating_tuning) return nullptr;
            Car* car = resolve_car(entity);
            Entity* root = car ? car->GetRootEntity() : nullptr;
            Physics* physics = root ? root->GetComponent<Physics>() : nullptr;
            auto* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
            if (simulation && tuning_rules.valid() && !simulation->has_tuning_profile() && !configure_tuning(*simulation))
            {
                SP_LOG_ERROR("Invalid car tuning catalogue");
                return nullptr;
            }
            return simulation;
        }

        // Snapshot just the chassis, without wheels, scenery or other vehicles. Keep the
        // ride pitch and roll, but remove world translation and heading for the wash bay.
        using chassis_face = std::vector<physx::PxVec3>;
        std::vector<chassis_face> chassis_faces(std::optional<Entity*> entity)
        {
            using namespace physx;
            std::lock_guard lock(PhysicsWorld::GetMutex());
            auto* simulation = resolve_simulation(entity);
            auto* body = simulation ? simulation->get_body() : nullptr;
            if (!body || !body->getNbShapes())
                return {};

            const PxQuat rotation = body->getGlobalPose().q;
            const PxVec3 forward = rotation.rotate(PxVec3(0, 0, 1));
            const PxTransform frame(PxQuat(-atan2f(forward.x, forward.z), PxVec3(0, 1, 0)) * rotation);
            std::vector<PxShape*> shapes(body->getNbShapes());
            body->getShapes(shapes.data(), static_cast<PxU32>(shapes.size()));
            std::vector<chassis_face> faces;
            for (const PxShape* shape : shapes)
            {
                const PxTransform pose = frame * shape->getLocalPose();
                const PxGeometry& geometry = shape->getGeometry();
                if (geometry.getType() == PxGeometryType::eCONVEXMESH)
                {
                    const auto& hull = static_cast<const PxConvexMeshGeometry&>(geometry);
                    const PxVec3* vertices = hull.convexMesh->getVertices();
                    const PxU8* indices = hull.convexMesh->getIndexBuffer();
                    for (PxU32 i = 0; i < hull.convexMesh->getNbPolygons(); ++i)
                    {
                        PxHullPolygon polygon;
                        if (!hull.convexMesh->getPolygonData(i, polygon))
                            continue;

                        auto& face = faces.emplace_back();
                        face.reserve(polygon.mNbVerts);
                        for (PxU32 j = 0; j < polygon.mNbVerts; ++j)
                        {
                            const PxVec3& vertex = vertices[indices[polygon.mIndexBase + j]];
                            face.push_back(pose.transform(hull.scale.transform(vertex)));
                        }
                    }
                }
                else if (geometry.getType() == PxGeometryType::eBOX)
                {
                    // Preset chassis used until a model-specific hull is available.
                    const PxVec3 h = static_cast<const PxBoxGeometry&>(geometry).halfExtents;
                    const int quads[6][4] = { {0,1,3,2}, {4,5,7,6}, {0,1,5,4}, {2,3,7,6}, {0,2,6,4}, {1,3,7,5} };
                    for (const auto& quad : quads)
                    {
                        auto& face = faces.emplace_back();
                        for (int i : quad)
                            face.push_back(pose.transform(PxVec3(i & 1 ? h.x : -h.x, i & 2 ? h.y : -h.y, i & 4 ? h.z : -h.z)));
                    }
                }
            }
            return faces;
        }

        // A transverse cut through each convex face is a segment. Its endpoints give
        // exact extrema, including roof ridges and shoulders that sparse rays can miss.
        luau::Table body_profile(lua_State* lua, std::optional<Entity*> entity)
        {
            using namespace physx;
            const auto faces = chassis_faces(entity);
            PxBounds3 bounds = PxBounds3::empty();
            for (const auto& face : faces)
                for (const PxVec3& p : face)
                    bounds.include(p);
            if (bounds.isEmpty())
                return luau::create_table(lua);

            const float length = bounds.getDimensions().z;
            const int slices = static_cast<int>(PxClamp(ceilf(length / 0.05f), 1.0f, 256.0f));
            auto result = luau::create_table(lua, slices, 0);
            std::vector<std::pair<PxVec3, PxVec3>> segments;
            int index = 1;
            for (int i = 0; i < slices; ++i)
            {
                const float z = bounds.minimum.z + (i + 0.5f) * length / slices;
                PxBounds3 section = PxBounds3::empty();
                segments.clear();
                for (const auto& face : faces)
                {
                    PxVec3 first;
                    bool found = false;
                    PxVec3 a = face.back();
                    for (const PxVec3& b : face)
                    {
                        if ((a.z < z) != (b.z < z))
                        {
                            const PxVec3 point = a + (b - a) * ((z - a.z) / (b.z - a.z));
                            section.include(point);
                            if (found)
                            {
                                segments.emplace_back(first, point);
                                break;
                            }
                            first = point;
                            found = true;
                        }
                        a = b;
                    }
                }
                if (section.isEmpty())
                    continue;

                const float height = section.getDimensions().y;
                const int rows = static_cast<int>(PxClamp(ceilf(height / 0.1f), 1.0f, 64.0f));
                luau::Table sides = luau::create_table(lua, rows, 0);
                int row = 1;
                for (int j = 0; j < rows; ++j)
                {
                    const float y = section.minimum.y + (j + 0.5f) * height / rows;
                    float left = PX_MAX_F32, right = -PX_MAX_F32;
                    for (const auto& [a, b] : segments)
                    {
                        if ((a.y < y) != (b.y < y))
                        {
                            const float x = a.x + (b.x - a.x) * ((y - a.y) / (b.y - a.y));
                            left = PxMin(left, x);
                            right = PxMax(right, x);
                        }
                    }
                    if (left < right)
                        sides.set(row++, luau::create_table_with(lua, "y", y, "left", left, "right", right));
                }
                result.set(index++, luau::create_table_with(lua, "z", z, "left", section.minimum.x, "right", section.maximum.x,
                    "top", section.maximum.y, "sides", sides));
            }
            return result;
        }

        // Only the script thread touches this future. A manual save or a
        // reload must see the preceding autosave finish before using its file.
        std::future<void> garage_write;

        void finish_garage_write()
        {
            if (garage_write.valid())
                garage_write.get();
        }

        std::string pref_directory(const char* app)
        {
            char* path = SDL_GetPrefPath("Spartan", app);
            std::string result = path ? path : "";
            SDL_free(path);
            return result;
        }

        std::string& garage_directory()
        {
            static std::string directory = pref_directory("Garage");
            return directory;
        }

        std::string slot_path(const std::string& slot)
        {
            if (garage_directory().empty() || slot.empty() || slot.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos)
                return {};
            return garage_directory() + slot + ".sav";
        }

        std::string garage_path(const ::car::Simulation& simulation)
        {
            std::string name = simulation.get_base_spec().name ? simulation.get_base_spec().name : "car";
            for (char& c : name)
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) c = '_';
            return garage_directory().empty() ? std::string() : garage_directory() + "garage_" + name + ".xml";
        }

        luau::Table make_stats(lua_State* lua, const ::car::Simulation& simulation, const ::car::car_preset& spec)
        {
            float power_kw, power_rpm, torque_nm, torque_rpm;
            simulation.get_peak_output(power_kw, power_rpm, torque_nm, torque_rpm, &spec);

            luau::Table stats = luau::create_table(lua);
            stats.set("power_kw", power_kw);
            stats.set("power_rpm", power_rpm);
            stats.set("torque_nm", torque_nm);
            stats.set("torque_rpm", torque_rpm);
            stats.set("mass_kg", spec.mass);
            stats.set("redline_rpm", spec.engine_redline_rpm);
            stats.set("displacement_l", spec.engine_displacement_l);
            stats.set("cylinders", spec.engine_sound_cylinders);
            stats.set("boost_bar", spec.turbo_enabled ? spec.boost_max_pressure : 0.0f);
            stats.set("forced_induction", spec.turbo_enabled ? spec.forced_induction : -1);
            stats.set("drivetrain", spec.drivetrain_type);
            stats.set("diff_type", spec.diff_type);
            stats.set("gears", spec.gear_count - 2);
            stats.set("final_drive", spec.final_drive);
            stats.set("shift_time", spec.shift_time);
            stats.set("engine_inertia", spec.engine_inertia);
            stats.set("clutch_torque_nm", spec.clutch_max_torque);
            stats.set("tire_friction", spec.tire_friction);
            stats.set("brake_force", spec.brake_force);
            stats.set("brake_bias_front", spec.brake_bias_front);
            stats.set("spring_front_hz", spec.front_spring_freq);
            stats.set("spring_rear_hz", spec.rear_spring_freq);
            stats.set("lift_front", spec.lift_coeff_front);
            stats.set("lift_rear", spec.lift_coeff_rear);
            stats.set("drag", spec.drag_coeff);
            stats.set("yaw_control", spec.yaw_control_enabled);
            stats.set("yaw_control_gain", spec.yaw_control_gain);
            stats.set("electric", spec.electric_enabled);
            const auto& condition = simulation.get_condition();
            stats.set("oil_quality", condition.oil_quality);
            stats.set("oil_temperature", condition.oil_temperature);
            stats.set("chassis_quality", condition.chassis_quality);
            stats.set("engine_quality", condition.engine_quality);
            stats.set("distance_km", condition.distance_km);
            stats.set("oil_distance_km", condition.oil_distance_km);
            stats.set("nitrous_kg", condition.nitrous_kg);
            stats.set("nitrous_capacity", simulation.get_nitrous_capacity());
            stats.set("nitrous_active", simulation.get_nitrous_delivery() > 0.0f);
            stats.set("tire_optimal_temp", spec.tire_optimal_temp);
            stats.set("tire_wear_rate", spec.tire_wear_rate);
            return stats;
        }
    }

    void clear_car_tuning()
    {
        tuning_rules = {};
    }

    void register_car_tuning(lua_State* state)
    {
        visual::table tuning(state, "CarTuning");

        tuning["Configure"] = [](luau::Table rules)
        {
            if (evaluating_tuning || !rules.get<luau::Function>("catalog").valid() || !rules.get<luau::Function>("apply").valid())
                return false;
            tuning_rules = rules;
            return true;
        };

        tuning["GetSaveDirectory"] = []() { return garage_directory(); };

        visual::table saves(state, "SaveData");
        saves["SetFolder"] = [](const std::string& name)
        {
            if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos) return false;
            finish_garage_write();
            garage_directory() = pref_directory(name.c_str());
            return !garage_directory().empty();
        };
        saves["Read"] = [](const std::string& slot) -> std::optional<std::string>
        {
            const auto path = slot_path(slot);
            if (path.empty() || !SDL_GetPathInfo(path.c_str(), nullptr)) return std::nullopt;
            size_t size = 0;
            auto* data = static_cast<char*>(SDL_LoadFile(path.c_str(), &size));
            // Distinguish an unreadable slot from an unused one.
            std::string contents = data ? std::string(data, size) : "";
            SDL_free(data);
            return contents;
        };
        // Scripts own the file format. A single rename replaces the entire slot.
        saves["Write"] = [](const std::string& slot, const std::string& data)
        {
            const auto path = slot_path(slot);
            if (path.empty()) return false;
            const auto temp = path + ".tmp";
            if (SDL_SaveFile(temp.c_str(), data.data(), data.size()) && SDL_RenamePath(temp.c_str(), path.c_str()))
                return true;
            SDL_RemovePath(temp.c_str());
            return false;
        };

        tuning["GetModel"] = [](std::optional<Entity*> entity) -> std::string
        {
            Car* car = resolve_car(entity);
            return car && car->GetDefinition() ? FileSystem::GetFileNameWithoutExtensionFromFilePath(car->GetDefinition()->file_path) : "";
        };
        tuning["SetModelPickerEnabled"] = [](std::optional<Entity*> entity, bool enabled)
        {
            if (Car* car = resolve_car(entity)) car->SetModelPickerEnabled(enabled);
        };
        tuning["Snapshot"] = [](std::optional<Entity*> entity)
        {
            pugi::xml_document doc;
            {
                std::lock_guard lock(PhysicsWorld::GetMutex());
                auto* simulation = resolve_simulation(entity);
                if (!simulation) return std::string();
                simulation->write_tuning(doc);
            }
            std::ostringstream contents;
            doc.save(contents, "", pugi::format_raw | pugi::format_no_declaration);
            return contents.str();
        };
        // Swap the body on the existing player root, preserving the occupant,
        // camera, parking spot and reset point. An empty snapshot means stock.
        tuning["SelectModel"] = [](std::optional<Entity*> entity, const std::string& model, const std::string& snapshot)
        {
            if (evaluating_tuning) return false;
            Car* car = resolve_car(entity);
            if (!car || !car->GetRootEntity() || !car->GetDefinition()) return false;
            const ::car::car_definition* definition = nullptr;
            for (const auto& entry : ::car::preset_registry)
            {
                if (entry.definition && FileSystem::GetFileNameWithoutExtensionFromFilePath(entry.definition->file_path) == model)
                {
                    definition = entry.definition;
                    break;
                }
            }
            if (!definition) return false;
            pugi::xml_document doc;
            if (!snapshot.empty() && !doc.load_buffer(snapshot.data(), snapshot.size())) return false;
            Entity* root = car->GetRootEntity();
            const auto rotation = root->GetRotation();
            const auto ground = root->GetPosition() - math::Vector3::Up * car->GetRootHeight();
            const bool same = definition == car->GetDefinition();
            car->LoadDefinition(definition);
            if (car->GetDefinition() != definition || !car->GetBodyEntity()) return false;
            car->PlaceAt(ground, math::Quaternion::FromEulerAngles(0, rotation.Yaw(), 0));
            std::lock_guard lock(PhysicsWorld::GetMutex());
            auto* simulation = resolve_simulation(entity);
            if (!simulation) return false;
            if (!snapshot.empty()) return simulation->read_tuning(doc);
            if (same) simulation->load_car(definition->performance);
            return true;
        };

        // Every car the game has, whether or not one is in the world. A new .car file is on the list by itself.
        tuning["ListModels"] = [](lua_State* lua)
        {
            auto models = luau::create_table(lua);
            int index = 1;
            for (const auto& entry : ::car::preset_registry)
            {
                if (!entry.definition) continue;
                const auto& car = *entry.definition;
                luau::Table model = luau::create_table(lua);
                model.set("id", FileSystem::GetFileNameWithoutExtensionFromFilePath(car.file_path));
                model.set("name", car.name);
                model.set("power_kw", ::car::engine_peak_power_kw(car.performance));
                model.set("mass_kg", car.performance.mass);
                model.set("drivetrain", car.performance.drivetrain_type);
                model.set("turbo", car.performance.turbo_enabled && car.performance.forced_induction == 0);
                model.set("year", car.market.year);
                model.set("price", car.market.price);
                model.set("shop", car.market.shop);
                model.set("note", car.market.note);
                models.set(index++, model);
            }
            return models;
        };

        // A car on display: the body on its wheels, resting on the ground point, that nobody can drive. The colour is
        // linear. It is never saved with the world and stays until Unpark.
        tuning["Park"] = [](const std::string& model, const math::Vector3& ground, const math::Quaternion& rotation,
                            float red, float green, float blue, bool metallic) -> Entity*
        {
            for (const auto& entry : ::car::preset_registry)
            {
                if (!entry.definition || FileSystem::GetFileNameWithoutExtensionFromFilePath(entry.definition->file_path) != model) continue;
                Car::Config config;
                config.car_file     = entry.definition->file_path;
                config.position     = ground;
                config.paint_color  = Color(red, green, blue, 1.0f);
                config.paint_preset = metallic ? MaterialPaintPreset::Metallic : MaterialPaintPreset::GlossSolid;
                Car* car = Car::Create(config);
                if (!car) return nullptr;
                Entity* root = car->GetRootEntity();
                if (!root || !car->GetBodyEntity())
                {
                    car->Destroy();
                    return nullptr;
                }
                root->SetTransient(true);
                root->SetObjectName("parked_" + model);
                // Display wheels sit where the model has them, so measure how far down they reach.
                float lowest = root->GetPosition().y;
                std::vector<Entity*> parts;
                root->GetDescendants(&parts);
                for (Entity* part : parts)
                {
                    Render* render = part->GetComponent<Render>();
                    if (render && part->GetActive())
                        lowest = std::min(lowest, (render->GetBoundingBoxMesh() * part->GetMatrix()).GetMin().y); // the world box only follows on the next tick
                }
                root->SetPosition(ground + math::Vector3::Up * (root->GetPosition().y - lowest));
                root->SetRotation(rotation);
                return root;
            }
            return nullptr;
        };

        tuning["Unpark"] = [](Entity* entity)
        {
            for (Car* car : Car::GetAll())
            {
                if (entity && car && car->GetRootEntity() == entity && !car->IsDrivable())
                {
                    car->Destroy();
                    return true;
                }
            }
            return false;
        };

        tuning["GetPlayerCar"] = []() -> Entity*
        {
            Car* car = Car::GetPlayerCar();
            return car ? car->GetRootEntity() : nullptr;
        };

        tuning["GetName"] = [](std::optional<Entity*> entity) -> std::string
        {
            Car* car = resolve_car(entity);
            return car ? car->GetDisplayName() : std::string();
        };

        tuning["IsOccupied"] = [](std::optional<Entity*> entity)
        {
            Car* car = resolve_car(entity);
            return car && car->IsOccupied();
        };

        // the car a player sits in, nil on foot
        tuning["GetOccupiedCar"] = []() -> Entity*
        {
            for (Car* car : Car::GetAll())
            {
                if (car && car->IsOccupied())
                {
                    return car->GetRootEntity();
                }
            }
            return nullptr;
        };

        // the body model entity, what the cabin, its parts and the driver anchors hang off
        tuning["GetBody"] = [](std::optional<Entity*> entity) -> Entity*
        {
            Car* car = resolve_car(entity);
            return car ? car->GetBodyEntity() : nullptr;
        };

        tuning["SetPhysicsMeshes"] = [](std::optional<Entity*> entity, bool enabled)
        {
            Car* car = resolve_car(entity);
            if (!car || !car->IsDrivable() || (enabled && (!car->GetBodyEntity() || car->IsCameraScripted())))
                return false;
            if (enabled)
                car->SetSkeletonShowCollision(false);
            car->SetVisualizationPreset(enabled ? CarVisualizationPreset::PhysicsMeshes : CarVisualizationPreset::Full);
            return true;
        };

        // Tail to nose, in metres relative to the car root (+X right, +Y up, +Z forward).
        tuning["GetBodyProfile"] = [](lua_State* s, std::optional<Entity*> entity)
        {
            return body_profile(s, entity);
        };

        // A held car cannot receive the normal door/lid key during a service.
        tuning["CloseOpenings"] = [](std::optional<Entity*> entity)
        {
            if (Car* car = resolve_car(entity))
                car->SetOpeningTarget("all", 0.0f);
        };

        // where the car wants a part of its driver: seat, wheel, hand_left, hand_right, foot_left, foot_right, ... declared in the
        // .car <driver> element. an entity on the body or on the part it rides, nil when the car does not declare it
        tuning["GetDriverAnchor"] = [](std::optional<Entity*> entity, const std::string& name) -> Entity*
        {
            Car* car = resolve_car(entity);
            return car ? car->GetDriverAnchor(name) : nullptr;
        };

        // Sends the driver's right hand to the "driver_reach" entity on the body, to press (1) or to hold a knob (2). Ask every
        // tick for as long as it should stay. Returns how far it got, 1 is touching, 0 when there is no driver or no hand to spare.
        tuning["SetDriverReach"] = [](std::optional<Entity*> entity, int pose) -> float
        {
            Car* car = resolve_car(entity);
            if (!car || !car->IsOccupied())
            {
                return 0.0f;
            }
            if (pose > 0)
            {
                car->SetDriverReach(static_cast<uint8_t>(std::min(pose, 2)));
            }
            return car->GetDriverReachBlend();
        };

        // chase, hood, interior or wheel, empty without a car
        tuning["GetView"] = [](std::optional<Entity*> entity) -> std::string
        {
            Car* car = resolve_car(entity);
            if (!car)
            {
                return std::string();
            }
            switch (car->GetView())
            {
                case CarView::Chase:    return "chase";
                case CarView::Hood:     return "hood";
                case CarView::Interior: return "interior";
                case CarView::Wheel:    return "wheel";
                default:                return std::string();
            }
        };

        // getting in and out, for a car script that owns it: e raises a request, the script checks its door, animates the camera and seats the player
        tuning["SetEntryScripted"] = [](std::optional<Entity*> entity, bool scripted)
        {
            if (Car* car = resolve_car(entity))
            {
                car->SetEntryScripted(scripted);
            }
        };

        tuning["ConsumeEnterRequest"] = [](std::optional<Entity*> entity)
        {
            Car* car = resolve_car(entity);
            return car && car->ConsumeEnterRequest();
        };

        tuning["ConsumeExitRequest"] = [](std::optional<Entity*> entity)
        {
            Car* car = resolve_car(entity);
            return car && car->ConsumeExitRequest();
        };

        tuning["Enter"] = [](std::optional<Entity*> entity)
        {
            Car* car = resolve_car(entity);
            if (!car)
            {
                return false;
            }
            car->Enter();
            return car->IsOccupied();
        };

        // stands the player up outside with their eyes at eye_position, looking along look_direction
        tuning["ExitTo"] = [](std::optional<Entity*> entity, const math::Vector3& eye_position, const math::Vector3& look_direction)
        {
            Car* car = resolve_car(entity);
            if (!car || !car->IsOccupied())
            {
                return false;
            }
            car->ExitTo(eye_position, look_direction);
            return true;
        };

        // the camera hangs off the body and goes where the script puts it, the car holds its pedals until the script lets go
        tuning["SetCameraScripted"] = [](std::optional<Entity*> entity, bool scripted)
        {
            Car* car = resolve_car(entity);
            if (!car)
            {
                return false;
            }
            car->SetCameraScripted(scripted);
            return car->IsCameraScripted() == scripted;
        };

        tuning["IsCameraScripted"] = [](std::optional<Entity*> entity)
        {
            Car* car = resolve_car(entity);
            return car && car->IsCameraScripted();
        };

        // chase, hood, interior or wheel
        tuning["SetView"] = [](std::optional<Entity*> entity, const std::string& view)
        {
            Car* car = resolve_car(entity);
            if (!car)
            {
                return false;
            }
            static const std::pair<const char*, CarView> views[] =
            {
                { "chase", CarView::Chase }, { "hood", CarView::Hood }, { "interior", CarView::Interior }, { "wheel", CarView::Wheel }
            };
            for (const auto& [name, value] : views)
            {
                if (view == name)
                {
                    car->SetView(value);
                    return true;
                }
            }
            return false;
        };

        // a shop holds the car while its menu is open: the pedals, getting out, the reset key and the driver hud are off, the handbrake is on
        tuning["SetHeld"] = [](std::optional<Entity*> entity, bool held)
        {
            Car* car = resolve_car(entity);
            if (!car)
            {
                return false;
            }
            car->SetExternallyControlled(held);
            car->SetCinematic(held);
            car->SetThrottle(0.0f);
            car->SetBrake(0.0f);
            car->SetSteering(0.0f);
            car->SetHandbrake(held ? 1.0f : 0.0f);
            return true;
        };

        // rests the car with its wheels on the given ground point, at rest
        tuning["PlaceAt"] = [](std::optional<Entity*> entity, const math::Vector3& ground_position, const math::Quaternion& rotation)
        {
            Car* car = resolve_car(entity);
            if (!car)
            {
                return false;
            }
            car->PlaceAt(ground_position, rotation);
            return true;
        };

        // -1 for an unknown part or a car without a simulation
        tuning["GetStage"] = [](std::optional<Entity*> entity, const std::string& part)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            ::car::Simulation* simulation = resolve_simulation(entity);
            return simulation ? simulation->get_upgrade_stage(part) : -1;
        };

        tuning["GetStageMax"] = [](std::optional<Entity*> entity, const std::string& part)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            ::car::Simulation* simulation = resolve_simulation(entity);
            return simulation ? simulation->get_upgrade_stage_max(part) : 0;
        };

        // rebuilds the vehicle model with the part fitted, stage 0 takes it off
        tuning["SetStage"] = [](std::optional<Entity*> entity, const std::string& part, int stage)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            ::car::Simulation* simulation = resolve_simulation(entity);
            return simulation && simulation->set_upgrade_stage(part, stage);
        };

        tuning["GetSetting"] = [](std::optional<Entity*> entity, const std::string& setting)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            ::car::Simulation* simulation = resolve_simulation(entity);
            return simulation ? simulation->get_upgrade_setting(setting) : 0.0f;
        };

        tuning["SetSetting"] = [](std::optional<Entity*> entity, const std::string& setting, float value)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            ::car::Simulation* simulation = resolve_simulation(entity);
            return simulation && simulation->set_upgrade_setting(setting, value);
        };

        tuning["GetSettings"] = [](lua_State* lua, std::optional<Entity*> entity)
        {
            auto result = luau::create_table(lua);
            std::lock_guard lock(PhysicsWorld::GetMutex());
            if (auto* simulation = resolve_simulation(entity))
            {
                int index = 1;
                for (const auto& setting : simulation->get_upgrade_settings())
                {
                    luau::Table entry = luau::create_table(lua);
                    entry.set("key", setting.key);
                    entry.set("label", setting.label);
                    entry.set("part", setting.part);
                    entry.set("min", setting.minimum);
                    entry.set("max", setting.maximum);
                    entry.set("step", setting.step);
                    entry.set("min_stage", setting.min_stage);
                    result.set(index++, entry);
                }
            }
            return result;
        };
        tuning["Service"] = [](std::optional<Entity*> entity, const std::string& service)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            auto* simulation = resolve_simulation(entity);
            return simulation && simulation->service_vehicle(service);
        };
        // dirt is tracked for the driven car only, 0 clean to 1 caked
        tuning["GetDirt"] = []()
        {
            return CarDirt::IsActive() ? CarDirt::GetCoverage() : 0.0f;
        };
        tuning["SetWashFilm"] = &SetCarWashFilm;
        tuning["Wash"] = []()
        {
            if (!CarDirt::IsActive())
            {
                return false;
            }
            CarDirt::Wash();
            return true;
        };

        // mean wear over the four tyres, 0 new to 1 destroyed, -1 without a car
        tuning["GetTireWear"] = [](std::optional<Entity*> entity)
        {
            Car* car = resolve_car(entity);
            Entity* root = car ? car->GetRootEntity() : nullptr;
            Physics* physics = root ? root->GetComponent<Physics>() : nullptr;
            if (!physics)
            {
                return -1.0f;
            }
            std::lock_guard lock(PhysicsWorld::GetMutex());
            const CarPhysics& vehicle = CarPhysics::Get(*physics);
            float wear = 0.0f;
            for (int i = 0; i < static_cast<int>(WheelIndex::Count); i++)
            {
                wear += vehicle.GetWheelWear(static_cast<WheelIndex>(i));
            }
            return wear / static_cast<float>(WheelIndex::Count);
        };
        tuning["ReplaceTires"] = [](std::optional<Entity*> entity)
        {
            Car* car = resolve_car(entity);
            Entity* root = car ? car->GetRootEntity() : nullptr;
            Physics* physics = root ? root->GetComponent<Physics>() : nullptr;
            if (!physics)
            {
                return false;
            }
            std::lock_guard lock(PhysicsWorld::GetMutex());
            CarPhysics::Get(*physics).ResetTireWear();
            return true;
        };

        tuning["SetNitrous"] = [](std::optional<Entity*> entity, bool active)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            if (auto* simulation = resolve_simulation(entity)) simulation->set_nitrous(active);
        };
        auto snapshot = [](std::optional<Entity*> entity) -> std::function<bool()>
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            auto* simulation = resolve_simulation(entity);
            if (!simulation) return {};
            return simulation->make_tuning_save(garage_path(*simulation));
        };
        tuning["Autosave"] = [snapshot](std::optional<Entity*> entity)
        {
            if (garage_write.valid() && garage_write.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return false;
            finish_garage_write();
            auto save = snapshot(entity);
            if (!save) return false;
            garage_write = ThreadPool::AddTask([save = std::move(save)]()
            {
                if (!save()) SP_LOG_ERROR("Garage autosave failed");
            });
            return true;
        };
        tuning["Save"] = [snapshot](std::optional<Entity*> entity)
        {
            finish_garage_write();
            auto save = snapshot(entity);
            return save && save();
        };
        tuning["Load"] = [](std::optional<Entity*> entity)
        {
            finish_garage_write();
            std::lock_guard lock(PhysicsWorld::GetMutex());
            auto* simulation = resolve_simulation(entity);
            return simulation && simulation->load_tuning(garage_path(*simulation));
        };

        tuning["ResetAll"] = [](std::optional<Entity*> entity)
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            ::car::Simulation* simulation = resolve_simulation(entity);
            return simulation && simulation->reset_upgrades();
        };

        tuning["GetStats"] = [](lua_State* s, std::optional<Entity*> entity) -> luau::Value
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            ::car::Simulation* simulation = resolve_simulation(entity);
            if (!simulation)
            {
                return {};
            }
            return make_stats(s, *simulation, simulation->get_spec());
        };

        // the stats the car would have with one part at another stage, nothing is fitted
        tuning["PreviewStats"] = [](lua_State* s, std::optional<Entity*> entity, const std::string& part, int stage) -> luau::Value
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            ::car::Simulation* simulation = resolve_simulation(entity);
            if (!simulation)
            {
                return {};
            }
            const ::car::car_preset spec = simulation->preview_upgrade_stage(part, stage);
            return make_stats(s, *simulation, spec);
        };
    }
}
