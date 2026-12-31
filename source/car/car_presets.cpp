/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "car_presets.h"
#include "car_calibration.h"
#include "../file_system/file_system.h"
#include "../../third_party/pugixml/pugixml.hpp"
#include <algorithm>
#include <filesystem>
#include <sstream>
#include <utility>
#include <mutex>
#include <unordered_set>

using namespace std;

namespace car
{
    namespace
    {
        // world loading creates car prefabs from multiple threads, definitions and
        // preset_registry are shared globals so their mutation must be serialized
        mutex load_mutex;
        mutex directory_mutex;
        unordered_set<string> loaded_directories;

        void read_float(pugi::xml_node node, const char* name, float& value)
        {
            if (pugi::xml_attribute attribute = node.attribute(name))
            {
                value = attribute.as_float(value);
            }
        }

        void read_int(pugi::xml_node node, const char* name, int& value)
        {
            if (pugi::xml_attribute attribute = node.attribute(name))
            {
                value = attribute.as_int(value);
            }
        }

        void read_bool(pugi::xml_node node, const char* name, bool& value)
        {
            if (pugi::xml_attribute attribute = node.attribute(name))
            {
                value = attribute.as_bool(value);
            }
        }

        // a named choice, written as its name or as its index, an unknown name is an error left for validation
        void read_choice(pugi::xml_node node, const char* name, std::initializer_list<const char*> choices, int& value)
        {
            pugi::xml_attribute attribute = node.attribute(name);
            if (!attribute)
            {
                return;
            }
            const string text = attribute.as_string();
            int index = 0;
            for (const char* choice : choices)
            {
                if (text == choice)
                {
                    value = index;
                    return;
                }
                index++;
            }
            char* end = nullptr;
            const long number = strtol(text.c_str(), &end, 10);
            value = end != text.c_str() && *end == '\0' ? static_cast<int>(number) : -1;
        }

        void read_float_array(pugi::xml_node node, const char* name, float* values, int count)
        {
            pugi::xml_attribute attribute = node.attribute(name);
            if (!attribute)
            {
                return;
            }

            // accept both comma and space separated lists by normalizing to spaces
            string text = attribute.as_string();
            for (char& character : text)
            {
                if (character == ',')
                {
                    character = ' ';
                }
            }

            stringstream stream(text);
            for (int i = 0; i < count; i++)
            {
                float value = 0.0f;
                if (!(stream >> value))
                {
                    break;
                }

                values[i] = value;
            }
        }

        suspension_mechanism parse_suspension_mechanism(const char* value)
        {
            const string mechanism = value ? value : "";
            if (mechanism == "macpherson")
            {
                return suspension_mechanism::macpherson;
            }
            if (mechanism == "multi_link")
            {
                return suspension_mechanism::multi_link;
            }
            return suspension_mechanism::double_wishbone;
        }

        void load_suspension_geometry(pugi::xml_node node, suspension_geometry& geometry)
        {
            if (!node)
            {
                return;
            }

            geometry.mechanism = parse_suspension_mechanism(node.attribute("mechanism").as_string("double_wishbone"));
            read_float(node, "chassis_inset", geometry.chassis_inset);
            read_float(node, "upper_chassis_inset", geometry.upper_chassis_inset);
            read_float(node, "lower_upright_inset", geometry.lower_upright_inset);
            read_float(node, "upper_upright_inset", geometry.upper_upright_inset);
            read_float(node, "upper_inner_y", geometry.upper_inner_y);
            read_float(node, "lower_inner_y", geometry.lower_inner_y);
            read_float(node, "upper_upright_y", geometry.upper_upright_y);
            read_float(node, "lower_upright_y", geometry.lower_upright_y);
            read_float(node, "arm_span", geometry.arm_span);
            read_float(node, "strut_top_y", geometry.strut_top_y);
            read_float(node, "strut_top_inset", geometry.strut_top_inset);
            read_float(node, "tie_rod_y", geometry.tie_rod_y);
            read_float(node, "tie_rod_z", geometry.tie_rod_z);
            read_float(node, "link_spread_y", geometry.link_spread_y);
            read_float(node, "link_spread_z", geometry.link_spread_z);
            const char* names[12] = {"upper_front_inner", "upper_front_outer", "upper_rear_inner", "upper_rear_outer",
                "lower_front_inner", "lower_front_outer", "lower_rear_inner", "lower_rear_outer", "toe_inner", "toe_outer", "shock_top", "shock_bottom"};
            read_bool(node, "explicit_hardpoints", geometry.explicit_hardpoints);
            for (int i = 0; i < 12; ++i) read_float_array(node, names[i], geometry.hardpoints[i], 3);
        }

        void load_assists(pugi::xml_node node, assist_settings& assists)
        {
            if (!node)
            {
                return;
            }
            read_float(node, "steering_speed_reduction", assists.steering_speed_reduction);
            read_float(node, "steering_speed_reference", assists.steering_speed_reference);
            read_float(node, "abs_level", assists.abs_level);
            read_float(node, "traction_control_level", assists.traction_control_level);
            read_float(node, "stability_level", assists.stability_level);
        }

        void load_validation_targets(pugi::xml_node node, validation_targets& validation)
        {
            if (!node)
            {
                return;
            }
            read_float(node, "settle_speed_max", validation.settle_speed_max);
            read_float(node, "zero_to_100_min", validation.zero_to_100_min);
            read_float(node, "zero_to_100_max", validation.zero_to_100_max);
            read_float(node, "braking_distance_min", validation.braking_distance_min);
            read_float(node, "braking_distance_max", validation.braking_distance_max);
            read_float(node, "skidpad_g_min", validation.skidpad_g_min);
            read_float(node, "skidpad_g_max", validation.skidpad_g_max);
        }

        void load_packaging(pugi::xml_node node, car_preset& preset)
        {
            auto& layout = preset.packaging;
            layout.authored = !!node;
            read_bool(node, "estimated", layout.estimated);
            read_float(node, "engine_output_side", layout.engine_output_side);
            auto read = [&](const char* name, component_packaging& part)
            {
                auto child = node.child(name);
                read_float_array(child, "position", part.position, 3);
                read_float_array(child, "size", part.size, 3);
                read_float_array(child, "axis", part.axis, 3);
            };
            read("engine", layout.engine); read("gearbox", layout.gearbox);
            read("motor", layout.motor); read("battery", layout.battery);
            read("inverter", layout.inverter); read("controller", layout.controller);
            for (int i = 0; i < 4; ++i) read(("boost" + std::to_string(i)).c_str(), layout.boost[i]);
        }

        void load_vehicle_packaging(pugi::xml_node root, const string& car_path, car_preset& preset)
        {
            // A car can override the catalogue in its parent cars directory.
            if (auto node = root.child("packaging")) { load_packaging(node, preset); return; }
            const auto catalogue_path = filesystem::path(car_path).parent_path().parent_path() / "packaging.xml";
            pugi::xml_document catalogue;
            catalogue.load_file(catalogue_path.c_str());
            const string file = spartan::FileSystem::GetFileNameFromFilePath(car_path);
            for (auto node : catalogue.child("vehicle_packaging").children("car"))
                if (file == node.attribute("file").as_string()) { load_packaging(node, preset); return; }
            // Unknown/custom cars retain a clearly labelled fallback, never a guessed make/model.
            auto& layout = preset.packaging;
            layout.engine.position[2] = preset.center_of_mass_z;
            layout.gearbox.position[2] = preset.center_of_mass_z - 0.5f;
            layout.gearbox.size[0] = 0.40f; layout.gearbox.size[1] = 0.35f; layout.gearbox.size[2] = 0.60f;
            layout.battery.position[1] = preset.underfloor_y + 0.08f;
            layout.battery.size[0] = 0.8f; layout.battery.size[1] = 0.12f; layout.battery.size[2] = 0.6f;
        }

        #if defined(_MSC_VER)
        __declspec(noinline)
        #elif defined(__GNUC__) || defined(__clang__)
        __attribute__((noinline))
        #endif
        void require_field(bool condition, const string& name, const char* field, bool& valid)
        {
            if (!condition)
            {
                SP_LOG_ERROR("car preset %s has invalid %s", name.c_str(), field);
                valid = false;
            }
        }

