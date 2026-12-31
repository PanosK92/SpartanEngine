/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============================
#pragma once
#include <cstring>
#include <deque>
#include <string>
#include <vector>
//==========================================

// static per-car preset data: engine/gearbox/chassis/tires/suspension/aero tuning tables.
// this file is pure data; it has no dependency on the simulation state in car_simulation.h.

namespace car
{
    static constexpr int max_gears = 11;
    static constexpr int max_engine_cylinders = 16;

    // the tread is sampled as rows across the width and columns along the contact arc, a single
    // point cannot tell a crowned tire from a flat one nor a kerb edge from level ground
    static constexpr int max_tire_probe_rows    = 8;
    static constexpr int max_tire_probe_columns = 5;

    enum class tire_model : int
    {
        pacejka, // empirical curve fit, shape comes from the b c d e coefficients
        brush    // physical, shape comes from tread stiffness patch length and mu
    };

    enum class suspension_mechanism : int
    {
        double_wishbone,
        macpherson,
        multi_link
    };

    struct suspension_geometry
    {
        suspension_mechanism mechanism = suspension_mechanism::double_wishbone;
        // the upper arm must be shorter than the lower one, equal arms swing the upright through a
        // parallelogram and the wheel simply leans with the body instead of gaining camber in bump
        float chassis_inset             = 0.32f;  // lower arm inner pivot, fraction of half track
        float upper_chassis_inset       = 0.50f;  // upper arm inner pivot, fraction of half track
        float lower_upright_inset       = 0.055f; // lower ball joint, metres inboard of the wheel plane
        float upper_upright_inset       = 0.125f; // upper ball joint, metres inboard of the wheel plane
        float upper_inner_y             = 0.18f;
        float lower_inner_y             = -0.16f;
        float upper_upright_y           = 0.18f;
        float lower_upright_y           = -0.18f;
        float arm_span                   = 0.20f;
        float strut_top_y                = 0.42f;
        float strut_top_inset            = 0.32f;
        float tie_rod_y                  = 0.02f;
        float tie_rod_z                  = -0.14f;
        float link_spread_y              = 0.16f;
        float link_spread_z              = 0.22f;
        // Optional wheel-centred hardpoints in metres at design ride height.
        // Author the left corner (X left, Y up, Z forward); right mirrors X.
        // Four inboard/outboard pairs, then toe inner/outer and shock top/bottom.
        bool explicit_hardpoints = false;
        float hardpoints[12][3] = {};
    };

    struct assist_settings
    {
        float steering_speed_reduction = 0.45f;
        float steering_speed_reference = 50.0f;
        float abs_level = 1.0f;
        float traction_control_level = 1.0f;
        float stability_level = 1.0f;
    };

    struct validation_targets
    {
        float settle_speed_max = 0.05f;
        float zero_to_100_min = 2.0f;
        float zero_to_100_max = 12.0f;
        float braking_distance_min = 25.0f;
        float braking_distance_max = 55.0f;
        float skidpad_g_min = 0.70f;
        float skidpad_g_max = 1.50f;
    };

    // Packaging in chassis actor coordinates, metres, X right/Y up/Z forward.
    // The block and its mounts use the engine position as the crank centre.
    // Size is local XYZ and axis is local +Z (gearbox input-to-output, motor shaft).
    struct component_packaging
    {
        float position[3] = {};
        float size[3] = {0.3f, 0.3f, 0.3f};
        float axis[3] = {0, 0, 1};
    };

    struct vehicle_packaging
    {
        bool authored = false;
        bool estimated = true;
        float engine_output_side = 1;
        component_packaging engine, gearbox, motor, battery, inverter, controller;
        component_packaging boost[4];
    };

