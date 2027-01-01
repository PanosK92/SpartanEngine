/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ==========
#include "car_state.h"
#include "car_pacejka.h"
#include "car_thermal.h"
#include "car_kinematics.h"
#include "car_inertia.h"
#include "car_calibration.h"
#include "car_multibody.h"
#include "car_engine_dynamics.h"
#include "car_dyno.h"
#include "car_contact_give.h"
#include <functional>
//=====================

namespace pugi { class xml_document; }

namespace car
{
    // Full-load map value, net of losses and including stock boost for net maps.
    float engine_torque_curve(const car_preset& spec, float rpm);
    float engine_peak_power_kw(const car_preset& spec); // of a car that is not loaded, as good as new

    // Free hub speeds relative to the uprights (rad/s), step sizes dt/I,
    // brake and clutch capacities (Nm), viscous coefficient (Nm per rad/s).
    // Returns signed torque transferred from left to right (Nm).
    float differential_transfer(float left_speed, float right_speed, float left_step, float right_step,
        float left_brake, float right_brake, float capacity, float viscous);

    // One backward Euler step of an engaged gear. The free engine speed
    // includes this step's combustion and drag, before clutch reaction.
    struct shaft_step
    {
        float engine_speed, input_speed, twist, torque;
        float clutch_heat, gearbox_loss;
        float clutch_impulse; // signed angular impulse delivered to the gearbox, N m s
    };
    shaft_step solve_shaft(float initial_engine, float free_engine, float input, float wheel, float twist,
        float ie, float ig, float ratio, float efficiency, float stiffness, float damping, float capacity, float h,
        float inverse_output_inertia = 0.0f);

    struct synchronizer_step
    {
        float input_speed, axle_torque, loss;
    };
    synchronizer_step solve_synchronizer(float input, float wheel, float inertia, float ratio,
        float efficiency, float capacity, float remaining, float dt, float inverse_output_inertia);

    // everything setup() needs to build the physx actor and the aero model
    struct setup_params
    {
        PxPhysics*          physics      = nullptr;
        PxScene*            scene        = nullptr;
        PxConvexMesh*       chassis_mesh = nullptr; // optional seed hull, replaced by compound later
        std::vector<PxVec3> vertices;               // original mesh verts for aero calculation
        config              car_config;
        bool                create_mechanisms = true; // false skips suspension multibody for cheap sim
    };

    // Integrated on the simulation clock, including dyno runs. Rendering never advances these.
    struct powertrain_visual_state
    {
        float combustion_cycle = 0; // radians over the four-stroke 720-degree cycle
        float gearbox_input = 0;
        float gearbox_gears[max_gears] = {};
        float gearbox_outputs[max_gears] = {};
        float pinions[max_gears] = {};
        float motor = 0;
        float supercharger = 0; // visual phase of a crank-driven compressor
    };

    // the whole vehicle model, a physx chassis body plus per-wheel tire, suspension, drivetrain and aero
    // Timed pedal and steering keyframes played inside the physics step. Each keyframe holds until
    // the next one, the last one ends the script and stays applied. A handling test driven this
    // way repeats tick for tick, which inputs sent over the bridge between frames cannot do.
    struct input_keyframe
    {
        float time      = 0.0f;
        float throttle  = 0.0f;
        float brake     = 0.0f;
        float steering  = 0.0f;
        float handbrake = 0.0f;
    };

    // A project supplies the available parts and an evaluator for this model.
    // Only fitting, restoring and previewing a setup call the evaluator.
    struct tuning_profile
    {
        struct part
        {
            std::string key;
            int maximum;
            std::string excludes;
            bool replace_tires = false;
        };
        struct setting
        {
            std::string key, label, part;
            float minimum, maximum, step;
            int min_stage;
            float car_preset::* field = nullptr;
            int gear = -1;
            float fallback = 0.0f;
        };
        std::vector<part> parts;
        std::vector<setting> settings;
        float nitrous_capacity = 0.0f;
        bool (*apply)(const tuning_profile&, const car_preset&, const active_upgrades&, car_preset&, tuning_effects&) = nullptr;

        const part* find_part(const std::string& key) const;
        const setting* find_setting(const std::string& key) const;
    };