        bool validate_preset(car_preset& preset, const string& name)
        {
            auto finite_range = [](float value, float minimum, float maximum) { return std::isfinite(value) && value >= minimum && value <= maximum; };
            bool valid = true;
            auto require = [&](bool condition, const char* field)
            {
                require_field(condition, name, field, valid);
            };

            const auto& layout = preset.packaging;
            require(layout.engine_output_side == -1 || layout.engine_output_side == 1, "packaging.engine_output_side");
            auto check_packaging = [&](const component_packaging& part)
            {
                float axis_length = 0;
                for (int i = 0; i < 3; ++i)
                {
                    require(finite_range(part.position[i], -8, 8), "packaging.position");
                    require(finite_range(part.size[i], 0.01f, 5), "packaging.size");
                    axis_length += part.axis[i] * part.axis[i];
                }
                require(finite_range(axis_length, 0.99f, 1.01f), "packaging.axis");
            };
            for (const auto* part : {&layout.engine, &layout.gearbox, &layout.motor, &layout.battery, &layout.inverter, &layout.controller}) check_packaging(*part);
            for (const auto& part : layout.boost) check_packaging(part);
            require(finite_range(preset.mass, 200.0f, 5000.0f), "mass");
            require(finite_range(preset.length, 2.0f, 8.0f), "length");
            require(finite_range(preset.width, 1.0f, 3.0f), "width");
            require(finite_range(preset.height, 0.7f, 3.0f), "height");
            require(finite_range(preset.wheelbase, 1.5f, 5.0f), "wheelbase");
            require(finite_range(preset.track_front, 1.0f, 2.5f) && finite_range(preset.track_rear, 1.0f, 2.5f), "track");
            require(finite_range(preset.front_wheel_radius, 0.2f, 0.7f) && finite_range(preset.rear_wheel_radius, 0.2f, 0.7f), "wheel_radius");
            require(finite_range(preset.front_wheel_width, 0.1f, 0.6f) && finite_range(preset.rear_wheel_width, 0.1f, 0.6f), "wheel_width");
            require(finite_range(preset.suspension_height, 0.05f, 1.5f), "suspension_height");
            require(finite_range(preset.suspension_travel, 0.04f, 0.7f), "suspension_travel");
            require(finite_range(preset.front_spring_freq, 0.5f, 5.0f) && finite_range(preset.rear_spring_freq, 0.5f, 5.0f), "spring_frequency");
            require(finite_range(preset.front_damping_ratio, 0.1f, 2.0f) && finite_range(preset.rear_damping_ratio, 0.1f, 2.0f), "damping_ratio");
            require(finite_range(preset.damping_bump_ratio, 0.05f, 3.0f) && finite_range(preset.damping_rebound_ratio, 0.05f, 3.0f), "low_speed_damping");
            require(finite_range(preset.damping_bump_high_speed_ratio, 0.05f, 3.0f) && finite_range(preset.damping_rebound_high_speed_ratio, 0.05f, 3.0f), "high_speed_damping");
            require(finite_range(preset.damper_knee_velocity, 0.01f, 10.0f), "damper_knee_velocity");
            require(finite_range(preset.max_steer_angle, 0.1f, 1.2f), "max_steer_angle");
            require(finite_range(preset.tire_friction, 0.3f, 2.5f), "tire_friction");
            require(preset.gear_count >= 3 && preset.gear_count <= max_gears, "gear_count");
            require(preset.drivetrain_type >= 0 && preset.drivetrain_type <= 2, "drivetrain_type");
            require(!preset.part_time_4wd || preset.drivetrain_type == 2, "part_time_4wd");
            require(!preset.center_release_on_handbrake || preset.drivetrain_type == 2, "center_release_on_handbrake");
            require(!preset.rear_spool || preset.drivetrain_type != 1, "rear_spool");
            require(preset.diff_type >= 0 && preset.diff_type <= 2, "diff_type");
            if (preset.diff_type == 2)
            {
                require(finite_range(preset.lsd_preload, 0.0f, 1e6f), "lsd_preload");
                require(finite_range(preset.lsd_viscous, 0.0f, 1e6f), "lsd_viscous");
                require(finite_range(preset.lsd_lock_ratio_accel, 0.0f, 1.0f), "lsd_lock_ratio_accel");
                require(finite_range(preset.lsd_lock_ratio_decel, 0.0f, 1.0f), "lsd_lock_ratio_decel");
            }
            require(finite_range(preset.engine_idle_rpm, 300.0f, 2000.0f) && finite_range(preset.engine_redline_rpm, preset.engine_idle_rpm + 500.0f, 20000.0f) && finite_range(preset.engine_max_rpm, preset.engine_redline_rpm, 22000.0f), "engine_speed_range");
            require(finite_range(preset.engine_peak_torque, 10.0f, 5000.0f) && finite_range(preset.engine_inertia, 0.01f, 10.0f) && finite_range(preset.engine_friction, 0.0f, 10.0f) && finite_range(preset.engine_rpm_smoothing, 0.1f, 100.0f), "engine_response");
            require(preset.engine_sound_cylinders >= 1 && preset.engine_sound_cylinders <= max_engine_cylinders, "engine_sound_cylinders");
            require(preset.engine_sound_banks >= 1 && preset.engine_sound_banks <= 2, "engine_sound_banks");
            require(finite_range(preset.engine_displacement_l, 0.1f, 20.0f) && finite_range(preset.engine_bore_mm, 30.0f, 200.0f) && finite_range(preset.engine_stroke_mm, 30.0f, 200.0f) && finite_range(preset.engine_compression_ratio, 5.0f, 25.0f), "engine_sound_geometry");
            require(finite_range(preset.engine_piston_mass, 0.0f, 5.0f) && finite_range(preset.engine_rod_mass, 0.0f, 5.0f) &&
                finite_range(preset.engine_reciprocating_mass_scale, 0.1f, 3.0f), "engine_reciprocating_mass");
            require(!preset.engine_rod_length_mm || finite_range(preset.engine_rod_length_mm, 0.55f * preset.engine_stroke_mm, 600.0f), "engine_rod_length_mm");
            require(!preset.engine_block_mass || finite_range(preset.engine_block_mass, 1.0f, 1200.0f), "engine_block_mass");
            require(!preset.engine_mount_frequency || finite_range(preset.engine_mount_frequency, 5.0f, 35.0f), "engine_mount_frequency");
            require(!preset.engine_mount_damping_ratio || finite_range(preset.engine_mount_damping_ratio, 0.01f, 2.0f), "engine_mount_damping_ratio");
            require(finite_range(preset.exhaust_primary_length_m, 0.05f, 3.0f) && finite_range(preset.exhaust_collector_length_m, 0.1f, 10.0f), "engine_sound_exhaust");
            require(finite_range(preset.engine_bank_angle_deg, 0.0f, 180.0f) && finite_range(preset.exhaust_tailpipe_length_m, 0.05f, 5.0f) && finite_range(preset.exhaust_muffler_level, 0.0f, 1.0f), "engine_sound_layout");
            bool firing_order_used[max_engine_cylinders] = {};
            const int sound_cylinders = std::clamp(preset.engine_sound_cylinders, 1, max_engine_cylinders);
            require(finite_range(preset.intake_runner_length_m, 0.0f, 2.0f) && finite_range(preset.intake_valve_duration_deg, 120.0f, 320.0f) && finite_range(preset.engine_combustion_variation, 0.0f, 0.2f), "engine_sound_intake_combustion");
            require(finite_range(preset.exhaust_header_evenness, 0.0f, 1.0f) && finite_range(preset.exhaust_catalyst_density, 0.0f, 1.0f) && finite_range(preset.exhaust_overrun_fuel, 0.0f, 1.0f), "engine_sound_exhaust_parts");
            float firing_interval_sum = 0.0f;
            bool explicit_firing = false;
            for (int i = 0; i < sound_cylinders; i++)
            {
                float interval = preset.engine_firing_intervals_deg[i];
                require(finite_range(interval, 0.0f, 720.0f), "engine_firing_intervals");
                explicit_firing |= interval != 0.0f;
                firing_interval_sum += interval;
            }
            if (explicit_firing)
            {
                require(fabsf(firing_interval_sum - 720.0f) < 0.1f, "engine_firing_intervals_sum");
                for (int i = 0; i < sound_cylinders; i++)
                    require(preset.engine_firing_intervals_deg[i] >= 1.0f, "engine_firing_interval_positive");
            }
            for (int i = 0; i < sound_cylinders; i++)
            {
                if (!finite_range(preset.engine_firing_order[i], 0.0f, static_cast<float>(sound_cylinders - 1)) ||
                    !finite_range(preset.engine_cylinder_bank[i], 0.0f, 1.0f) ||
                    floorf(preset.engine_firing_order[i]) != preset.engine_firing_order[i] ||
                    floorf(preset.engine_cylinder_bank[i]) != preset.engine_cylinder_bank[i])
                {
                    require(false, "engine_firing_order_bank_indices");
                    continue;
                }
                int cylinder = static_cast<int>(preset.engine_firing_order[i]);
                int bank = static_cast<int>(preset.engine_cylinder_bank[i]);
                require(cylinder >= 0 && cylinder < preset.engine_sound_cylinders && !firing_order_used[cylinder], "engine_firing_order");
                require(bank >= 0 && bank < preset.engine_sound_banks, "engine_cylinder_bank");
                if (cylinder >= 0 && cylinder < max_engine_cylinders)
                {
                    firing_order_used[cylinder] = true;
                }
            }
            require(preset.forced_induction >= 0 && preset.forced_induction <= 3, "forced_induction");
            require(preset.turbo_count >= 1 && preset.turbo_count <= 4, "turbo_count");
            require(finite_range(preset.supercharger_drive_ratio, 0.5f, 20.0f) && preset.supercharger_lobes >= 2 && preset.supercharger_lobes <= 16, "supercharger_drive");
            require(preset.valves_per_cylinder >= 2 && preset.valves_per_cylinder <= 5 && preset.camshafts_per_bank >= 0 && preset.camshafts_per_bank <= 2, "valvetrain");
            require(preset.cam_drive >= 0 && preset.cam_drive <= 2, "cam_drive");
            require(preset.fuel_injection >= 0 && preset.fuel_injection <= 3, "fuel_injection");
            require(finite_range(preset.cooling_fan_ratio, 0.2f, 5.0f) && preset.cooling_fan_blades >= 1 && preset.cooling_fan_blades <= 32, "cooling_fan");
            require(preset.exhaust_crossover >= 0 && preset.exhaust_crossover <= 3, "exhaust_crossover");
            require(preset.gearbox_type >= 0 && preset.gearbox_type <= 3, "gearbox_type");
            require(preset.electric_motor_pole_pairs >= 1 && preset.electric_motor_pole_pairs <= 16, "electric_motor_pole_pairs");
            float crank_axis_length = sqrtf(preset.engine_crank_axis_x * preset.engine_crank_axis_x + preset.engine_crank_axis_y * preset.engine_crank_axis_y + preset.engine_crank_axis_z * preset.engine_crank_axis_z);
            require(finite_range(crank_axis_length, 0.99f, 1.01f), "engine_crank_axis");
            require(finite_range(preset.final_drive, 0.1f, 10.0f) && finite_range(preset.clutch_engagement_rate, 0.1f, 100.0f) && finite_range(preset.clutch_max_torque, 10.0f, 10000.0f) && finite_range(preset.driveline_inertia, 0.001f, 10.0f) && finite_range(preset.drivetrain_efficiency, 0.1f, 1.0f) && finite_range(preset.driveshaft_stiffness, 1.0f, 1000000.0f) && finite_range(preset.driveshaft_damping, 0.0f, 10000.0f), "drivetrain");
            require(finite_range(preset.arb_mass, 0.5f, 40.0f) && finite_range(preset.coilover_mass, 0.5f, 30.0f) && finite_range(preset.halfshaft_mass, 0.5f, 30.0f) && finite_range(preset.driveshaft_mass, 0.5f, 40.0f) && finite_range(preset.differential_mass, 1.0f, 80.0f), "driveline_mass");
            if (preset.inertia_xx > 0.0f || preset.inertia_yy > 0.0f || preset.inertia_zz > 0.0f)
            {
                require(finite_range(preset.inertia_xx, 50.0f, 20000.0f) && finite_range(preset.inertia_yy, 50.0f, 20000.0f) && finite_range(preset.inertia_zz, 50.0f, 20000.0f), "chassis_inertia");
            }
            require(finite_range(preset.transfer_ratio, 0.1f, 10.0f), "transfer_ratio");
            require(std::isfinite(preset.gear_ratios[1]) && fabsf(preset.gear_ratios[1]) <= 1e-6f, "neutral_gear_ratio");
            for (int i = 0; i < std::clamp(preset.gear_count, 0, max_gears); i++)
            {
                if (i != 1)
                {
                    require(preset.gear_final_drives[i] == 0 || finite_range(preset.gear_final_drives[i], 0.1f, 10.0f), "gear_final_drives");
                    require(finite_range(fabsf(preset.gear_ratios[i]), 0.1f, 10.0f), "gear_ratio");
                }
            }
            require(finite_range(preset.brake_thermal_mass, 0.1f, 100.0f), "brake_thermal_mass");
            require(finite_range(preset.brake_emissivity, 0, 1), "brake_emissivity");
            require(finite_range(preset.brake_cooling_base, 0, 10000) && finite_range(preset.brake_cooling_airflow, 0, 10000), "brake_cooling");
            require(finite_range(preset.brake_specific_heat, 100.0f, 3000.0f), "brake_specific_heat");
            require((preset.tire_surface_heat_capacity == 0 || finite_range(preset.tire_surface_heat_capacity, 100.0f, 100000.0f))
                && finite_range(preset.tire_core_heat_capacity, 100.0f, 200000.0f), "tire_heat_capacity");
            require(finite_range(preset.tire_surface_core_conductance, 0.0f, 10000.0f)
                && finite_range(preset.tire_heat_transfer_static, 0.0f, 1000.0f)
                && finite_range(preset.tire_heat_transfer_airflow, 0.0f, 100.0f), "tire_heat_transfer");
            require(finite_range(preset.brake_ambient_temp, 0.0f, 100.0f) && finite_range(preset.brake_optimal_temp, preset.brake_ambient_temp, 1000.0f) && finite_range(preset.brake_fade_temp, preset.brake_optimal_temp, 1500.0f) && finite_range(preset.brake_max_temp, preset.brake_fade_temp, 2000.0f), "brake_temperature_range");
            require(finite_range(preset.load_reference, 100.0f, 20000.0f), "load_reference");
            require(finite_range(preset.tire_temp_range, 1.0f, 300.0f), "tire_temp_range");
            require(finite_range(preset.tire_carcass_stiffness_fraction, 0.05f, 1.0f), "tire_carcass_stiffness_fraction");
            require(finite_range(preset.hub_bearing_bore, 0.001f, 0.5f) && finite_range(preset.hub_bearing_mu, 0, 0.1f) &&
                finite_range(preset.hub_seal_torque, 0, 100), "hub_bearing");
            require(finite_range(preset.tire_cross_scrub_loss, 0.0f, 0.95f), "tire_cross_scrub_loss");
            require(finite_range(preset.tire_belt_compliance_share, 0.0f, 1.0f), "tire_belt_compliance_share");
            require(finite_range(preset.tire_carcass_twist, 0.0f, 2.0f), "tire_carcass_twist");
            require(finite_range(preset.tire_camber_reduction_moment, 0.0f, 1.0f), "tire_camber_reduction_moment");
            require(finite_range(preset.center_diff_coupling, 0.0f, 100000.0f), "center_diff_coupling");
            require(finite_range(preset.tire_vertical_stiffness, 10000.0f, 1000000.0f), "tire_vertical_stiffness");
            require(preset.tire_rim_radius == 0 || (preset.tire_rim_radius >= 0.1f && preset.tire_rim_radius <= std::min(preset.front_wheel_radius, preset.rear_wheel_radius) - 0.02f), "tire_rim_radius");
            require(finite_range(preset.chassis_torsional_stiffness, 300.0f, 200000.0f), "chassis_torsional_stiffness");
            require(finite_range(preset.tire_relaxation_length, 0.01f, 5.0f), "tire_relaxation_length");
            require(finite_range(preset.tire_lateral_response_time, 0.0f, 1.0f), "tire_lateral_response_time");
            require(finite_range(preset.tire_pressure, 0.5f, 6.0f) && finite_range(preset.tire_pressure_optimal, 0.5f, 6.0f), "tire_pressure");
            require(preset.rear_tire_pressure == 0 || finite_range(preset.rear_tire_pressure, 0.5f, 6.0f), "rear_tire_pressure");
            require(finite_range(preset.lat_B, 0.1f, 50.0f) && finite_range(preset.lat_C, 0.1f, 5.0f) && finite_range(preset.lat_D, 0.1f, 3.0f), "lateral_tire_coefficients");
            require(finite_range(preset.long_B, 0.1f, 50.0f) && finite_range(preset.long_C, 0.1f, 5.0f) && finite_range(preset.long_D, 0.1f, 3.0f), "longitudinal_tire_coefficients");
            require(finite_range(preset.combined_long_B, 0.1f, 50.0f) && finite_range(preset.combined_long_C, 0.1f, 5.0f) && finite_range(preset.combined_long_E, -2.0f, 2.0f), "combined_longitudinal_tire_coefficients");
            require(finite_range(preset.combined_lat_B, 0.1f, 50.0f) && finite_range(preset.combined_lat_C, 0.1f, 5.0f) && finite_range(preset.combined_lat_E, -2.0f, 2.0f), "combined_lateral_tire_coefficients");
            require(preset.tire_model_type >= 0 && preset.tire_model_type <= 1, "tire_model_type");
            require(finite_range(preset.tread_stiffness_long, 1.0e6f, 2.0e8f) && finite_range(preset.tread_stiffness_lat, 1.0e6f, 2.0e8f), "tread_stiffness");
            require(finite_range(preset.tire_slide_friction_ratio, 0.2f, 1.0f), "tire_slide_friction_ratio");
            require(preset.tire_probe_rows >= 1 && preset.tire_probe_rows <= max_tire_probe_rows, "tire_probe_rows");
            require(preset.tire_probe_columns >= 1 && preset.tire_probe_columns <= max_tire_probe_columns, "tire_probe_columns");
            require(finite_range(preset.tire_probe_arc, 0.0f, 0.7f), "tire_probe_arc");
            require(finite_range(preset.tire_tread_width_ratio, 0.01f, 1.0f), "tire_tread_width_ratio");
            require(finite_range(preset.tire_crown_drop, 0.0f, 0.03f), "tire_crown_drop");
            require(finite_range(preset.bushing_stiffness_radial, 1.0e5f, 1.0e10f), "bushing_stiffness_radial");
            require(finite_range(preset.bushing_stiffness_axial, 1.0e5f, 1.0e10f), "bushing_stiffness_axial");
            require(preset.bushing_stiffness_axial <= preset.bushing_stiffness_radial, "bushing_stiffness_order");
            require(finite_range(preset.bushing_damping, 0.0f, 200000.0f), "bushing_damping");
            require(finite_range(preset.bushing_max_deflection, 0.0002f, 0.02f), "bushing_max_deflection");

            // the brush model derives cornering stiffness from tread stiffness and patch geometry, so
            // the authored numbers can be checked against what a tire of this size actually measures
            if (preset.tire_model_type == static_cast<int>(tire_model::brush))
            {
                const float radius     = std::max((preset.front_wheel_radius + preset.rear_wheel_radius) * 0.5f, 0.05f);
                const float width      = std::max((preset.front_wheel_width + preset.rear_wheel_width) * 0.5f, 0.05f);
                const float deflection = preset.load_reference / std::max(preset.tire_vertical_stiffness, 1.0f);
                const float patch_half = sqrtf(std::max(radius * deflection, 1e-6f));
                const float stiffness  = preset.tread_stiffness_lat * patch_half * patch_half * width * 2.0f;
                const float per_degree = stiffness / 57.29578f;
                if (per_degree < 350.0f || per_degree > 2600.0f)
                {
                    SP_LOG_WARNING(
                        "car preset %s brush tire makes %.0f N per degree of cornering stiffness at %.0f N of load over a %.0f mm patch, a tire this size measures 350 to 2600, adjust tread_stiffness_lat",
                        name.c_str(),
                        per_degree,
                        preset.load_reference,
                        patch_half * 2000.0f
                    );
                }
            }

            require(finite_range(preset.max_susp_force, 1000.0f, 500000.0f) && finite_range(preset.max_damper_velocity, 0.1f, 50.0f), "suspension_force_limits");
            require(finite_range(preset.bump_stop_stiffness, 1000.0f, 5000000.0f) && finite_range(preset.bump_stop_threshold, 0.5f, 1.2f), "bump_stop");
            require(finite_range(preset.bump_stop_progression, 0.0f, 20.0f), "bump_stop_progression");
            require(finite_range(preset.packer_threshold, preset.bump_stop_threshold, 1.5f) && finite_range(preset.packer_stiffness, 10000.0f, 10000000.0f), "packer");
            require(finite_range(preset.front_disc_thickness, 0, 0.1f) && finite_range(preset.rear_disc_thickness, 0, 0.1f), "disc_thickness");
            if (preset.front_piston_area != 0 || preset.rear_piston_area != 0)
            {
                require(finite_range(preset.front_piston_area, 0.00001f, 0.05f) && finite_range(preset.rear_piston_area, 0.00001f, 0.05f)
                    && preset.front_disc_diameter > 0 && preset.rear_disc_diameter > 0, "brake_hardware");
            }
            require(finite_range(preset.front_disc_diameter, 0, 1) && finite_range(preset.rear_disc_diameter, 0, 1), "disc_diameter");
            require(preset.compressor_efficiency == 0 || finite_range(preset.compressor_efficiency, 0.1f, 1.0f), "compressor_efficiency");
            require(finite_range(preset.intercooler_effectiveness, 0, 1), "intercooler_effectiveness");
            require(preset.launch_control_rpm == 0 || finite_range(preset.launch_control_rpm, preset.engine_idle_rpm, preset.engine_redline_rpm), "launch_control_rpm");
            require(finite_range(preset.rear_pressure_knee, 0.0f, 1.0f) && finite_range(preset.rear_pressure_slope, 0.0f, 1.0f), "rear_pressure_valve");
            require(finite_range(preset.steering_shaft_stiffness, 1.0f, 100000.0f) &&
                    finite_range(preset.steering_bar_stiffness, 1.0f, 100000.0f) &&
                    finite_range(preset.steering_bar_stop, 0.0f, 3.14159265f), "steering_column");
            require(finite_range(preset.steering_rate, 0.1f, 20.0f) && finite_range(preset.steering_linearity, 0.1f, 5.0f), "steering_response");
            require(std::isfinite(preset.throttle_smoothing) && preset.throttle_smoothing > 0, "throttle_smoothing");
            require(std::isfinite(preset.brake_smoothing) && preset.brake_smoothing > 0, "brake_smoothing");
            require(finite_range(preset.steering_deadzone, 0.0f, 0.5f) && finite_range(preset.input_deadzone, 0.0f, 0.5f), "input_deadzones");
            require(finite_range(preset.center_of_mass_x, -preset.width * 0.5f, preset.width * 0.5f), "center_of_mass_x");
            require(finite_range(preset.center_of_mass_y, -preset.height, preset.height), "center_of_mass_y");
            require(finite_range(preset.center_of_mass_z, -preset.length * 0.5f, preset.length * 0.5f), "center_of_mass_z");

            // Rollover margin at nominal axle loads and inflation.
            {
                const float track_avg = (preset.track_front + preset.track_rear) * 0.5f;
                const float cg_height = nominal_ride_pose(preset).ground_height(preset.center_of_mass_y, preset.center_of_mass_z);
                const float stability_factor = track_avg / std::max(cg_height * 2.0f, 0.01f);
                // measured against the declared skidpad rather than the pacejka peak, the margin covers
                // kerbs and transients which push well past the steady state number
                const float cornering_limit = preset.validation.skidpad_g_max;
                if (cg_height > 0.05f && std::isfinite(cornering_limit) && stability_factor < cornering_limit * 1.3f)
                {
                    SP_LOG_WARNING(
                        "car preset %s tips before it slides, cg is %.2f m up for a %.2f m track which rolls at %.2f g against a %.2f g skidpad, check the center of mass",
                        name.c_str(),
                        cg_height,
                        track_avg,
                        stability_factor,
                        cornering_limit
                    );
                }
            }
            auto validate_geometry = [&](const suspension_geometry& geometry, float track, const char* field)
            {
                bool geometry_valid = finite_range(geometry.chassis_inset, 0.1f, 0.9f) && finite_range(geometry.upper_chassis_inset, 0.1f, 0.95f) && finite_range(geometry.lower_upright_inset, 0.0f, 0.3f) && finite_range(geometry.upper_upright_inset, 0.0f, 0.4f) && finite_range(geometry.arm_span, 0.05f, 0.6f) && finite_range(geometry.strut_top_y, 0.1f, 1.2f) && finite_range(geometry.strut_top_inset, 0.05f, 0.8f) && geometry.upper_upright_y > geometry.lower_upright_y && geometry.upper_inner_y > geometry.lower_inner_y;
                if (geometry.explicit_hardpoints)
                {
                    for (const auto& point : geometry.hardpoints)
                        for (float coordinate : point) geometry_valid &= finite_range(coordinate, -2.0f, 2.0f);
                    for (int i = 0; i < 4; ++i)
                    {
                        float length2 = 0;
                        for (int j = 0; j < 3; ++j) { float d = geometry.hardpoints[2*i][j] - geometry.hardpoints[2*i+1][j]; length2 += d*d; }
                        geometry_valid &= length2 > 0.0025f;
                    }
                }
                require(geometry_valid, field);
                if (!geometry_valid || geometry.mechanism == suspension_mechanism::macpherson)
                {
                    return;
                }

                // the two arm lines meet at the instant centre, the horizontal reach from the contact
                // patch out to it is the swing arm length and its inverse is the camber gain in bump
                const float half_track      = track * 0.5f;
                const float lower_inner_x   = half_track * geometry.chassis_inset;
                const float upper_inner_x   = half_track * geometry.upper_chassis_inset;
                const float lower_outer_x   = half_track - geometry.lower_upright_inset;
                const float upper_outer_x   = half_track - geometry.upper_upright_inset;
                const float lower_run       = lower_outer_x - lower_inner_x;
                const float upper_run       = upper_outer_x - upper_inner_x;
                if (lower_run < 0.05f || upper_run < 0.05f)
                {
                    require(false, field);
                    return;
                }

                // a multi link hangs its outer joints off the link spread, the wishbone off the upright
                const bool  is_multi_link = geometry.mechanism == suspension_mechanism::multi_link;
                const float upper_outer_y = is_multi_link ?  geometry.link_spread_y : geometry.upper_upright_y;
                const float lower_outer_y = is_multi_link ? -geometry.link_spread_y : geometry.lower_upright_y;
                const float lower_slope   = (lower_outer_y - geometry.lower_inner_y) / lower_run;
                const float upper_slope   = (upper_outer_y - geometry.upper_inner_y) / upper_run;
                const float convergence = lower_slope - upper_slope;
                if (fabsf(convergence) < 1e-4f)
                {
                    SP_LOG_WARNING("car preset %s %s has parallel arms so the wheel gains no camber in bump", name.c_str(), field);
                    return;
                }

                const float lower_at_zero  = geometry.lower_inner_y - lower_slope * lower_inner_x;
                const float upper_at_zero  = geometry.upper_inner_y - upper_slope * upper_inner_x;
                const float instant_centre = (upper_at_zero - lower_at_zero) / convergence;
                const float swing_arm      = half_track - instant_centre;
                const float camber_gain    = swing_arm > 0.1f ? 57.29578f / (swing_arm * 100.0f) : 0.0f;
                if (camber_gain < 0.18f)
                {
                    SP_LOG_WARNING(
                        "car preset %s %s gains only %.2f deg of camber per cm of bump over a %.1f m swing arm, shorten the upper arm",
                        name.c_str(),
                        field,
                        camber_gain,
                        swing_arm
                    );
                }
            };
            validate_geometry(preset.front_geometry, preset.track_front, "front_suspension_geometry");
            validate_geometry(preset.rear_geometry, preset.track_rear, "rear_suspension_geometry");

            require(finite_range(preset.assists.steering_speed_reduction, 0.0f, 0.9f), "steering_speed_reduction");
            require(finite_range(preset.assists.steering_speed_reference, 5.0f, 100.0f), "steering_speed_reference");
            require(finite_range(preset.assists.abs_level, 0.0f, 1.0f), "abs_level");
            require(finite_range(preset.assists.traction_control_level, 0.0f, 1.0f), "traction_control_level");
            require(finite_range(preset.assists.stability_level, 0.0f, 1.0f), "stability_level");
            require(finite_range(preset.validation.settle_speed_max, 0.001f, 1.0f), "settle_speed_max");
            require(finite_range(preset.validation.zero_to_100_min, 0.5f, 30.0f) && finite_range(preset.validation.zero_to_100_max, 0.5f, 30.0f) && preset.validation.zero_to_100_min < preset.validation.zero_to_100_max, "zero_to_100_range");
            require(finite_range(preset.validation.braking_distance_min, 5.0f, 200.0f) && finite_range(preset.validation.braking_distance_max, 5.0f, 200.0f) && preset.validation.braking_distance_min < preset.validation.braking_distance_max, "braking_distance_range");
            require(finite_range(preset.validation.skidpad_g_min, 0.1f, 3.0f) && finite_range(preset.validation.skidpad_g_max, 0.1f, 3.0f) && preset.validation.skidpad_g_min < preset.validation.skidpad_g_max, "skidpad_range");
            auto curve_valid = [&](const float* x, const float* y, int count) {
                if (count == 0) return true;
                if (count < 2 || count > 16) return false;
                for (int i = 0; i < count; ++i)
                    if (!std::isfinite(x[i]) || !finite_range(y[i], 0, 2000) || (i && x[i] <= x[i-1])) return false;
                return true;
            };
            require(curve_valid(preset.motor_efficiency_rpm, preset.motor_efficiency_value, preset.motor_efficiency_count), "motor_efficiency_map");
            for (int i = 0; i < std::clamp(preset.motor_efficiency_count, 0, 16); ++i) require(finite_range(preset.motor_efficiency_value[i], 0.1f, 1), "motor_efficiency_value");
            require(finite_range(preset.yaw_control_gain, 0, 50) && finite_range(preset.regen_power_kw, 0, 1000) && finite_range(preset.starter_torque, 1, 1000) && finite_range(preset.engine_stall_rpm, 1, preset.engine_idle_rpm), "powertrain_control_limits");
            require(curve_valid(preset.engine_map_rpm, preset.engine_map_torque, preset.engine_map_count), "engine_map_torque");
            require(curve_valid(preset.aero_speed_x, preset.aero_speed_scale, preset.aero_speed_count), "aero_speed_scale");
            require(curve_valid(preset.aero_height_x, preset.aero_height_scale, preset.aero_height_count), "aero_height_scale");
            require(curve_valid(preset.aero_pitch_x, preset.aero_front_scale, preset.aero_pitch_count), "aero_front_scale");
            require(curve_valid(preset.aero_pitch_x, preset.aero_rear_scale, preset.aero_pitch_count), "aero_rear_scale");
            require(curve_valid(preset.aero_yaw_x, preset.aero_yaw_scale, preset.aero_yaw_count), "aero_yaw_scale");
            require(curve_valid(preset.aero_yaw_x, preset.aero_drag_scale, preset.aero_yaw_count), "aero_drag_scale");
            require(finite_range(preset.tire_pressure_reference_temp, -50, 100) && finite_range(preset.tire_damage_energy, 1000, 1e9f) && finite_range(preset.tire_hydroplaning_speed, 1, 200), "tire_environment");
            require(finite_range(preset.battery_capacity_kwh, 0.01f, 500) && finite_range(preset.battery_initial_soc, 0, 1), "battery_energy");
            require(finite_range(preset.motor_efficiency, 0.1f, 1) && finite_range(preset.battery_efficiency, 0.1f, 1) && finite_range(preset.battery_heat_capacity, 100, 1e8f) && finite_range(preset.battery_cooling, 0, 1e5f), "battery_losses");
            require(finite_range(preset.battery_derate_temp, 0, 150) && preset.battery_cutoff_temp > preset.battery_derate_temp && finite_range(preset.battery_cutoff_temp, 1, 200), "battery_thermal_limits");
            return valid;
        }