    struct car_preset
    {
        car_preset()
        {
            memset(this, 0, sizeof(car_preset));
            transfer_ratio = 1.0f;
            packaging = vehicle_packaging();
            front_geometry       = suspension_geometry();
            rear_geometry        = suspension_geometry();
            upright_mass         = 14.0f;
            suspension_link_mass = 2.5f;
            steering_rack_mass   = 4.0f;
            // Kuranowski et al., bench-measured column and torsion bar.
            steering_shaft_stiffness = 1.0f / (1.0f / 9800.0f + 1.0f / 2400.0f);
            steering_bar_stiffness = 91.0f;
            steering_bar_stop = 0.061086524f; // 3.5 degrees
            arb_mass             = 6.0f;
            coilover_mass        = 4.0f;
            halfshaft_mass       = 3.5f;
            driveshaft_mass      = 8.0f;
            differential_mass    = 16.0f;
            front_bump_scale = rear_bump_scale = 1.0f;
            front_rebound_scale = rear_rebound_scale = 1.0f;
            damping_bump_high_speed_ratio = 0.4f;
            damping_rebound_high_speed_ratio = 0.7f;
            damper_knee_velocity = 0.25f;
            bump_stop_progression = 3.0f;
            packer_threshold = 1.05f;
            packer_stiffness = 600000.0f;
            clutch_max_torque = 700.0f;
            driveline_inertia = 0.08f;
            driveshaft_stiffness = 5000.0f;
            driveshaft_damping = 60.0f;
            engine_crank_axis_x = 1.0f;
            engine_sound_cylinders = 4;
            engine_sound_banks = 1;
            engine_displacement_l = 2.0f;
            engine_bore_mm = 86.0f;
            engine_stroke_mm = 86.0f;
            engine_reciprocating_mass_scale = 1.0f;
            engine_compression_ratio = 10.0f;
            exhaust_primary_length_m = 0.45f;
            exhaust_collector_length_m = 2.0f;
            exhaust_tailpipe_length_m = 0.6f;
            exhaust_muffler_level = 1.0f;
            intake_valve_duration_deg = 220.0f;
            engine_combustion_variation = 0.025f;
            exhaust_header_evenness = 0.1f;
            exhaust_catalyst_density = 1.0f;
            turbo_bypass_valve = true;
            turbo_count = 1;
            supercharger_drive_ratio = 2.0f;
            supercharger_lobes = 3;
            valves_per_cylinder = 4;
            camshafts_per_bank = 2;
            cooling_fan_ratio = 1.6f;
            cooling_fan_blades = 11;
            catalytic_converter = true;
            electric_motor_pole_pairs = 4;
            for (int i = 0; i < max_engine_cylinders; i++)
            {
                engine_firing_order[i] = static_cast<float>(i);
                engine_cylinder_bank[i] = static_cast<float>(i & 1);
            }
            combined_long_B = 7.0f;
            combined_long_C = 1.0f;
            combined_lat_B = 6.0f;
            combined_lat_C = 1.0f;
            tire_model_type = static_cast<int>(tire_model::brush);
            // a 200 mm tread at 4 kN on a 320 mm wheel gives about 500 N per degree on a 250 kN/m carcass,
            // car files tune these per tire, see the cornering stiffness check in car_presets.cpp
            tread_stiffness_long = 2.0e7f;
            tread_stiffness_lat = 1.4e7f;
            tire_slide_friction_ratio = 0.85f;
            tire_probe_rows = 5;
            tire_probe_columns = 3;
            tire_probe_arc = 0.32f;
            tire_crown_drop = 0.004f;
            tire_tread_width_ratio = 0.74f; // measured 151-153 mm on a 205 mm section at 4.8 kN
            tire_surface_heat_capacity = 0.0f;
            tire_core_heat_capacity = 12000.0f;
            tire_surface_core_conductance = 60.0f;
            tire_heat_transfer_static = 8.0f;
            tire_heat_transfer_airflow = 2.0f;
            brake_specific_heat = 500.0f;
            brake_emissivity = 0.55f;
            tire_pressure_reference_temp = 20.0f;
            tire_lateral_response_time = 0.021f; // speed coefficient in seconds, Sensors 22 (2022), 6380, table 2
            tire_carcass_stiffness_fraction = 0.35f;
            chassis_torsional_stiffness = 12000.0f;
            tire_carcass_twist = 0.2f;
            tire_camber_reduction_moment = 0.43f; // passenger tire moment estimate, Machines 10 (2022) 921
            tire_cross_scrub_loss = 0.16f; // KIT 205/55 R17 combined slip, 4 kN
            tire_belt_compliance_share = 0.265f; // KIT 205/55 R17 dry lateral sweeps, see car_validation
            center_diff_coupling = 600.0f;
            hub_bearing_bore = 0.04f;
            hub_bearing_mu = 0.0016f;
            hub_seal_torque = 0.2f;
            tire_damage_energy = 2000000.0f;
            tire_damage_temp = 180.0f;
            tire_hydroplaning_speed = 28.0f;
            underfloor_y = -0.45f;
            battery_capacity_kwh = 1.5f;
            battery_initial_soc = 0.8f;
            motor_efficiency = 0.94f;
            battery_efficiency = 0.97f;
            battery_heat_capacity = 45000.0f;
            battery_cooling = 40.0f;
            battery_derate_temp = 55.0f;
            battery_cutoff_temp = 75.0f;
            engine_stall_rpm = 400.0f;
            starter_torque = 100.0f;
            yaw_control_gain = 6.0f;
            bushing_stiffness_radial = 1.2e7f;
            bushing_stiffness_axial = 3.0e6f;
            bushing_damping = 8000.0f;
            bushing_max_deflection = 0.0015f;
            assists              = assist_settings();
            validation           = validation_targets();
        }