    class Simulation
    {
    private:
        car_preset spec = car_preset();
        // Player shift assistance is independent of the vehicle's gearbox hardware.
        bool manual_shifting = false;
        bool log_pacejka = false;
        bool log_telemetry = false;
        bool log_to_file = false;
        // the assembly skeleton is over a hundred kilobytes per tick, handling runs record without it
        bool log_skeleton = true;
        std::vector<input_keyframe> input_script;
        float input_script_time = 0.0f;
        bool input_script_active = false;
        bool input_script_recording = false;
        void advance_input_script(float dt);
        std::string telemetry_path = "car_telemetry.csv";
        PxRigidDynamic* body = nullptr;
        bool fallback_chassis = false;
        PxMaterial*     material         = nullptr;
        config          cfg;
        float assembled_yaw_inertia = 0.0f;
        car_preset      base_spec;
        active_upgrades upgrades;
        tuning_profile profile;
        tuning_effects effects;
        bool build_tuning(const active_upgrades& selected, car_preset& candidate, tuning_effects& result) const;
        bool apply_tuning(const active_upgrades& selected);
        vehicle_condition condition;
        double oil_wear_pending = 0.0, chassis_wear_pending = 0.0, engine_wear_pending = 0.0;
        bool nitrous_requested = false;
        float nitrous_delivery = 0.0f;
        wheel           wheels[wheel_count];
        input_state     input;
        input_state     input_target;
        float           column_twist = 0.0f; // rad, command minus measured pinion angle
        float           rack_displacement = 0.0f; // metres along chassis X
        float           rack_filtered = 0.0f;     // signed low-pass reaction for haptics
        float           rack_reaction = 0.0f;     // N on the chassis along the rack
        float           steering_rack = 0.0f; // where the rack actually is, in steering input units, read before each step
        assist_command  assisted_actuators;
        PxVec3          wheel_offsets[wheel_count];
        float           wheel_moi[wheel_count];
        float           spring_stiffness[wheel_count];
        float           spring_damping[wheel_count];
        float           spring_force[wheel_count] = {};
        float           sweep_distance[wheel_count] = {};
        float           abs_phase               = 0.0f;
        float           split_brake_time        = 0.0f;
        bool            abs_active[wheel_count] = {};
        // per wheel modulator state: the share of the pedal pressure let through, the pressure that last
        // broke the tire loose, the braking slip of the previous step and whether a release is under way
        float           abs_pressure[wheel_count]      = { 1.0f, 1.0f, 1.0f, 1.0f };
        float           abs_lock_pressure[wheel_count] = { 1.0f, 1.0f, 1.0f, 1.0f };
        float           abs_slip[wheel_count]          = {};
        bool            abs_releasing[wheel_count]     = {};
        float           tc_reduction            = 0.0f;
        float           tc_feedback             = 0.0f;
        bool            tc_active               = false;
        bool            steering_assist_active  = false;
        float           stability_target_yaw    = 0.0f;
        float           stability_authority     = 0.0f;
        bool            burnout_active          = false;
        float           reverse_request_timer   = 0.0f;
        bool            braking_to_stop         = false;
        float           staged_speed           = 0; // rad/s at brake release
        bool            launch_control_active  = false;
        bool            launching              = false;
        float           engine_rpm              = 800.0f;
        engine_dynamics engine;
        float crank_cycle = 0.0f; // rad, 720-degree working cycle
        float cylinder_torque = 0.0f;
        float cylinder_pressure = 0.0f;
        float piston_friction_torque = 0.0f;
        float piston_side_load = 0.0f;
        float previous_clutch_torque = 0.0f; // previous reaction for the crank-angle predictor
        powertrain_visual_state visual_rotations;
        void advance_visual_rotations(float dt);
        int             current_gear            = 1;
        float           shift_timer             = 0.0f;
        bool            is_shifting             = false;
        bool            power_shift             = false;
        bool            matching_upshift        = false;
        bool            matching_downshift      = false;
        float           clutch                  = 1.0f;
        float           shift_cooldown          = 0.0f;
        int             last_shift_direction    = 0;
        bool            kickdown_armed = true;
        float           kickdown_wait = 0;
        float           shift_lateral_load = 0;
        float           boost_pressure          = 0.0f;
        float           motor_torque            = 0.0f;
        hybrid_state    battery;
        bool            engine_running = true;
        bool            intake_flooded = false; // water at the air intake, the engine drowns and will not crank
        bool            starter_requested = false;
        bool            starter_engaged = false; // cranking a stopped engine this tick
        float           regen_axle_torque = 0;
        double          clutch_heat_j = 0;
        double          gearbox_loss_j = 0;
        float           previous_axle_speed = 0;
        float           previous_axle_dt = 0;
        bool            four_wheel_drive = false;
#ifdef SPARTAN_VALIDATION_SHAFT_WORK
        double          shaft_output_work = 0;
        double          shaft_output_impulse = 0;
#endif
        float           center_slip_rad_s = 0;
        float           center_transfer_nm = 0;
        double          distance_m = 0;
        PxVec3          previous_position = PxVec3(0);
        PxVec3          scene_origin = PxVec3(0); // physics positions + this = map positions
        bool            position_valid = false;
        PxTransform     last_finite_chassis_pose = PxTransform(PxVec3(0.0f, 1.0f, 0.0f));
        bool            last_finite_chassis_pose_valid = false;
        // a failed recovery must not rebuild and log on every physics substep
        bool            suspension_recovery_latched = false;
        PxVec3          contact_impulse = PxVec3(0);
        struct contact_report
        {
            uint64_t other_entity;
            unsigned point_count, pair_flags;
            PxVec3 impulse;
        };
        std::vector<contact_report> contact_reports;
        unsigned contact_reports_dropped = 0;
        unsigned        event_flags = 0;
        unsigned        reset_count = 0;
        bool            rev_limiter_active      = false;
        float           downshift_blip_timer    = 0.0f;
        float           driveshaft_twist        = 0.0f;
        float           driveshaft_torque       = 0.0f;
        float           gearbox_input_angular_velocity = 0.0f;
        bool            drs_active              = false;
        float           longitudinal_accel      = 0.0f;
        float           lateral_accel           = 0.0f;
        PxVec3          prev_velocity           = PxVec3(0);
        float           vehicle_sleep_timer     = 0.0f;
        bool            vehicle_sleeping        = false;
        int             sleep_probe_step        = 0;
        uint64_t        sleep_probe_revision    = 0;
        bool            sleep_support_static    = false;
        PxVec3          sleep_wind_velocity     = PxVec3(0);
        bool            parked                  = false;
        PxRigidDynamicLockFlags parking_locks;
        float           engine_brake_torque     = 0.0f;
        // what the engine is actually asked for, the pedal after the reverse mapping, shift lifts and downshift blips
        float           engine_demand           = 0.0f;
        float           engine_output_torque    = 0.0f;
        float           engine_net_output_torque = 0.0f;
        float           engine_drag_torque      = 0.0f; // rubbing, oil and accessory losses, Nm
        float           engine_pumping_torque   = 0.0f; // gas exchange loss, Nm
        float           exhaust_load            = 0.0f; // normalized firing demand after cuts
        float           axle_drive_torque       = 0.0f;
        aero_debug_data aero_debug;
        float           aero_road_y = 0.0f; // design road plane at mid-wheelbase, actor coordinates
        debug_sweep_data debug_sweep[wheel_count];
        PxVec3           debug_suspension_top[wheel_count] = {PxVec3(0), PxVec3(0), PxVec3(0), PxVec3(0)};
        PxVec3           debug_suspension_bottom[wheel_count] = {PxVec3(0), PxVec3(0), PxVec3(0), PxVec3(0)};
        SelfFilterCallback self_filter;
        multibody_state multibody;
        contact_give give; // read by the contact callback while the scene steps
        contact_give rim_give[wheel_count]; // the same for the rim guards, each in its own rut
        chassis_torsion frame_twist;
        void update_contact_give(float dt);
        bool simulation_enabled = true;
        bool mechanism_simulation_enabled = true;
        PxTransform assembly_anchor = PxTransform(PxIdentity);
        bool assembly_anchor_valid = false;