        void load_preset(pugi::xml_node node, car_preset& preset)
        {
            struct float_field
            {
                const char* name;
                float car_preset::* member;
            };
            struct int_field
            {
                const char* name;
                int car_preset::* member;
            };
            struct bool_field
            {
                const char* name;
                bool car_preset::* member;
            };
            struct curve16_field
            {
                const char* name;
                float (car_preset::* member)[16];
            };
            struct gear_array_field
            {
                const char* name;
                float (car_preset::* member)[max_gears];
            };
            struct engine_array_field
            {
                const char* name;
                float (car_preset::* member)[max_engine_cylinders];
            };

            static constexpr float_field float_fields[] =
            {
                { "mass",                             &car_preset::mass },
                { "length",                           &car_preset::length },
                { "width",                            &car_preset::width },
                { "height",                           &car_preset::height },
                { "wheelbase",                        &car_preset::wheelbase },
                { "track_front",                      &car_preset::track_front },
                { "track_rear",                       &car_preset::track_rear },
                { "suspension_height",                &car_preset::suspension_height },
                { "suspension_travel",                &car_preset::suspension_travel },
                { "front_wheel_radius",               &car_preset::front_wheel_radius },
                { "rear_wheel_radius",                &car_preset::rear_wheel_radius },
                { "front_wheel_width",                &car_preset::front_wheel_width },
                { "rear_wheel_width",                 &car_preset::rear_wheel_width },
                { "wheel_mass",                       &car_preset::wheel_mass },
                { "upright_mass",                     &car_preset::upright_mass },
                { "suspension_link_mass",             &car_preset::suspension_link_mass },
                { "steering_rack_mass",               &car_preset::steering_rack_mass },
                { "arb_mass",                         &car_preset::arb_mass },
                { "coilover_mass",                    &car_preset::coilover_mass },
                { "halfshaft_mass",                   &car_preset::halfshaft_mass },
                { "driveshaft_mass",                  &car_preset::driveshaft_mass },
                { "differential_mass",                &car_preset::differential_mass },
                { "inertia_xx",                       &car_preset::inertia_xx },
                { "inertia_yy",                       &car_preset::inertia_yy },
                { "inertia_zz",                       &car_preset::inertia_zz },
                { "underfloor_y",                     &car_preset::underfloor_y },
                { "tire_pressure_reference_temp",     &car_preset::tire_pressure_reference_temp },
                { "tire_damage_energy",               &car_preset::tire_damage_energy },
                { "tire_damage_temp",                 &car_preset::tire_damage_temp },
                { "tire_hydroplaning_speed",          &car_preset::tire_hydroplaning_speed },
                { "battery_capacity_kwh",             &car_preset::battery_capacity_kwh },
                { "battery_initial_soc",              &car_preset::battery_initial_soc },
                { "motor_efficiency",                 &car_preset::motor_efficiency },
                { "battery_efficiency",               &car_preset::battery_efficiency },
                { "battery_heat_capacity",            &car_preset::battery_heat_capacity },
                { "battery_cooling",                  &car_preset::battery_cooling },
                { "battery_derate_temp",              &car_preset::battery_derate_temp },
                { "battery_cutoff_temp",              &car_preset::battery_cutoff_temp },
                { "regen_power_kw",                   &car_preset::regen_power_kw },
                { "engine_stall_rpm",                 &car_preset::engine_stall_rpm },
                { "starter_torque",                   &car_preset::starter_torque },
                { "yaw_control_gain",                 &car_preset::yaw_control_gain },
                { "inertia_xy",                       &car_preset::inertia_xy },
                { "inertia_xz",                       &car_preset::inertia_xz },
                { "inertia_yz",                       &car_preset::inertia_yz },
                { "engine_idle_rpm",                  &car_preset::engine_idle_rpm },
                { "engine_redline_rpm",               &car_preset::engine_redline_rpm },
                { "engine_max_rpm",                   &car_preset::engine_max_rpm },
                { "engine_peak_torque",               &car_preset::engine_peak_torque },
                { "engine_peak_torque_rpm",           &car_preset::engine_peak_torque_rpm },
                { "engine_inertia",                   &car_preset::engine_inertia },
                { "engine_friction",                  &car_preset::engine_friction },
                { "engine_rpm_smoothing",             &car_preset::engine_rpm_smoothing },
                { "engine_crank_axis_x",              &car_preset::engine_crank_axis_x },
                { "engine_crank_axis_y",              &car_preset::engine_crank_axis_y },
                { "engine_crank_axis_z",              &car_preset::engine_crank_axis_z },
                { "downshift_blip_amount",            &car_preset::downshift_blip_amount },
                { "downshift_blip_duration",          &car_preset::downshift_blip_duration },
                { "engine_displacement_l",            &car_preset::engine_displacement_l },
                { "engine_bore_mm",                   &car_preset::engine_bore_mm },
                { "engine_stroke_mm",                 &car_preset::engine_stroke_mm },
                { "engine_piston_mass",               &car_preset::engine_piston_mass },
                { "engine_rod_mass",                  &car_preset::engine_rod_mass },
                { "engine_rod_length_mm",             &car_preset::engine_rod_length_mm },
                { "engine_reciprocating_mass_scale",  &car_preset::engine_reciprocating_mass_scale },
                { "engine_block_mass",                &car_preset::engine_block_mass },
                { "engine_mount_frequency",           &car_preset::engine_mount_frequency },
                { "engine_mount_damping_ratio",       &car_preset::engine_mount_damping_ratio },
                { "engine_compression_ratio",         &car_preset::engine_compression_ratio },
                { "exhaust_primary_length_m",         &car_preset::exhaust_primary_length_m },
                { "exhaust_collector_length_m",       &car_preset::exhaust_collector_length_m },
                { "engine_bank_angle_deg",            &car_preset::engine_bank_angle_deg },
                { "exhaust_tailpipe_length_m",        &car_preset::exhaust_tailpipe_length_m },
                { "exhaust_muffler_level",            &car_preset::exhaust_muffler_level },
                { "intake_runner_length_m",           &car_preset::intake_runner_length_m },
                { "intake_valve_duration_deg",        &car_preset::intake_valve_duration_deg },
                { "engine_combustion_variation",      &car_preset::engine_combustion_variation },
                { "exhaust_header_evenness",          &car_preset::exhaust_header_evenness },
                { "exhaust_catalyst_density",         &car_preset::exhaust_catalyst_density },
                { "exhaust_overrun_fuel",             &car_preset::exhaust_overrun_fuel },
                { "supercharger_drive_ratio",         &car_preset::supercharger_drive_ratio },
                { "cooling_fan_ratio",                &car_preset::cooling_fan_ratio },
                { "transfer_ratio",                   &car_preset::transfer_ratio },
                { "final_drive",                      &car_preset::final_drive },
                { "launch_control_rpm",               &car_preset::launch_control_rpm },
                { "shift_up_rpm",                     &car_preset::shift_up_rpm },
                { "shift_down_rpm",                   &car_preset::shift_down_rpm },
                { "shift_time",                       &car_preset::shift_time },
                { "clutch_engagement_rate",           &car_preset::clutch_engagement_rate },
                { "clutch_max_torque",                &car_preset::clutch_max_torque },
                { "driveline_inertia",                &car_preset::driveline_inertia },
                { "drivetrain_efficiency",            &car_preset::drivetrain_efficiency },
                { "brake_force",                      &car_preset::brake_force },
                { "brake_bias_front",                 &car_preset::brake_bias_front },
                { "front_disc_thickness",             &car_preset::front_disc_thickness },
                { "rear_disc_thickness",              &car_preset::rear_disc_thickness },
                { "front_piston_area",                &car_preset::front_piston_area },
                { "rear_piston_area",                 &car_preset::rear_piston_area },
                { "front_disc_diameter",              &car_preset::front_disc_diameter },
                { "rear_disc_diameter",               &car_preset::rear_disc_diameter },
                { "rear_pressure_knee",               &car_preset::rear_pressure_knee },
                { "rear_pressure_slope",              &car_preset::rear_pressure_slope },
                { "reverse_power_ratio",              &car_preset::reverse_power_ratio },
                { "brake_ambient_temp",               &car_preset::brake_ambient_temp },
                { "brake_optimal_temp",               &car_preset::brake_optimal_temp },
                { "brake_fade_temp",                  &car_preset::brake_fade_temp },
                { "brake_max_temp",                   &car_preset::brake_max_temp },
                { "brake_heat_coefficient",           &car_preset::brake_heat_coefficient },
                { "brake_cooling_base",               &car_preset::brake_cooling_base },
                { "brake_cooling_airflow",            &car_preset::brake_cooling_airflow },
                { "brake_thermal_mass",               &car_preset::brake_thermal_mass },
                { "brake_emissivity",                &car_preset::brake_emissivity },
                { "brake_specific_heat",              &car_preset::brake_specific_heat },
                { "throttle_smoothing",               &car_preset::throttle_smoothing },
                { "brake_smoothing",                  &car_preset::brake_smoothing },
                { "tread_stiffness_long",             &car_preset::tread_stiffness_long },
                { "tread_stiffness_lat",              &car_preset::tread_stiffness_lat },
                { "tire_slide_friction_ratio",        &car_preset::tire_slide_friction_ratio },
                { "lat_B",                            &car_preset::lat_B },
                { "lat_C",                            &car_preset::lat_C },
                { "lat_D",                            &car_preset::lat_D },
                { "lat_E",                            &car_preset::lat_E },
                { "long_B",                           &car_preset::long_B },
                { "long_C",                           &car_preset::long_C },
                { "long_D",                           &car_preset::long_D },
                { "long_E",                           &car_preset::long_E },
                { "combined_long_B",                  &car_preset::combined_long_B },
                { "combined_long_C",                  &car_preset::combined_long_C },
                { "combined_long_E",                  &car_preset::combined_long_E },
                { "combined_lat_B",                   &car_preset::combined_lat_B },
                { "combined_lat_C",                   &car_preset::combined_lat_C },
                { "combined_lat_E",                   &car_preset::combined_lat_E },
                { "load_B_scale_min",                 &car_preset::load_B_scale_min },
                { "pneumatic_trail_max",              &car_preset::pneumatic_trail_max },
                { "pneumatic_trail_peak",             &car_preset::pneumatic_trail_peak },
                { "tire_friction",                    &car_preset::tire_friction },
                { "min_slip_speed",                   &car_preset::min_slip_speed },
                { "load_sensitivity",                 &car_preset::load_sensitivity },
                { "load_reference",                   &car_preset::load_reference },
                { "rear_grip_ratio",                  &car_preset::rear_grip_ratio },
                { "slip_angle_deadband",              &car_preset::slip_angle_deadband },
                { "camber_thrust_coeff",              &car_preset::camber_thrust_coeff },
                { "max_slip_angle",                   &car_preset::max_slip_angle },
                { "tire_pressure",                    &car_preset::tire_pressure },
                { "rear_tire_pressure",               &car_preset::rear_tire_pressure },
                { "tire_pressure_optimal",            &car_preset::tire_pressure_optimal },
                { "tire_ambient_temp",                &car_preset::tire_ambient_temp },
                { "tire_surface_heat_capacity",       &car_preset::tire_surface_heat_capacity },
                { "tire_core_heat_capacity",          &car_preset::tire_core_heat_capacity },
                { "tire_surface_core_conductance",    &car_preset::tire_surface_core_conductance },
                { "tire_heat_transfer_static",        &car_preset::tire_heat_transfer_static },
                { "tire_heat_transfer_airflow",       &car_preset::tire_heat_transfer_airflow },
                { "tire_optimal_temp",                &car_preset::tire_optimal_temp },
                { "tire_temp_range",                  &car_preset::tire_temp_range },
                { "tire_heat_from_slip",              &car_preset::tire_heat_from_slip },
                { "tire_heat_from_rolling",           &car_preset::tire_heat_from_rolling },
                { "tire_cooling_rate",                &car_preset::tire_cooling_rate },
                { "tire_cooling_airflow",             &car_preset::tire_cooling_airflow },
                { "tire_grip_temp_factor",            &car_preset::tire_grip_temp_factor },
                { "tire_min_temp",                    &car_preset::tire_min_temp },
                { "tire_max_temp",                    &car_preset::tire_max_temp },
                { "tire_relaxation_length",           &car_preset::tire_relaxation_length },
                { "tire_lateral_response_time",       &car_preset::tire_lateral_response_time },
                { "tire_wear_rate",                   &car_preset::tire_wear_rate },
                { "tire_wear_heat_mult",              &car_preset::tire_wear_heat_mult },
                { "tire_grip_wear_loss",              &car_preset::tire_grip_wear_loss },
                { "tire_core_transfer_rate",          &car_preset::tire_core_transfer_rate },
                { "tire_surface_response",            &car_preset::tire_surface_response },
                { "tire_probe_arc",                   &car_preset::tire_probe_arc },
                { "tire_tread_width_ratio",           &car_preset::tire_tread_width_ratio },
                { "tire_crown_drop",                  &car_preset::tire_crown_drop },
                { "front_spring_freq",                &car_preset::front_spring_freq },
                { "rear_spring_freq",                 &car_preset::rear_spring_freq },
                { "front_damping_ratio",              &car_preset::front_damping_ratio },
                { "rear_damping_ratio",               &car_preset::rear_damping_ratio },
                { "damping_bump_ratio",               &car_preset::damping_bump_ratio },
                { "damping_rebound_ratio",            &car_preset::damping_rebound_ratio },
                { "damping_bump_high_speed_ratio",    &car_preset::damping_bump_high_speed_ratio },
                { "damping_rebound_high_speed_ratio", &car_preset::damping_rebound_high_speed_ratio },
                { "damper_knee_velocity",             &car_preset::damper_knee_velocity },
                { "front_arb_stiffness",              &car_preset::front_arb_stiffness },
                { "rear_arb_stiffness",               &car_preset::rear_arb_stiffness },
                { "max_susp_force",                   &car_preset::max_susp_force },
                { "max_damper_velocity",              &car_preset::max_damper_velocity },
                { "bump_stop_stiffness",              &car_preset::bump_stop_stiffness },
                { "bump_stop_threshold",              &car_preset::bump_stop_threshold },
                { "bump_stop_progression",            &car_preset::bump_stop_progression },
                { "packer_threshold",                 &car_preset::packer_threshold },
                { "packer_stiffness",                 &car_preset::packer_stiffness },
                { "bushing_stiffness_radial",         &car_preset::bushing_stiffness_radial },
                { "bushing_stiffness_axial",          &car_preset::bushing_stiffness_axial },
                { "bushing_damping",                  &car_preset::bushing_damping },
                { "bushing_max_deflection",           &car_preset::bushing_max_deflection },
                { "rolling_resistance",               &car_preset::rolling_resistance },
                { "drag_coeff",                       &car_preset::drag_coeff },
                { "frontal_area",                     &car_preset::frontal_area },
                { "lift_coeff_front",                 &car_preset::lift_coeff_front },
                { "lift_coeff_rear",                  &car_preset::lift_coeff_rear },
                { "drs_rear_cl_factor",               &car_preset::drs_rear_cl_factor },
                { "side_area",                        &car_preset::side_area },
                { "ground_effect_multiplier",         &car_preset::ground_effect_multiplier },
                { "ground_effect_height_ref",         &car_preset::ground_effect_height_ref },
                { "ground_effect_height_max",         &car_preset::ground_effect_height_max },
                { "yaw_drag_multiplier",              &car_preset::yaw_drag_multiplier },
                { "yaw_side_force_coeff",             &car_preset::yaw_side_force_coeff },
                { "pitch_sensitivity",                &car_preset::pitch_sensitivity },
                { "aero_center_height",               &car_preset::aero_center_height },
                { "aero_center_front_z",              &car_preset::aero_center_front_z },
                { "aero_center_rear_z",               &car_preset::aero_center_rear_z },
                { "center_of_mass_x",                 &car_preset::center_of_mass_x },
                { "center_of_mass_y",                 &car_preset::center_of_mass_y },
                { "center_of_mass_z",                 &car_preset::center_of_mass_z },
                { "max_steer_angle",                  &car_preset::max_steer_angle },
                { "steering_rate",                    &car_preset::steering_rate },
                { "steering_shaft_stiffness",         &car_preset::steering_shaft_stiffness },
                { "steering_bar_stiffness",           &car_preset::steering_bar_stiffness },
                { "steering_bar_stop",                &car_preset::steering_bar_stop },
                { "self_align_gain",                  &car_preset::self_align_gain },
                { "steering_linearity",               &car_preset::steering_linearity },
                { "front_camber",                     &car_preset::front_camber },
                { "rear_camber",                      &car_preset::rear_camber },
                { "front_toe",                        &car_preset::front_toe },
                { "rear_toe",                         &car_preset::rear_toe },
                { "tire_vertical_stiffness",          &car_preset::tire_vertical_stiffness },
                { "tire_rim_radius",                  &car_preset::tire_rim_radius },
                { "chassis_torsional_stiffness",      &car_preset::chassis_torsional_stiffness },
                { "tire_carcass_stiffness_fraction",  &car_preset::tire_carcass_stiffness_fraction },
                { "tire_cross_scrub_loss",             &car_preset::tire_cross_scrub_loss },
                { "tire_belt_compliance_share",        &car_preset::tire_belt_compliance_share },
                { "tire_carcass_twist",               &car_preset::tire_carcass_twist },
                { "tire_camber_reduction_moment",     &car_preset::tire_camber_reduction_moment },
                { "lsd_viscous",                      &car_preset::lsd_viscous },
                { "abs_load_sensitivity",             &car_preset::abs_load_sensitivity },
                { "airborne_wheel_decay",             &car_preset::airborne_wheel_decay },
                { "hub_bearing_bore",                 &car_preset::hub_bearing_bore },
                { "hub_bearing_mu",                   &car_preset::hub_bearing_mu },
                { "hub_seal_torque",                  &car_preset::hub_seal_torque },
                { "bearing_friction",                 &car_preset::bearing_friction },
                { "handbrake_torque",                 &car_preset::handbrake_torque },
                { "torque_split_front",               &car_preset::torque_split_front },
                { "center_diff_coupling",             &car_preset::center_diff_coupling },
                { "lsd_preload",                      &car_preset::lsd_preload },
                { "lsd_lock_ratio_accel",             &car_preset::lsd_lock_ratio_accel },
                { "lsd_lock_ratio_decel",             &car_preset::lsd_lock_ratio_decel },
                { "driveshaft_stiffness",             &car_preset::driveshaft_stiffness },
                { "driveshaft_damping",               &car_preset::driveshaft_damping },
                { "input_deadzone",                   &car_preset::input_deadzone },
                { "steering_deadzone",                &car_preset::steering_deadzone },
                { "braking_speed_threshold",          &car_preset::braking_speed_threshold },
                { "linear_damping",                   &car_preset::linear_damping },
                { "angular_damping",                  &car_preset::angular_damping },
                { "abs_slip_threshold",               &car_preset::abs_slip_threshold },
                { "abs_release_rate",                 &car_preset::abs_release_rate },
                { "abs_pulse_frequency",              &car_preset::abs_pulse_frequency },
                { "tc_slip_threshold",                &car_preset::tc_slip_threshold },
                { "tc_power_reduction",               &car_preset::tc_power_reduction },
                { "tc_response_rate",                 &car_preset::tc_response_rate },
                { "boost_max_pressure",               &car_preset::boost_max_pressure },
                { "boost_spool_rate",                 &car_preset::boost_spool_rate },
                { "boost_wastegate_rpm",              &car_preset::boost_wastegate_rpm },
                { "compressor_efficiency",            &car_preset::compressor_efficiency },
                { "intercooler_effectiveness",        &car_preset::intercooler_effectiveness },
                { "boost_torque_mult",                &car_preset::boost_torque_mult },
                { "boost_min_rpm",                    &car_preset::boost_min_rpm },
                { "electric_motor_torque",            &car_preset::electric_motor_torque },
                { "electric_motor_power_kw",          &car_preset::electric_motor_power_kw },
                { "electric_motor_max_rpm",           &car_preset::electric_motor_max_rpm },
                { "electric_torque_response",         &car_preset::electric_torque_response }
            };

            static constexpr int_field int_fields[] =
            {
                { "aero_yaw_count",            &car_preset::aero_yaw_count },
                { "aero_pitch_count",          &car_preset::aero_pitch_count },
                { "aero_height_count",         &car_preset::aero_height_count },
                { "aero_speed_count",          &car_preset::aero_speed_count },
                { "engine_map_count",          &car_preset::engine_map_count },
                { "motor_efficiency_count",    &car_preset::motor_efficiency_count },
                { "engine_sound_cylinders",    &car_preset::engine_sound_cylinders },
                { "engine_sound_banks",        &car_preset::engine_sound_banks },
                { "turbo_count",               &car_preset::turbo_count },
                { "supercharger_lobes",        &car_preset::supercharger_lobes },
                { "valves_per_cylinder",       &car_preset::valves_per_cylinder },
                { "camshafts_per_bank",        &car_preset::camshafts_per_bank },
                { "cooling_fan_blades",        &car_preset::cooling_fan_blades },
                { "electric_motor_pole_pairs", &car_preset::electric_motor_pole_pairs },
                { "gear_count",                &car_preset::gear_count },
                { "tire_model_type",           &car_preset::tire_model_type },
                { "tire_probe_rows",           &car_preset::tire_probe_rows },
                { "tire_probe_columns",        &car_preset::tire_probe_columns },
                { "drivetrain_type",           &car_preset::drivetrain_type },
                { "diff_type",                 &car_preset::diff_type },
                { "engine_stage_max",          &car_preset::engine_stage_max },
                { "suspension_stage_max",      &car_preset::suspension_stage_max },
                { "tires_stage_max",           &car_preset::tires_stage_max },
                { "brakes_stage_max",          &car_preset::brakes_stage_max },
                { "aero_stage_max",            &car_preset::aero_stage_max },
                { "weight_stage_max",          &car_preset::weight_stage_max },
                { "exhaust_stage_max",         &car_preset::exhaust_stage_max },
                { "intake_stage_max",          &car_preset::intake_stage_max },
                { "turbo_stage_max",           &car_preset::turbo_stage_max }
            };

            static constexpr bool_field bool_fields[] =
            {
                { "yaw_control_enabled",        &car_preset::yaw_control_enabled },
                { "inertia_is_assembled",       &car_preset::inertia_is_assembled },
                { "engine_torque_is_net",       &car_preset::engine_torque_is_net },
                { "engine_rotary",              &car_preset::engine_rotary },
                { "turbo_bypass_valve",         &car_preset::turbo_bypass_valve },
                { "solid_lifters",              &car_preset::solid_lifters },
                { "individual_throttle_bodies", &car_preset::individual_throttle_bodies },
                { "air_cooled",                 &car_preset::air_cooled },
                { "catalytic_converter",        &car_preset::catalytic_converter },
                { "particulate_filter",         &car_preset::particulate_filter },
                { "exhaust_valve",              &car_preset::exhaust_valve },
                { "manual_transmission",        &car_preset::manual_transmission },
                { "drs_enabled",                &car_preset::drs_enabled },
                { "ground_effect_enabled",      &car_preset::ground_effect_enabled },
                { "yaw_aero_enabled",           &car_preset::yaw_aero_enabled },
                { "pitch_aero_enabled",         &car_preset::pitch_aero_enabled },
                { "abs_enabled",                &car_preset::abs_enabled },
                { "tc_enabled",                 &car_preset::tc_enabled },
                { "center_release_on_handbrake", &car_preset::center_release_on_handbrake },
                { "part_time_4wd",               &car_preset::part_time_4wd },
                { "rear_spool",                  &car_preset::rear_spool },
                { "tc_use_tire_peak",           &car_preset::tc_use_tire_peak },
                { "turbo_enabled",              &car_preset::turbo_enabled },
                { "electric_enabled",           &car_preset::electric_enabled }
            };

            static constexpr curve16_field curve16_fields[] =
            {
                { "aero_yaw_x",             &car_preset::aero_yaw_x },
                { "aero_yaw_scale",         &car_preset::aero_yaw_scale },
                { "aero_drag_scale",        &car_preset::aero_drag_scale },
                { "aero_pitch_x",           &car_preset::aero_pitch_x },
                { "aero_front_scale",       &car_preset::aero_front_scale },
                { "aero_rear_scale",        &car_preset::aero_rear_scale },
                { "aero_height_x",          &car_preset::aero_height_x },
                { "aero_height_scale",      &car_preset::aero_height_scale },
                { "aero_speed_x",           &car_preset::aero_speed_x },
                { "aero_speed_scale",       &car_preset::aero_speed_scale },
                { "engine_map_rpm",         &car_preset::engine_map_rpm },
                { "engine_map_torque",      &car_preset::engine_map_torque },
                { "motor_efficiency_rpm",   &car_preset::motor_efficiency_rpm },
                { "motor_efficiency_value", &car_preset::motor_efficiency_value }
            };

            static constexpr gear_array_field gear_fields[] =
            {
                { "gear_final_drives",   &car_preset::gear_final_drives },
                { "gear_ratios",         &car_preset::gear_ratios },
                { "upshift_speed_base",  &car_preset::upshift_speed_base },
                { "upshift_speed_sport", &car_preset::upshift_speed_sport },
                { "downshift_speeds",    &car_preset::downshift_speeds }
            };

            static constexpr engine_array_field engine_fields[] =
            {
                { "engine_firing_intervals_deg", &car_preset::engine_firing_intervals_deg },
                { "engine_firing_order",         &car_preset::engine_firing_order },
                { "engine_cylinder_bank",        &car_preset::engine_cylinder_bank }
            };

            for (const float_field& field : float_fields)
            {
                read_float(node, field.name, preset.*(field.member));
            }
            for (const int_field& field : int_fields)
            {
                read_int(node, field.name, preset.*(field.member));
            }
            for (const bool_field& field : bool_fields)
            {
                read_bool(node, field.name, preset.*(field.member));
            }
            for (const curve16_field& field : curve16_fields)
            {
                read_float_array(node, field.name, preset.*(field.member), 16);
            }
            for (const gear_array_field& field : gear_fields)
            {
                read_float_array(node, field.name, preset.*(field.member), max_gears);
            }
            for (const engine_array_field& field : engine_fields)
            {
                read_float_array(node, field.name, preset.*(field.member), max_engine_cylinders);
            }

            if (node.attribute("calibration_id"))
            {
                snprintf(preset.calibration_id, sizeof(preset.calibration_id), "%s", node.attribute("calibration_id").as_string());
                for (char& c : preset.calibration_id)
                {
                    if (c && !isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-' && c != '.')
                    {
                        c = '_';
                    }
                }
            }

            read_choice(node, "forced_induction", { "turbo", "roots", "twin_screw", "centrifugal" }, preset.forced_induction);
            read_choice(node, "cam_drive", { "chain", "belt", "gear" }, preset.cam_drive);
            read_choice(node, "fuel_injection", { "port", "direct", "port_direct", "mechanical" }, preset.fuel_injection);
            read_choice(node, "exhaust_crossover", { "none", "h_pipe", "x_pipe", "merged" }, preset.exhaust_crossover);
            read_choice(node, "gearbox_type", { "manual", "dual_clutch", "automatic", "straight_cut" }, preset.gearbox_type);
        }
    }