        const char* name;
        vehicle_packaging packaging;

        // chassis dimensions set physical footprint static weight distribution and inertia
        float mass;                  // kg, curb weight with fluids
        float length;                // m, overall vehicle length
        float width;                 // m, overall vehicle width (no mirrors)
        float height;                // m, overall vehicle height
        float wheelbase;             // m, axle to axle distance
        float track_front;           // m, distance between front wheel centers
        float track_rear;            // m, distance between rear wheel centers
        float suspension_height;     // m, ride height of chassis bottom above wheel center
        float ride_offset_front, ride_offset_rear; // m, positive raises the body above the axle
        float suspension_travel;     // m, available compression travel per wheel
        float front_wheel_radius;
        float rear_wheel_radius;
        float front_wheel_width;
        float rear_wheel_width;
        float wheel_mass;
        suspension_geometry front_geometry;
        suspension_geometry rear_geometry;
        float upright_mass;
        float suspension_link_mass;
        float steering_rack_mass;
        float arb_mass;
        float coilover_mass;
        float halfshaft_mass;
        float driveshaft_mass;
        float differential_mass;
        // kg m2, zero estimates whole-vehicle inertia from mass and outer dimensions
        float inertia_xx;
        float inertia_yy;
        float inertia_zz;
        // Tensor entries about the specified COM, actor axes X right/Y up/Z forward.
        // False preserves legacy sprung-chassis semantics. True subtracts all
        // mechanism tensors and parallel-axis terms from the assembled target.
        bool inertia_is_assembled;
        float inertia_xy, inertia_xz, inertia_yz;
        char calibration_id[64];
        // Piecewise-linear measured-data interfaces. Empty maps use legacy
        // analytic coefficients; endpoints clamp, never extrapolate.
        float engine_map_rpm[16], engine_map_torque[16];
        int engine_map_count;
        float aero_speed_x[16], aero_speed_scale[16]; int aero_speed_count;
        float aero_height_x[16], aero_height_scale[16]; int aero_height_count;
        float aero_pitch_x[16], aero_front_scale[16], aero_rear_scale[16]; int aero_pitch_count;
        float aero_yaw_x[16], aero_yaw_scale[16], aero_drag_scale[16]; int aero_yaw_count;
        float underfloor_y;
        float tire_pressure_reference_temp, tire_damage_energy, tire_damage_temp, tire_hydroplaning_speed;
        float battery_capacity_kwh, battery_initial_soc, motor_efficiency, battery_efficiency;
        float battery_heat_capacity, battery_cooling, battery_derate_temp, battery_cutoff_temp, regen_power_kw;
        float engine_stall_rpm, starter_torque;
        float motor_efficiency_rpm[16], motor_efficiency_value[16]; int motor_efficiency_count;
        bool yaw_control_enabled;
        float yaw_control_gain;
        assist_settings assists;
        validation_targets validation;