    public:

        surface_type (*surface_resolver)(const PxRigidActor*) = nullptr;
        // metres of water standing at a contact point, when set it overrides any authored wheel water_depth
        float (*water_resolver)(const PxVec3& point, surface_type surface) = nullptr;
        // soft ground under map space points, false when the actor does not give
        bool (*soil_resolver)(const PxRigidActor* actor, const PxVec3& normal, const PxVec3* points, int count, soil_sample* samples) = nullptr;
        float get_chassis_twist() const { return frame_twist.angle; } // rad, front relative to rear
        Simulation() = default;
        ~Simulation();
        Simulation(const Simulation&) = delete;
        Simulation& operator=(const Simulation&) = delete;
        dyno_state dyno;
        void mount_dyno(bool mounted);
        bool start_dyno();
        void stop_dyno();
        void tick_dyno(float dt);
        bool export_dyno(const std::string& path);
        PxRigidDynamic* get_body() const;
        const config& get_config() const;
        config& get_config();
        const car_preset& get_spec() const;
        car_preset& get_spec();
        const car_preset& get_base_spec() const;
        const active_upgrades& get_upgrades() const;
        active_upgrades& get_upgrades();
        const wheel& get_wheel_state(int i) const;
        wheel& get_wheel_state(int i);
        const multibody_state& get_multibody_state() const;
        bool get_log_to_file() const;
        void set_log_to_file(bool enabled);
        bool get_log_skeleton() const { return log_skeleton; }
        void set_log_skeleton(bool enabled) { log_skeleton = enabled; }
        bool start_input_script(const std::vector<input_keyframe>& keyframes, bool record);
        void stop_input_script();
        bool is_input_script_active() const { return input_script_active; }
        float get_input_script_time() const { return input_script_time; }
        float get_input_script_duration() const { return input_script.empty() ? 0.0f : input_script.back().time; }
        void set_telemetry_path(const std::string& path);
        std::string get_telemetry_path() const;
        bool get_rev_limiter_active() const;
        float get_clutch() const;
        float get_engine_rotation() const;
        const engine_dynamics& get_engine_dynamics() const { return engine; }
        float get_cylinder_torque() const { return cylinder_torque; }
        float get_cylinder_pressure() const { return cylinder_pressure; }
        float get_piston_friction_torque() const { return piston_friction_torque; }
        float get_piston_side_load() const { return piston_side_load; }
        const powertrain_visual_state& get_visual_rotations() const { return visual_rotations; }
        void set_simulation_enabled(bool enabled);
        // toggles suspension multibody actors only, chassis stays as set by set_simulation_enabled
        void set_mechanism_simulation_enabled(bool enabled);
        bool has_multibody() const;
        bool ensure_multibody(PxPhysics* physics, PxScene* scene);
        // places the chassis and carries the suspension assembly rigidly with it, velocities are zeroed
        void set_assembly_pose(const PxTransform& pose);
        void clear_force_accumulators();