    namespace
    {
        // a v engine without an explicit bank angle gets the common one for its cylinder count
        void derive_engine_layout(car_preset& preset)
        {
            if (preset.engine_bank_angle_deg <= 0.0f && preset.engine_sound_banks >= 2)
            {
                switch (preset.engine_sound_cylinders)
                {
                    case 6:
                    case 12: preset.engine_bank_angle_deg = 60.0f; break;
                    case 10: preset.engine_bank_angle_deg = 72.0f; break;
                    default: preset.engine_bank_angle_deg = 90.0f; break;
                }
            }
        }

        string normalize_path(const string& path)
        {
            string result = path;
            replace(result.begin(), result.end(), '\\', '/');
            return result;
        }

        void split_csv(const string& value, vector<string>& out)
        {
            stringstream stream(value);
            string token;
            while (getline(stream, token, ','))
            {
                const size_t first = token.find_first_not_of(' ');
                if (first == string::npos)
                {
                    continue;
                }
                const size_t last = token.find_last_not_of(' ');
                out.push_back(token.substr(first, last - first + 1));
            }
        }
    }

    const car_definition* load_car_file(const string& file_path, bool reload)
    {
        lock_guard<mutex> lock(load_mutex);

        const string path = normalize_path(file_path);

        // cached by path, newest first so a reloaded file wins over the definition it replaced
        for (auto it = definitions.rbegin(); !reload && it != definitions.rend(); ++it)
        {
            if (it->file_path == path)
            {
                return &*it;
            }
        }

        if (!spartan::FileSystem::Exists(path))
        {
            SP_LOG_WARNING("car file not found: %s", path.c_str());
            return nullptr;
        }

        pugi::xml_document doc;
        pugi::xml_parse_result result = doc.load_file(path.c_str());
        if (!result)
        {
            SP_LOG_ERROR("failed to parse car file: %s, %s", path.c_str(), result.description());
            return nullptr;
        }

        pugi::xml_node root = doc.child("car");
        if (!root)
        {
            SP_LOG_ERROR("car file missing car root node: %s", path.c_str());
            return nullptr;
        }

        car_definition definition;
        definition.file_path = path;
        definition.name      = root.attribute("name").as_string("unnamed car");

        const pugi::xml_node market = root.child("market");
        definition.market.year  = market.attribute("year").as_int();
        definition.market.price = std::max(market.attribute("price").as_float(), 0.0f);
        definition.market.shop  = market.attribute("shop").as_string();
        definition.market.note  = market.attribute("note").as_string();

        if (pugi::xml_node body = root.child("body"))
        {
            definition.body_model     = body.attribute("model").as_string("");
            definition.body_scale     = body.attribute("scale").as_float(1.0f);
            definition.body_forward_z = body.attribute("forward_z").as_float(1.0f);
            split_csv(body.attribute("hide_parts").as_string(""), definition.body_hide_parts);
            definition.body_fit_axle = std::string(body.attribute("fit").as_string("")) == "axle";
            definition.body_yaw      = body.attribute("yaw").as_float(0.0f);

            auto read_vector = [](pugi::xml_node node, const char* prefix, float* out)
            {
                const char* suffixes[3] = { "_x", "_y", "_z" };
                for (int i = 0; i < 3; i++)
                {
                    out[i] = node.attribute((std::string(prefix) + suffixes[i]).c_str()).as_float(out[i]);
                }
            };

            if (pugi::xml_node cockpit = body.child("cockpit"))
            {
                definition.has_cockpit_eye = true;
                read_vector(cockpit, "eye", definition.cockpit_eye);
            }

            for (pugi::xml_node node : body.children("wiper"))
            {
                windshield_wiper& wiper = definition.wipers.emplace_back();
                wiper.glass = node.attribute("glass").as_string();
                wiper.arm   = node.attribute("arm").as_string();
                wiper.inner = node.attribute("inner").as_string();
                wiper.outer = node.attribute("outer").as_string();
                read_vector(node, "inner", wiper.inner_offset);
                read_vector(node, "outer", wiper.outer_offset);
            }

            if (pugi::xml_node steering_wheel = body.child("steering_wheel"))
            {
                definition.steering_wheel_part = steering_wheel.attribute("part").as_string("");
                definition.steering_wheel_lock = steering_wheel.attribute("lock").as_float(0.0f);
                read_vector(steering_wheel, "axis", definition.steering_wheel_axis);
            }

            for (pugi::xml_node opening_node : body.children("opening"))
            {
                body_opening opening;
                opening.name  = opening_node.attribute("name").as_string("");
                opening.part  = opening_node.attribute("part").as_string("");
                opening.angle = opening_node.attribute("angle").as_float(0.0f);
                read_vector(opening_node, "axis", opening.axis);
                if (!opening.part.empty())
                {
                    if (opening.name.empty())
                    {
                        opening.name = opening.part;
                    }
                    definition.body_openings.push_back(opening);
                }
            }

            const pugi::xml_node driver = body.child("driver");
            definition.rim_radius = driver.attribute("rim_radius").as_float();
            definition.rim_tube   = driver.attribute("rim_tube").as_float();
            definition.rim_offset = driver.attribute("rim_offset").as_float();
            definition.grip_angle_deg = std::clamp(driver.attribute("grip_angle_deg").as_float(definition.grip_angle_deg), 0.0f, 40.0f);
            for (pugi::xml_node anchor_node : driver.children("anchor"))
            {
                driver_anchor anchor;
                anchor.name = anchor_node.attribute("name").as_string("");
                anchor.part = anchor_node.attribute("part").as_string("");
                read_vector(anchor_node, "position", anchor.position);
                read_vector(anchor_node, "forward", anchor.forward);
                read_vector(anchor_node, "up", anchor.up);
                if (!anchor.name.empty())
                {
                    definition.driver_anchors.push_back(anchor);
                }
            }

            for (pugi::xml_node script_node : body.children("script"))
            {
                const std::string file = script_node.attribute("file").as_string("");
                if (!file.empty())
                {
                    definition.body_scripts.push_back(file);
                }
            }

            if (pugi::xml_node susp_node = body.child("suspension_visuals"))
            {
                auto parse_corner = [](const std::string& text) -> int
                {
                    if (text == "fr" || text == "1") return 1;
                    if (text == "rl" || text == "2") return 2;
                    if (text == "rr" || text == "3") return 3;
                    return 0;
                };
                auto parse_role = [](const std::string& text, suspension_visual_role& out) -> bool
                {
                    if (text == "member")               { out = suspension_visual_role::member;               return true; }
                    if (text == "upright")              { out = suspension_visual_role::upright;              return true; }
                    if (text == "coilover_tube")        { out = suspension_visual_role::coilover_tube;        return true; }
                    if (text == "coilover_rod")         { out = suspension_visual_role::coilover_rod;         return true; }
                    if (text == "coilover_spring")      { out = suspension_visual_role::coilover_spring;      return true; }
                    if (text == "halfshaft")            { out = suspension_visual_role::halfshaft;            return true; }
                    if (text == "rack")                 { out = suspension_visual_role::rack;                 return true; }
                    if (text == "front_arb_left")       { out = suspension_visual_role::front_arb_left;       return true; }
                    if (text == "front_arb_right")      { out = suspension_visual_role::front_arb_right;      return true; }
                    if (text == "front_arb_drop_left")  { out = suspension_visual_role::front_arb_drop_left;  return true; }
                    if (text == "front_arb_drop_right") { out = suspension_visual_role::front_arb_drop_right; return true; }
                    if (text == "rear_arb_left")        { out = suspension_visual_role::rear_arb_left;        return true; }
                    if (text == "rear_arb_right")       { out = suspension_visual_role::rear_arb_right;       return true; }
                    if (text == "rear_arb_drop_left")   { out = suspension_visual_role::rear_arb_drop_left;   return true; }
                    if (text == "rear_arb_drop_right")  { out = suspension_visual_role::rear_arb_drop_right;  return true; }
                    return false;
                };
                for (pugi::xml_node part_node : susp_node.children("part"))
                {
                    suspension_visual_binding binding;
                    binding.part = part_node.attribute("name").as_string("");
                    if (binding.part.empty())
                    {
                        binding.part = part_node.attribute("part").as_string("");
                    }
                    const std::string role_text = part_node.attribute("role").as_string("");
                    if (binding.part.empty() || !parse_role(role_text, binding.role))
                    {
                        continue;
                    }
                    binding.corner = parse_corner(part_node.attribute("corner").as_string("fl"));
                    binding.index  = part_node.attribute("index").as_int(0);
                    definition.suspension_visuals.push_back(binding);
                }
            }
        }

        if (definition.body_model.empty())
        {
            // Standalone vehicle tools also load this catalogue without an active World.
            const string placeholder = (filesystem::path(path).parent_path().parent_path() / "ferrari_laferrari/scene.gltf").generic_string();
            definition.body_model          = spartan::FileSystem::Exists(placeholder) ? placeholder : "models/cars/ferrari_laferrari/scene.gltf";
            definition.body_is_placeholder = true;
            definition.body_scale          = 2.0f;
            definition.body_forward_z      = -1.0f;
            definition.body_hide_parts     = { "tire 1", "tire 2", "tire 3", "tire 4", "brakerear" };
        }

        if (pugi::xml_node wheels = root.child("wheels"))
        {
            definition.wheel_model     = wheels.attribute("model").as_string("");
            definition.wheel_albedo    = wheels.attribute("albedo").as_string("");
            definition.wheel_metalness = wheels.attribute("metalness").as_string("");
            definition.wheel_normal    = wheels.attribute("normal").as_string("");
            definition.wheel_roughness = wheels.attribute("roughness").as_string("");
            load_preset(wheels, definition.performance);
        }

        // thematic sections are free form and later attributes override earlier ones
        for (pugi::xml_node section : root.children())
        {
            const string section_name = section.name();
            if (section_name == "body" || section_name == "wheels" || section_name == "market")
            {
                continue;
            }
            load_preset(section, definition.performance);
        }

        load_suspension_geometry(root.child("front_suspension"), definition.performance.front_geometry);
        load_suspension_geometry(root.child("rear_suspension"), definition.performance.rear_geometry);
        load_assists(root.child("assists"), definition.performance.assists);
        // A project may specify the same initial driving aids for the entire
        // catalogue. Keep the vehicle's valve rates, slip calibration and
        // other hardware parameters, and leave standalone presets usable.
        const auto profile_path = filesystem::path(path).parent_path().parent_path() / "assists.xml";
        pugi::xml_document profile;
        const auto result_profile = profile.load_file(profile_path.c_str());
        if (result_profile.status != pugi::status_file_not_found)
        {
            const auto node = profile.child("assists");
            if (!result_profile || !node)
            {
                SP_LOG_ERROR("invalid driving aid profile %s, expected an assists element", profile_path.string().c_str());
                return nullptr;
            }
            auto& preset = definition.performance;
            read_bool(node, "abs_enabled", preset.abs_enabled);
            read_bool(node, "tc_enabled", preset.tc_enabled);
            read_bool(node, "yaw_control_enabled", preset.yaw_control_enabled);
            load_assists(node, preset.assists);
        }
        load_validation_targets(root.child("validation"), definition.performance.validation);
        load_vehicle_packaging(root, path, definition.performance);
        derive_engine_layout(definition.performance);

        // Resolve a measured road height once, after reading both axles and tires.
        // The local point then moves with the body through tuning and pressure changes.
        if (const auto height = root.child("chassis").attribute("center_of_mass_height"))
        {
            auto& preset = definition.performance;
            const float meters = height.as_float(-1.0f);
            if (!(meters > 0.0f && meters <= preset.height))
            {
                SP_LOG_ERROR("invalid center_of_mass_height for %s", definition.name.c_str());
                return nullptr;
            }
            preset.center_of_mass_y = nominal_ride_pose(preset).local_height(meters, preset.center_of_mass_z);
        }
        if (!validate_preset(definition.performance, definition.name))
        {
            return nullptr;
        }

        auto& brakes = definition.performance;
        if (brakes.front_piston_area > 0 && brakes.rear_piston_area > 0)
        {
            // Equal line pressure upstream of the rear valve. With the same
            // pad compound and relative sweep radius, force at the road is
            // proportional to piston area times disc diameter / tire radius.
            // Retain the calibrated total pedal force and allow setup overrides.
            const float front = brakes.front_piston_area * brakes.front_disc_diameter / brakes.front_wheel_radius;
            const float rear  = brakes.rear_piston_area  * brakes.rear_disc_diameter  / brakes.rear_wheel_radius;
            brakes.brake_bias_front = front / (front + rear);
        }
        definitions.push_back(std::move(definition));
        car_definition& stored = definitions.back();

        // register for the hud preset selector
        stored.performance.name = stored.name.c_str();
        if (root.attribute("traffic_only").as_bool(false))
            return &stored;

        auto registered = find_if(preset_registry.begin(), preset_registry.end(), [&path](const preset_entry& entry)
        {
            return entry.definition && entry.definition->file_path == path;
        });
        if (registered != preset_registry.end())
        {
            *registered = { stored.name.c_str(), &stored.performance, &stored };
        }
        else
        {
            preset_registry.push_back({ stored.name.c_str(), &stored.performance, &stored });
        }

        SP_LOG_INFO("loaded car: %s (%s)", stored.name.c_str(), path.c_str());
        return &stored;
    }

    void load_car_directory(const string& directory)
    {
        string path = normalize_path(directory);
        while (!path.empty() && path.back() == '/')
        {
            path.pop_back();
        }

        if (!spartan::FileSystem::IsDirectory(path))
        {
            return;
        }

        // every car owns a folder named after it (cars/<name>/<name>.car), so the catalogue is the folder holding the car folders
        if (spartan::FileSystem::Exists(path + "/" + spartan::FileSystem::GetFileNameFromFilePath(path) + ".car"))
        {
            path = normalize_path(spartan::FileSystem::GetParentDirectory(path));
        }

        lock_guard<mutex> lock(directory_mutex);
        if (loaded_directories.find(path) != loaded_directories.end())
        {
            return;
        }

        auto load_car_files = [](const string& folder)
        {
            for (const string& file : spartan::FileSystem::GetFilesInDirectory(folder))
            {
                if (spartan::FileSystem::GetExtensionFromFilePath(file) == ".car")
                {
                    load_car_file(file);
                }
            }
        };

        load_car_files(path);
        for (const string& folder : spartan::FileSystem::GetDirectoriesInDirectory(path))
        {
            load_car_files(folder);
        }
        loaded_directories.insert(path);
    }
}