        // engine
        float engine_idle_rpm;
        float engine_redline_rpm;
        float engine_max_rpm;
        float engine_peak_torque;
        // Net crankshaft curve at steady full-load boost, versus legacy gross combustion torque.
        bool engine_torque_is_net;
        bool engine_rotary; // equivalent firing data does not imply reciprocating pistons
        float engine_peak_torque_rpm;
        float engine_inertia;
        float engine_friction;
        float engine_rpm_smoothing;
        float engine_crank_axis_x;
        float engine_crank_axis_y;
        float engine_crank_axis_z;
        float downshift_blip_amount;
        float downshift_blip_duration;
        int   engine_sound_cylinders;
        int   engine_sound_banks;
        float engine_displacement_l;
        float engine_bore_mm;
        float engine_stroke_mm;
        // Zero selects an estimate from the engine geometry. Masses in kg,
        // per piston/rod and for the complete engine including moving parts.
        float engine_piston_mass;
        float engine_rod_mass;
        float engine_rod_length_mm;
        float engine_reciprocating_mass_scale;
        float engine_block_mass;
        float engine_mount_frequency; // vertical, Hz
        float engine_mount_damping_ratio;
        float engine_compression_ratio;
        float exhaust_primary_length_m;
        float exhaust_collector_length_m;
        // zero means derive from banks and cylinder count, 90 for a v8, 60 for a v12, 180 for a flat
        float engine_bank_angle_deg;
        float exhaust_tailpipe_length_m;
        // one is a quiet stock muffler, zero is a straight pipe
        float exhaust_muffler_level;
        float intake_runner_length_m; // m, zero derives from stroke
        float intake_valve_duration_deg; // crank degrees
        float engine_combustion_variation; // fractional cycle pressure variation
        float exhaust_header_evenness;     // one is an equal length header, zero a manifold with no care taken
        float exhaust_catalyst_density;    // one is the factory core, zero no cells at all
        float exhaust_overrun_fuel;        // burnt in the exhaust on a closed throttle, zero stock, one anti-lag
        bool turbo_bypass_valve; // false permits compressor surge on lift
        float engine_firing_intervals_deg[max_engine_cylinders]; // zero means even firing; otherwise sum to 720
        float engine_firing_order[max_engine_cylinders];
        float engine_cylinder_bank[max_engine_cylinders];
        // the hardware around the cylinders that the engine sound voices, enums follow engine_sound in car_engine_sound_synthesis.h
        int   forced_induction;          // 0 turbo, 1 roots, 2 twin_screw, 3 centrifugal, only read with turbo_enabled
        int   turbo_count;
        float supercharger_drive_ratio;  // rotor or impeller turns per crank turn
        int   supercharger_lobes;        // per rotor
        int   valves_per_cylinder;
        int   camshafts_per_bank;        // 0 pushrod, 1 sohc, 2 dohc
        bool  solid_lifters;             // mechanical lash adjustment
        int   cam_drive;                 // 0 chain, 1 belt, 2 gear
        int   fuel_injection;            // 0 port, 1 direct, 2 port_direct, 3 mechanical
        bool  individual_throttle_bodies;
        bool  air_cooled;
        float cooling_fan_ratio;         // fan turns per crank turn, air cooled only
        int   cooling_fan_blades;
        bool  catalytic_converter;
        bool  particulate_filter;
        int   exhaust_crossover;         // 0 none, 1 h_pipe, 2 x_pipe, 3 merged
        bool  exhaust_valve;             // active muffler bypass flap
        int   gearbox_type;              // 0 manual, 1 dual_clutch, 2 automatic, 3 straight_cut
        int   electric_motor_pole_pairs;

        // gear indices are zero reverse one neutral and two onward forward
        float gear_ratios[max_gears];
        int   gear_count;
        float final_drive;
        float transfer_ratio;                     // common stage in the combustion path
        float gear_final_drives[max_gears];       // output pinion per gear, zero inherits final_drive

        float pinion_ratio(int gear) const
        {
            return gear_final_drives[gear] > 0 ? gear_final_drives[gear] : final_drive;
        }

        float output_ratio(int gear) const { return transfer_ratio * pinion_ratio(gear); }
        float overall_ratio(int gear) const { return gear_ratios[gear] * output_ratio(gear); }