    private:
        FILE* file          = nullptr;
        int   frame_counter = 0;
        double elapsed_time = 0.0;
        void close_telemetry();
        void flush_telemetry();

        // reopen for append without truncating an existing csv
        bool reopen_telemetry_append();

    public:
        // flush, temporarily close, read the last max_rows lines, reopen for append
        bool snapshot_telemetry_tail(int max_rows, std::string& out_text, std::string& out_path, int& out_total_lines);
        bool open_telemetry_if_needed();
        void write_telemetry_wheel_state(int i);
        std::string get_physics_telemetry_json() const;
        void tick_telemetry(float dt, float speed_kmh);
        // Boundary conditions supplied by the world; defaults preserve standalone calibration.
        bool environment_enabled = false;
        float ambient_temperature = 20, road_temperature = 20, ambient_pressure = 101325, air_density = 1.225f;
        PxVec3 wind_velocity = PxVec3(0);
        struct precomputed_wheel_probes
        {
            tire_probe_row rows[max_tire_probe_rows];
            PxVec3 row_centers[max_tire_probe_rows];
            int hit_count = 0;
            bool valid    = false;
        };
        precomputed_wheel_probes precomputed_probes[wheel_count];
        tire_probe_cache probe_cache[wheel_count][max_tire_probe_rows];
        uint64_t static_collision_revision = 0; // changes whenever static collision may have, 0 sweeps every step
        void shift_origin(const PxVec3& shift); // call after PxScene::shiftOrigin, actors are already shifted
        PxVec3 get_scene_origin() const { return scene_origin; }
        double get_distance_m() const { return distance_m; }

        // rejects invalid vectors before physx api calls
        bool is_finite_vec(const PxVec3& v);
        bool can_apply_force(PxRigidDynamic* body);
        void safe_add_force(PxRigidDynamic* body, const PxVec3& force, PxForceMode::Enum mode = PxForceMode::eFORCE);
        void safe_add_torque(PxRigidDynamic* body, const PxVec3& torque, PxForceMode::Enum mode = PxForceMode::eFORCE);
        void safe_add_force_at_pos(PxRigidDynamic* body, const PxVec3& force, const PxVec3& pos, PxForceMode::Enum mode = PxForceMode::eFORCE);

        bool is_in_reverse();
        // automatic mode drives reverse with the brake pedal, a manual gearbox keeps real brakes in r
        bool is_brake_reverse_throttle();
        bool is_in_neutral();
        bool is_in_forward_gear();

        // sanitization prevents one invalid wheel value from poisoning physx
        bool sanitize_float(float& v, float fallback = 0.0f);
        bool sanitize_vec(PxVec3& v, const PxVec3& fallback = PxVec3(0.0f));
        bool sanitize_wheel_state(int i);
        bool is_front(int i) const;
        bool is_rear(int i);
        bool is_driven(int i);
        int active_drivetrain() const { return spec.part_time_4wd && !four_wheel_drive ? 0 : spec.drivetrain_type; }
        bool set_four_wheel_drive(bool engaged);
        float lerp(float a, float b, float t);
        float exp_decay(float rate, float dt);
        bool is_valid_wheel(int i);
        void clear_abs_state();
        // Shared by the direct wheel input, virtual-work torque and telemetry.
        static constexpr float handwheel_lock_degrees = 450.0f;
        static constexpr float handwheel_lock_rad = handwheel_lock_degrees * PxPi / 180.0f;
        float get_steering_speed_limit();
        void update_steering(float dt);
        void update_stability_controller(float dt);
        const assist_command& get_assist_state() const { return assisted_actuators; }
        void update_assist_controller(bool traction_requested, bool braking_requested, float dt);
        float traction_slip_limit(int i, float* force_limit = nullptr);
        float contact_grip(int i, float speed);
        float get_peak_slip_ratio(int wheel_index, bool braking, float max_slip = 1.0f, float* force_limit = nullptr);
        void update_burnout(float forward_speed_ms);

        // lateral grip peaks at a slightly negative camber and falls off quadratically
        float get_camber_grip_factor(float camber);

        // derived from com z-offset and wheelbase, no need to store separately
        float get_weight_distribution_front();
        float load_sensitive_grip(float load);
        float get_tire_temp_grip_factor(float temperature);
        tire_condition_modifiers get_tire_condition_modifiers(float surface_temperature, float core_temperature, float wear, float load, float pressure_bar);
        float get_surface_friction(surface_type surface);
        float get_brake_efficiency(float temp);
        void compute_aero_from_shape(const std::vector<PxVec3>& vertices);

        void apply_aero_and_resistance();
        PxU32 multibody_collision_group();
        actor_motion_state capture_actor_motion(PxRigidDynamic* actor);
        void restore_actor_motion(PxRigidDynamic* actor, const actor_motion_state& state);
        multibody_motion_state capture_multibody_motion();
        void restore_multibody_motion(const multibody_motion_state& state);
        PxTransform local_anchor(PxRigidActor* actor, const PxVec3& world_point);
        void register_multibody_actor(PxRigidDynamic* actor);
        void register_multibody_joint(PxJoint* joint);
        void configure_mechanism_shape(PxShape* shape);
        PxRigidDynamic* create_mechanism_actor(const PxTransform& pose, const PxGeometry& geometry, float mass);
        PxRigidDynamic* create_segment_actor(
            const PxVec3& world_start,
            const PxVec3& world_end,
            float radius,
            float mass);
        PxSphericalJoint* create_spherical_joint(PxRigidActor* actor_a, PxRigidActor* actor_b, const PxVec3& world_anchor);

        // an inboard pickup is rubber, not a pin joint, stiff along the member because that is the load path
        // and softer across it, which is where compliance steer and fore aft absorption live
        PxJoint* create_bushing_joint(PxRigidActor* actor_a, PxRigidActor* actor_b, const PxVec3& world_anchor, const PxVec3& load_direction);
        PxRigidDynamic* create_link(const PxVec3& world_start, const PxVec3& world_end, float mass, PxRigidDynamic* start_actor = nullptr, PxJoint** out_anchor_joint = nullptr, bool* out_anchor_is_bushing = nullptr);
        bool connect_link_to_upright(PxRigidDynamic* link, PxRigidDynamic* upright, const PxVec3& world_anchor);
        bool add_link_member(suspension_corner& corner, const PxVec3& world_start, const PxVec3& world_end, float mass, PxRigidDynamic* start_actor = nullptr);
        bool add_wishbone(suspension_corner& corner, const PxVec3& inner_front, const PxVec3& inner_rear, const PxVec3& outer, float mass);
        bool add_macpherson_strut(suspension_corner& corner, const PxVec3& top, const PxVec3& bottom, float mass);
        bool add_steering_stop(suspension_corner& corner, PxRigidDynamic* upright, const PxTransform& chassis_pose, const PxVec3& wheel_world, float angle_limit);
        PxVec3 hardpoint_world(const PxTransform& chassis_pose, const PxVec3& local_point) const;
        float mechanism_actor_mass();
        float design_corner_mass(int i);
        float supported_corner_mass(int i);
        float design_ride_height(int i, float pressure);
        using ride_pose = car::ride_pose;
        ride_pose design_ride_pose();
        float chassis_mass();
        bool has_authored_inertia() const;
        void apply_chassis_mass_properties(float mass, const PxVec3& com_local);
        void update_assembled_center_of_mass();
        PxMat33 get_assembled_inertia() const;
        bool export_chassis_hulls(const std::string& path, const std::string& car_id) const;
        bool create_suspension_corner(int wheel_index, const suspension_geometry& geometry);
        bool create_locked_differential(int left, int right);
        bool create_steering_rack();
        bool create_anti_roll_bar(anti_roll_bar& arb, int left, int right, float stiffness);
        bool create_anti_roll_bars();
        bool create_coilover(int wheel_index);
        bool create_driveline_shafts();
        bool create_driveline();
        bool create_engine_mounts();
        bool has_physical_coilover(int wheel_index) const;
        bool has_physical_driveline() const;
        float read_driveline_twist() const;
        float read_driveline_gearbox_speed() const;
        void sync_driveline_axle_speed(float axle_speed);
        float pinion_speed(int left);
        float gearbox_output_z(float front_z, float rear_z) const;
        void turn_propshafts();
        void turn_shaft_poses(float dt);
        bool attach_brake_shapes(int wheel_index);
        bool attach_spring_shape(int wheel_index, bool strut);
        void update_spring_shape(suspension_corner& corner);
        void set_driveline_torsion_enabled(bool enabled);
        void destroy_multibody();
        bool create_multibody(PxPhysics* physics, PxScene* scene, bool destroy_existing = true);
        bool rebuild_multibody(bool preserve_motion = true);
        PxVec3 actor_point_velocity(const PxRigidBody* actor, const PxVec3& world_point);
        PxVec3 ground_point_velocity(const wheel& wheel_state);
        PxVec3 tire_road_velocity(int i, PxVec3* force_point = nullptr);
        void refresh_wheel_actor_state();
        void wake_vehicle_assembly();
        bool vehicle_assembly_is_settled();
        void sleep_vehicle_assembly();
        float compute_damper_force(float velocity, float base_damping);
        void update_multibody(float delta_time);