        float launch_control_rpm; // zero disables the staged launch governor
        float shift_up_rpm;
        float shift_down_rpm;
        float shift_time;
        float clutch_engagement_rate;
        float clutch_max_torque;
        float driveline_inertia;
        float drivetrain_efficiency;
        bool  manual_transmission; // gearbox specification; does not disable player auto-shift assistance

        // shift speed thresholds (indexed by gear, km/h)
        float upshift_speed_base[max_gears];
        float upshift_speed_sport[max_gears];
        float downshift_speeds[max_gears];

        // brakes
        float brake_force;
        float brake_bias_front;
        float front_disc_diameter; // m
        float rear_disc_diameter;
        float front_disc_thickness; // m, zero uses the mesh fallback
        float rear_disc_thickness;
        float front_piston_area; // total hydraulic piston area on one pad side, m²
        float rear_piston_area;

        static constexpr float disc_inner_fraction = 0.38f; // shared annular face geometry
        float disc_radius(bool front, float tire_radius) const
        {
            const float diameter = front ? front_disc_diameter : rear_disc_diameter;
            return diameter > 0 ? 0.5f * diameter : tire_radius * (front ? 0.51f : 0.47f);
        }

        // Optional proportioning valve. Pressure is normalized to full pedal.
        float rear_pressure_knee;
        float rear_pressure_slope;

        float rear_brake_pressure(float pedal) const
        {
            if (rear_pressure_knee <= 0 || pedal <= rear_pressure_knee) return pedal;
            return rear_pressure_knee + (pedal - rear_pressure_knee) * rear_pressure_slope;
        }
        float reverse_power_ratio;
        float brake_ambient_temp;
        float brake_optimal_temp;
        float brake_fade_temp;
        float brake_max_temp;
        float brake_heat_coefficient; // legacy XML compatibility; use mass * specific_heat
        float brake_cooling_base;    // W/K at ambient, including linearized radiation
        float brake_cooling_airflow; // W/K per m/s of relative airspeed
        float brake_emissivity;      // effective radiating surface emissivity, 0..1
        float brake_thermal_mass;
        float brake_specific_heat; // J/(kg K), thermal_mass is disc mass in kg

        // Pedal release is instantaneous.
        float throttle_smoothing; // exponential rise rate, 1/s
        float brake_smoothing;    // full strokes/s, exponential rate when mapped to reverse throttle

        // which tire model produces the force curve, the pacejka coefficients below stay in the
        // file either way because the brush model still borrows their peaks
        int   tire_model_type;

        // brush model, tread stiffness per unit volume of contact, the slip stiffness it produces
        // scales with patch area so cornering stiffness grows with load on its own
        float tread_stiffness_long;      // N/m3
        float tread_stiffness_lat;       // N/m3
        float tire_slide_friction_ratio; // sliding mu as a fraction of peak mu

        // pacejka magic formula coefficients
        float lat_B;
        float lat_C;
        float lat_D;
        float lat_E;
        float long_B;
        float long_C;
        float long_D;
        float long_E;
        float combined_long_B;
        float combined_long_C;
        float combined_long_E;
        float combined_lat_B;
        float combined_lat_C;
        float combined_lat_E;

        // load-dependent stiffness
        float load_B_scale_min;

        // pneumatic trail model
        float pneumatic_trail_max;
        float pneumatic_trail_peak;

        // tire grip
        float tire_friction;
        float min_slip_speed;
        float load_sensitivity;
        float load_reference;
        float rear_grip_ratio;           // rear axle mu relative to front, 1.0 = matched compound
        float slip_angle_deadband;       // legacy XML compatibility, no longer used
        float camber_thrust_coeff;             // lateral force / vertical load per degree, small angles
        float max_slip_angle;
        float tire_pressure;             // gauge bar at tire_pressure_reference_temp
        float rear_tire_pressure;        // zero inherits tire_pressure
        float tire_pressure_optimal;     // bar, ideal operating pressure