        // one tread row, its columns straddle the contact arc and every hit is projected back to the
        // perpendicular height, so the row rides an averaged plane and spans a pothole instead of dropping in
        tire_probe_row probe_tread_row(PxScene* scene, const PxVec3& row_center, const PxVec3& plane_down, const PxVec3& wheel_axis, const PxVec3& local_up, float row_radius, float ray_length, float max_penetration, float approach, int column_count, float arc, const PxQueryFilterData& filter, tire_probe_cache& cache);
        void update_suspension(PxScene* scene, float dt, bool apply_forces = true);
        float angular_velocity_to_rpm(float angular_velocity);
        float get_driven_wheel_radius();
        float get_average_driven_angular_velocity(bool absolute, int* count = nullptr);
        void update_boost(float throttle, float rpm, float dt);
        float get_boost_target(float throttle, float rpm, const car_preset* calibration = nullptr) const;
        float get_engine_torque(float rpm);
        float predict_crank_torque(float rpm, float pedal, float boost) const;
        float get_electric_motor_torque(float rpm, float throttle);
        float wheel_rpm_to_engine_rpm(float wheel_rpm, int gear);
        float get_upshift_speed(int from_gear, float throttle);
        float get_downshift_speed(int gear);
        void set_active_gear(int gear);
        void update_automatic_gearbox(float dt, float throttle, float forward_speed);
        const char* get_gear_string();

        // apply differential torque to a single axle (left/right wheel pair)
        void split_axle_torque(int left, int right, float axle_torque);

        // route torque to driven axle(s) based on drivetrain layout
        void apply_drive_torque(float total_torque, float dt);
        void integrate_powertrain(float dt);
        float brake_torque_sign(int wheel_index);

        // service brakes add wheel torque heat and abs modulation
        void apply_service_brakes(float forward_speed_ms, float dt);
        void apply_drivetrain(float forward_speed_kmh, float dt);
        float get_effective_wheel_radius(int wheel_index, float tire_load);
        void update_handbrake();

        // tire condition only tracks temperature and wear, both of which move far slower than a step, so
        // it is evaluated once per step while slip itself is relaxed inside the substep loop
        void update_tire_condition();

        // Slip builds over distance as tread passes through the footprint and the carcass deflects.
        void relax_tire_slip(wheel& w, float raw_slip_ratio, float raw_slip_angle, float ground_speed, float surface_speed, float dt,
            float forward_speed, const brush_tire_params& brush, float saturation);
        void apply_tire_forces(float dt);
        void apply_self_aligning_torque();
        // refresh after any direct wheel offset change
        void refresh_geometry_cache();
        void apply_positive_override(float& target, float value);

        // zero preset dimensions preserve safe engine defaults
        void apply_preset_geometry(const car_preset& spec);
        void compute_constants();
        void destroy();
        bool setup(const setup_params& params);
        // replaces chassis collision with overlapping convex proxies in body space
        bool set_chassis(
            const std::vector<PxConvexMesh*>& meshes,
            const std::vector<PxVec3>& vertices,
            PxPhysics* physics
        );
        void update_mass_properties();
        void apply_car_spec(const car_preset& preset, bool set_as_base);
        bool rebuild_vehicle_geometry();
        bool use_preset_chassis(PxPhysics& physics);
        bool uses_preset_chassis() const { return fallback_chassis; }
        void update_fallback_chassis();
        void reset_drivetrain_transients();
        void reset_wheel_thermals();

        // runtime preset swaps rebuild all geometry and reset transient state
        void load_car(const car_preset& new_spec);
        void set_tuning_profile(tuning_profile value) { profile = std::move(value); }
        bool has_tuning_profile() const { return profile.apply != nullptr; }
        const auto& get_upgrade_settings() const { return profile.settings; }
        const vehicle_condition& get_condition() const { return condition; }
        bool set_condition(const vehicle_condition& value);
        bool service_vehicle(const std::string& service);
        void set_nitrous(bool active) { nitrous_requested = active; }
        float get_nitrous_flow() const { return effects.nitrous_flow; }
        float get_nitrous_capacity() const { return profile.nitrous_capacity; }
        float get_nitrous_delivery() const { return nitrous_delivery; }
        void update_vehicle_condition(float dt);
        float engine_oil_loss(float speed, const car_preset& engine) const;
        // The returned writer owns the complete snapshot and needs no live vehicle.
        std::function<bool()> make_tuning_save(const std::string& path) const;
        bool save_tuning(const std::string& path) const;
        bool load_tuning(const std::string& path);
        // A profile may embed multiple cars in the same transaction as its wallet.
        void write_tuning(pugi::xml_document& doc) const;
        bool read_tuning(const pugi::xml_document& doc);
        bool reset_upgrades();

        // An unknown part reads -1. A known but incompatible part has maximum stage 0.
        int get_upgrade_stage(const std::string& part) const;
        int get_upgrade_stage_max(const std::string& part) const;
        bool set_upgrade_stage(const std::string& part, int stage);
        float get_upgrade_setting(const std::string& setting) const;
        bool set_upgrade_setting(const std::string& setting, float value);
        // steady full throttle output, swept from idle to the limiter, of the current spec or of a candidate one
        void get_peak_output(float& power_kw, float& power_rpm, float& torque_nm, float& torque_rpm, const car_preset* candidate = nullptr) const;
        // the spec the car would run with one part at another stage, nothing is applied
        car_preset preview_upgrade_stage(const std::string& part, int stage);
        void set_throttle(float v);
        void set_brake(float v);
        void set_steering(float v, bool direct_rack = false);
        void set_handbrake(float v);
        void set_parked(bool enabled);
        bool is_parked() const { return parked; }
        bool is_sleeping() const { return vehicle_sleeping; }
        void update_parking_hold();
        void update_input(float dt);
        // Negative selects the whole car. A single-wheel job owns only its own probe results.
        void precompute_suspension_probes(PxScene* scene, float dt, int wheel_index = -1);
        void invalidate_precomputed_probes();
        void tick(float dt);
        float get_speed_kmh();
        float get_throttle();
        float get_throttle_target() const { return input_target.throttle; } // the pedal as commanded, also while the simulation is paused
        float get_brake();
        float get_steering();
        float get_column_twist() const { return multibody.rack_joint ? column_twist : 0.0f; }
        bool is_direct_steering() const { return input_target.direct_rack; }
        float get_handwheel_fraction() const
        {
            return multibody.rack_joint ? get_rack_fraction() + column_twist / handwheel_lock_rad : input.steering;
        }
        float get_filtered_rack_reaction() const { return multibody.rack_joint ? rack_filtered : 0.0f; }
        float get_rack_reaction() const { return multibody.rack_joint ? rack_reaction : 0.0f; }
        // Equivalent unassisted handwheel torque by virtual work. Positive
        // steering follows the linkage. Lock is centre to stop in radians.
        float get_handwheel_torque(float lock_rad) const
        {
            return lock_rad > 0.0f && (wheels[0].grounded || wheels[1].grounded)
                ? multibody.rack_direction * get_filtered_rack_reaction() * multibody.rack_travel / lock_rad : 0.0f;
        }
        float road_angle_from_rack(float fraction) const;
        float rack_from_road_angle(float angle) const;
        float get_rack_fraction() const { return multibody.rack_joint ? multibody.rack_direction * rack_displacement / PxMax(multibody.rack_travel, 1e-4f) : input.steering; }
        float get_steering_rack() const { return multibody.rack_joint ? steering_rack : input.steering; }

        // where the lateral force acts behind the wheel centre. the brush model already knows this from its
        // patch length, only the curve fit needs the separate trail model
        float get_wheel_pneumatic_trail(int i);
        float get_wheel_signed_trail(int i);
        float get_wheel_self_aligning_torque(int i);