        // tire thermals
        float tire_surface_heat_capacity;     // J/K for all zones, zero derives it from tire geometry
        float tire_core_heat_capacity;        // J/K
        float tire_surface_core_conductance;  // W/K, all three zones combined
        float tire_heat_transfer_static;      // W/K to surroundings
        float tire_heat_transfer_airflow;     // W/(K m/s)
        float tire_ambient_temp;
        float tire_optimal_temp;
        float tire_temp_range;
        float tire_heat_from_slip;    // legacy XML compatibility, no longer used
        float tire_heat_from_rolling; // legacy XML compatibility, no longer used
        float tire_cooling_rate;      // legacy XML compatibility, no longer used
        float tire_cooling_airflow;   // legacy XML compatibility, no longer used
        float tire_grip_temp_factor;
        float tire_min_temp;
        float tire_max_temp;
        float tire_relaxation_length; // reference length at zero speed (m)
        float tire_lateral_response_time;
        float tire_wear_rate;
        float tire_wear_heat_mult;
        float tire_grip_wear_loss;
        float tire_core_transfer_rate;   // legacy XML compatibility, use conductance
        float tire_surface_response;     // legacy XML compatibility, use heat capacity

        // contact patch sampling, rows spread across the tread and columns along the arc so the
        // wheel spans a bump instead of dropping into it and one shoulder can carry more than another
        int   tire_probe_rows;
        int   tire_probe_columns;
        float tire_probe_arc;            // rad, half angle of the sampled arc either side of bottom dead centre
        float tire_tread_width_ratio;    // usable tread width / nominal section width
        float tire_crown_drop;           // m, shoulder radius drop from the tread centre

        // suspension
        float front_spring_freq;
        float rear_spring_freq;
        float front_damping_ratio;
        float rear_damping_ratio;
        float front_bump_scale, rear_bump_scale, front_rebound_scale, rear_rebound_scale;
        float damping_bump_ratio;
        float damping_rebound_ratio;
        float damping_bump_high_speed_ratio;
        float damping_rebound_high_speed_ratio;
        float damper_knee_velocity; // m per s transition between low and high speed damping
        float front_arb_stiffness;
        float rear_arb_stiffness;
        float max_susp_force;
        float max_damper_velocity;
        float bump_stop_stiffness;
        float bump_stop_threshold;
        float bump_stop_progression;
        float packer_threshold; // fraction of suspension travel where packer stiffness begins
        float packer_stiffness;

        // pickup point bushings, a rubber bush is stiff along the arm because that is the load path
        // and softer across it, which is where compliance steer and fore aft absorption come from
        float bushing_stiffness_radial; // N/m along the member, carries wheel load
        float bushing_stiffness_axial;  // N/m across the member, the compliant direction
        float bushing_damping;          // N s/m, rubber hysteresis
        float bushing_max_deflection;   // m, hard backstop so the bush can never run away

        // aerodynamics
        float rolling_resistance;
        float drag_coeff;
        float frontal_area;
        float lift_coeff_front; // wind-axis lift, negative is downforce
        float lift_coeff_rear;  // negative is downforce
        bool  drs_enabled;
        float drs_rear_cl_factor;
        float side_area;
        bool  ground_effect_enabled;
        float ground_effect_multiplier;
        float ground_effect_height_ref;
        float ground_effect_height_max;
        bool  yaw_aero_enabled;
        float yaw_drag_multiplier;
        float yaw_side_force_coeff;
        bool  pitch_aero_enabled;
        float pitch_sensitivity;
        float aero_center_height; // m above design road, zero requests a hull estimate
        float aero_center_front_z; // actor-local metres, both z values zero selects axle stations
        float aero_center_rear_z;

        // center of mass
        float center_of_mass_x;
        float center_of_mass_y;
        float center_of_mass_z;

        // steering
        float max_steer_angle; // radians, mean front lock for generated links, upright twist limit for explicit hardpoints
        float steering_rate;
        float steering_shaft_stiffness; // Nm/rad, upper and lower shafts in series
        float steering_bar_stiffness;   // Nm/rad, torsion bar before stop
        float steering_bar_stop;        // rad, one direction
        float self_align_gain;            // scales rolling and turn moments, 1.0 = physical
        float steering_linearity;

        // alignment (radians)
        float front_camber;
        float rear_camber;
        float front_toe;
        float rear_toe;
        float tire_vertical_stiffness; // N/m at tire_pressure_optimal
        float tire_rim_radius;         // m, bead seat, sets the sidewall that can fold, zero is a low road tire
        float chassis_torsional_stiffness; // Nm per degree between the axles, an estimate for a modern steel shell
        float tire_carcass_stiffness_fraction; // estimated pressure-independent fraction
        float tire_camber_reduction_moment;    // fraction of camber spin removed from patch twist
        float tire_carcass_twist;              // ratio of twist angle to tread slip angle at reference load
        float tire_cross_scrub_loss;           // maximum fractional loss of longitudinal sliding capacity from lateral scrub
        float tire_belt_compliance_share;      // fraction of lateral compliance independent of loaded tread width
        float lsd_viscous; // output torque difference per rad/s of wheel speed difference
        float abs_load_sensitivity;

        // wheels
        float airborne_wheel_decay;
        float bearing_friction;               // free gearbox input shaft decay, 1/s
        float hub_bearing_bore;               // m
        float hub_bearing_mu;
        float hub_seal_torque;                // Nm per hub
        float handbrake_torque;

        // drivetrain layout (0 = rwd, 1 = fwd, 2 = awd)
        int   drivetrain_type;
        float torque_split_front;   // awd only: 0.0 = full rear, 1.0 = full front
        float center_diff_coupling; // awd only: N m per rad/s of axle speed difference, 0 = open centre diff, thousands = locked transfer case
        bool  center_release_on_handbrake; // active centre clutch, preserves the open differential split
        bool  part_time_4wd; // rear drive until the driver engages the front axle
        bool  rear_spool;    // permanent mechanical lock, independent of the front differential

        // differential (0 = open, 1 = locked, 2 = lsd)
        float lsd_preload; // breakaway difference between output torques (Nm)
        float lsd_lock_ratio_accel;
        float lsd_lock_ratio_decel;
        int   diff_type;

        int engine_stage_max;
        int suspension_stage_max;
        int tires_stage_max;
        int brakes_stage_max;
        int aero_stage_max;
        int weight_stage_max;
        int exhaust_stage_max;
        int intake_stage_max;
        int turbo_stage_max;

        // driveshaft
        float driveshaft_stiffness;  // Nm/rad torsional compliance
        float driveshaft_damping;

        // input behavior
        float input_deadzone;
        float steering_deadzone;
        float braking_speed_threshold;

        // damping
        float linear_damping;
        float angular_damping;

        // abs
        bool  abs_enabled;
        float abs_slip_threshold;
        float abs_release_rate;
        float abs_pulse_frequency;

        // traction control
        bool  tc_enabled;
        bool  tc_use_tire_peak;       // target the current tire curve; legacy fixed slip otherwise
        float tc_slip_threshold;
        float tc_power_reduction;
        float tc_response_rate;

        // turbo
        bool  turbo_enabled;
        float boost_max_pressure;
        float boost_spool_rate;
        float boost_wastegate_rpm;
        float boost_torque_mult;          // legacy charge gain per bar
        float compressor_efficiency;      // zero selects legacy gain
        float intercooler_effectiveness;  // fraction of temperature rise removed
        float boost_min_rpm;

        // electric motor (HY-KERS for laferrari etc)
        bool  electric_enabled;
        float electric_motor_torque;    // Nm peak
        float electric_motor_power_kw;
        float electric_motor_max_rpm;
        float electric_torque_response; // response rate
    };

    //= car definition =============================================================

    // a body part that swings about a hinge, doors and lids, the pivot is the part's own origin
    struct body_opening
    {
        std::string name;                          // the name the toggle uses, door_left, frunk, ...
        std::string part;                          // entity name in the body model
        float       axis[3]  = { 1.0f, 0.0f, 0.0f }; // hinge axis in the part's parent space
        float       angle    = 0.0f;               // degrees at fully open
    };

    // The body script poses the linkage. Each contact point rides its own tip.
    struct windshield_wiper
    {
        std::string glass, arm, inner, outer;
        float inner_offset[3] = {};
        float outer_offset[3] = {};
    };