        // visual setters also repair the underlying simulation state
        void set_wheel_rotation(int i, float v);
        void set_wheel_angular_velocity(int i, float v);
        float get_handbrake();
        float get_suspension_travel();
        float get_wheel_compression(int i);
        float get_wheel_slip_angle(int i);
        float get_wheel_slip_ratio(int i);
        float get_wheel_tire_load(int i);
        float get_wheel_friction_use(int i);
        float get_wheel_peak_lateral_force(int i);
        float get_wheel_peak_longitudinal_force(int i);
        float get_wheel_lateral_force(int i);
        float get_wheel_longitudinal_force(int i);
        float get_wheel_angular_velocity(int i);
        float get_wheel_inertia(int i) { return is_valid_wheel(i) ? wheel_moi[i] : 0.0f; }
        float get_wheel_rotation(int i);
        float get_wheel_effective_radius(int i);
        float get_wheel_dynamic_camber(int i);
        float get_wheel_dynamic_toe(int i);
        float get_wheel_bump_steer(int i);
        float get_wheel_motion_ratio(int i);
        float get_wheel_temperature(int i);
        bool is_wheel_grounded(int i);
        float get_wheel_suspension_force(int i);
        float get_wheel_temp_grip_factor(int i);
        float get_wheel_surface_temp(int i, int zone);
        float get_wheel_core_temp(int i);
        float get_tire_pressure();
        void set_tire_pressure(float pressure_bar);
        void set_axle_tire_pressures(float front_bar, float rear_bar); // zero rear links both axles
        float get_tire_pressure_optimal();
        float get_chassis_visual_offset_y();
        void set_abs_enabled(bool enabled);
        void set_abs_level(int level);
        int get_abs_level() const;
        void set_tc_level(int level);
        int get_tc_level() const;
        void set_stability_level(int level);
        int get_stability_level() const;
        void set_steering_level(int level);
        int get_steering_level() const;
        bool is_steering_assist_active() const { return steering_assist_active; }
        bool get_abs_enabled();
        bool is_abs_active(int i);
        bool is_abs_active_any();
        float get_abs_phase();
        void set_tc_enabled(bool enabled);
        bool get_tc_enabled();
        bool is_tc_active();
        float get_tc_reduction();
        bool is_burnout_active();
        void set_manual_transmission(bool enabled);
        bool get_manual_transmission();
        void begin_shift(int direction);
        void shift_up();
        void shift_down();
        void shift_to_neutral();
        int get_current_gear();
        float get_current_engine_rpm();
        bool get_is_shifting();
        float get_clutch();
        float get_engine_torque_current();
        float get_engine_output_torque();
        float get_motor_torque();
        float get_driveshaft_twist();
        float get_driveshaft_torque();
        float get_axle_drive_torque();
        float get_longitudinal_accel();
        float get_lateral_accel();
        float get_gearbox_input_angular_velocity();
#ifdef SPARTAN_VALIDATION_SHAFT_WORK
        double get_shaft_output_work() const { return shaft_output_work; }
        double get_shaft_output_impulse() const { return shaft_output_impulse; }
#endif
        double get_clutch_heat_j() const { return clutch_heat_j; }
        float get_motor_power_kw();
        const hybrid_state& get_hybrid_state() const { return battery; }
        bool get_engine_running() const { return engine_running; }
        float get_engine_demand() const { return engine_demand; }
        float get_engine_drag_torque() const { return engine_drag_torque; }
        float get_engine_pumping_torque() const { return engine_pumping_torque; }
        float get_exhaust_load() const { return exhaust_load; }
        void set_intake_flooded(bool flooded) { intake_flooded = flooded; }
        bool get_intake_flooded() const { return intake_flooded; }
        bool get_starter_engaged() const { return starter_engaged; }
        void set_starter(bool active) { starter_requested = active; wake_vehicle_assembly(); }
        void record_contact_impulse(const PxVec3& impulse, uint64_t other_entity = 0, unsigned point_count = 0, unsigned pair_flags = 0)
        {
            if (!impulse.isFinite()) return;
            contact_impulse += impulse;
            event_flags |= 4;
            if (contact_reports.size() < 64) contact_reports.push_back({other_entity, point_count, pair_flags, impulse});
            else ++contact_reports_dropped;
        }
        void record_reset() { event_flags |= 1; ++reset_count; position_valid = false; }
        float get_redline_rpm();
        float get_max_rpm();
        float get_idle_rpm();
        void set_turbo_enabled(bool enabled);
        bool get_turbo_enabled();
        float get_boost_pressure();
        float get_boost_max_pressure();
        void set_drs_enabled(bool enabled);
        bool get_drs_enabled();
        void set_drs_active(bool active);
        bool get_drs_active();
        void set_diff_type(int type);
        int get_diff_type();
        const char* get_diff_type_name();
        float get_wheel_wear(int i);
        void reset_tire_wear() { set_tire_wear(0.0f); }
        void set_tire_wear(float wear);
        float get_tire_wear() const; // mean over the four tyres
        float get_wheel_wear_grip_factor(int i);
        float get_wheel_brake_temp(int i);
        float get_wheel_brake_efficiency(int i);
        void set_wheel_surface(int i, surface_type surface);
        surface_type get_wheel_surface(int i);
        const char* get_surface_name(surface_type surface);
        void set_wheel_offset(int wheel, float x, float z);
        PxVec3 get_wheel_offset(int wheel);
        const aero_debug_data& get_aero_debug();
        void get_debug_sweep(int wheel, PxVec3& origin, PxVec3& hit_point, bool& hit);

        // the individual tread rows the solver was given, so the drawn patch is the real one
        int get_debug_contact_rows(int wheel) const;
        void get_debug_contact_row(int wheel, int row, PxVec3& point, PxVec3& normal, float& load) const;
        void get_debug_suspension(int wheel, PxVec3& top, PxVec3& bottom);
        float get_wheel_radius();
        float get_wheel_width();
        PxTransform get_body_pose();
    };
}