    // where the car wants a part of its driver, in body model space with the body at rest: the seat, the rim of the
    // steering wheel, a pedal. the car owns these, a character only reads them, so one body fits every cabin.
    // forward and up orient the anchor, what they mean depends on the anchor and is listed in docs/physics_and_vehicles.md
    struct driver_anchor
    {
        std::string name;                             // seat, wheel, hand_left, hand_right, foot_left, foot_right, ...
        std::string part;                             // the body part the anchor rides on, empty for the body itself
        float       position[3] = { 0.0f, 0.0f, 0.0f };
        float       forward[3]  = { 0.0f, 0.0f, -1.0f };
        float       up[3]       = { 0.0f, 1.0f, 0.0f };
    };

    enum class suspension_visual_role : int
    {
        member,
        upright,
        coilover_tube,
        coilover_rod,
        coilover_spring,
        halfshaft,
        rack,
        front_arb_left,
        front_arb_right,
        front_arb_drop_left,
        front_arb_drop_right,
        rear_arb_left,
        rear_arb_right,
        rear_arb_drop_left,
        rear_arb_drop_right
    };

    struct suspension_visual_binding
    {
        std::string            part;
        suspension_visual_role role   = suspension_visual_role::member;
        int                    corner = 0; // 0=FL, 1=FR, 2=RL, 3=RR
        int                    index  = 0; // corner.members[index] when role == member
    };

    // what a dealer knows about the car, the <market> element. the game decides what the words mean
    struct car_market
    {
        int         year  = 0;    // 0 when not given
        float       price = 0.0f; // new, 0 when not given
        std::string shop;
        std::string note;
    };

    // a complete car described by a .car xml file: visuals, geometry and performance
    struct car_definition
    {
        std::string name;
        std::string file_path;
        car_market  market;

        // body visual, optional, a missing model uses the Ferrari placeholder
        std::string body_model;
        bool        body_is_placeholder = false;
        float       body_scale     = 1.0f;
        float       body_forward_z = 1.0f;         // sign of the local z axis the nose points at
        std::vector<std::string> body_hide_parts;  // baked in parts to deactivate, the spawned wheels replace them
        bool        body_fit_axle = false;         // fit="axle": the model origin sits on the wheel centre line at mid wheelbase, no correction rotation
        float       body_yaw      = 0.0f;          // degrees about up, axle fit only

        // cabin, all in body model space
        bool        has_cockpit_eye = false;
        float       cockpit_eye[3]  = { 0.0f, 0.0f, 0.0f }; // the hood view eye point
        std::string steering_wheel_part;
        float       steering_wheel_axis[3] = { 0.0f, 0.0f, 1.0f }; // column axis in the wheel's parent space
        float       steering_wheel_lock    = 0.0f;                  // degrees of wheel rotation at full steering input
        std::vector<body_opening> body_openings;
        std::vector<windshield_wiper> wipers;
        // steering rim in column space, metres to the tube centreline, tube radius and offset towards the driver
        float rim_radius = 0.0f;
        float rim_tube   = 0.0f;
        float rim_offset = 0.0f;
        float grip_angle_deg = 20.0f; // above nine and three, just clear of the spokes
        std::vector<driver_anchor> driver_anchors; // where the driver's body goes, each becomes a driver_<name> entity on the body
        std::vector<std::string>  body_scripts;    // lua that brings the body to life, each runs on its own child of the body
        std::vector<suspension_visual_binding> suspension_visuals; // body meshes driven directly by live physx multibody actors

        // wheel visual
        std::string wheel_model;
        std::string wheel_albedo;
        std::string wheel_metalness;
        std::string wheel_normal;
        std::string wheel_roughness;

        // simulation tuning
        car_preset performance;
    };

    //= car registry ===============================================================

    struct preset_entry
    {
        const char* name;
        car_preset* instance;
        const car_definition* definition;
    };

    // filled from .car files, a deque never relocates so pointers into it stay valid
    inline std::deque<car_definition> definitions;
    inline std::vector<preset_entry> preset_registry;

    // load one .car file, cached by path, also registers it for the hud preset selector
    // reload parses the file again into a new definition that replaces the registry entry, the old one stays valid for cars still using it
    const car_definition* load_car_file(const std::string& file_path, bool reload = false);

    // load every .car file of a catalogue, given the catalogue (cars/) or one car's folder inside it (cars/<name>/)
    void load_car_directory(const std::string& directory);
}
