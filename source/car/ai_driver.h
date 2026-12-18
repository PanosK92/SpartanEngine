/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "../math/vector3.h"
#include "car_presets.h"

namespace spartan
{
    class Car;
    class Physics;
    class RacingLine;

    enum class AiDifficulty : uint32_t
    {
        Rookie = 0,
        Club   = 1,
        Pro    = 2,
        Expert = 3,
        Senna  = 4
    };

    const char* AiDifficultyToString(AiDifficulty difficulty);
    const char* AiDifficultyDisplayName(AiDifficulty difficulty);
    bool AiDifficultyFromString(const std::string& text, AiDifficulty& out);
    AiDifficulty AiDifficultyFromSkill(float skill);
    float AiDifficultyDefaultSkill(AiDifficulty difficulty);
    float AiDifficultyDefaultAggression(AiDifficulty difficulty);

    struct AiDriverSettings
    {
        AiDifficulty difficulty = AiDifficulty::Pro;
        float skill             = 0.78f;  // 0 to 1, fine-tunes pace and precision
        float aggression        = 0.65f;  // 0 to 1, overtaking and defensive positioning
        float max_speed         = 110.0f; // m/s
        float launch_delay      = 0.0f;   // seconds on the handbrake after taking over, a grid start
        bool learning           = true;   // relearn every corner's grip after each lap
        bool verbose            = false;  // log the driver's state every second
    };

    // Derived driving parameters for a given difficulty, skill, and aggression
    struct AiDriverProfile
    {
        float corner_grip_use   = 0.89f; // share of measured cornering grip planned
        float brake_use         = 0.93f; // share of measured braking capacity planned
        float accel_use         = 0.98f; // share of acceleration capability used
        float reaction_time     = 0.11f; // braking lookahead reaction buffer (seconds)
        float throttle_commit   = 0.94f; // how fast and hard the driver gets to 100% throttle
        float trail_brake_blend = 0.82f; // how cleanly brakes bleed off into the apex
        float steer_precision   = 0.94f; // steering tracking crispness
        float line_wander       = 0.08f; // meters of subtle organic apex/line variance
        float overtake_boldness = 0.65f; // willingness to try an inside or outside pass
        float defense_strength  = 0.55f; // willingness to defend the inside line before braking
        float late_brake_bonus  = 0.04f; // extra braking commitment when out-braking a rival

        // Derived from overtake boldness after applying the driver's aggression.
        float pass_clearance    = 1.1f;  // extra lateral clearance beside a rival's body (meters)
        float follow_headway_s  = 0.34f; // desired following time in a race (seconds)
        float lane_change_rate  = 4.1f;  // maximum lateral speed on straights (m/s)
    };

    struct AiDriverStats
    {
        uint32_t lap             = 0;
        uint32_t resets          = 0;
        uint32_t overtakes       = 0;
        float lap_time           = 0.0f;
        float last_lap_time      = 0.0f;
        float best_lap_time      = 0.0f;
        float speed_kmh          = 0.0f;
        float target_kmh         = 0.0f;
        float distance           = 0.0f; // along the racing line
        float travelled          = 0.0f; // meters along the line since taking over, every lap included
        float line_error         = 0.0f;
        float tracking_error     = 0.0f; // relative to the chosen passing path
        float road_clearance     = 0.0f; // signed clearance of the body from the nearest road edge
        float offroad_time       = 0.0f; // seconds with the body outside the road, cumulative
        float max_tracking_error = 0.0f;
        float ideal_lap          = 0.0f; // lap time the current speed plan predicts
        float cornering_g        = 0.0f; // usable cornering grip at 30 m/s
        float braking_g          = 0.0f; // usable braking at 30 m/s
        float lateral_g          = 0.0f;
        float longitudinal_g     = 0.0f;
        float front_use          = 0.0f; // share of the peak force the front axle is using
        float rear_use           = 0.0f;
        float body_slip          = 0.0f; // radians between where the car points and where it goes
        bool finished            = false; // an open line was driven to its end, the car is parked there
        bool following           = false; // held back by a slower car in its path
        bool passing             = false; // off the line to get by a slower car
        bool defending           = false; // holding an inside defensive line into a corner
        bool slipstreaming       = false; // drafting closely behind a rival on a straight
    };

    // Physics-authentic racing driver that controls any vehicle around a closed circuit or open route
    // using the exact same steering, throttle, brake, handbrake, and DRS inputs available to a player.
    class AiDriver
    {
    public:
        AiDriver(std::shared_ptr<RacingLine> line, const AiDriverSettings& settings = {});
        ~AiDriver();

        Car* GetCar() const                                { return m_car; }
        const std::shared_ptr<RacingLine>& GetLine() const { return m_line; }
        const AiDriverSettings& GetSettings() const        { return m_settings; }
        const AiDriverProfile& GetProfile() const          { return m_profile; }
        const AiDriverStats& GetStats() const              { return m_stats; }
        AiDifficulty GetDifficulty() const                 { return m_settings.difficulty; }
        float GetAggression() const                        { return m_settings.aggression; }
        bool IsHolding() const                             { return m_grid_waiting || m_hold_time > 0.0f; }
        void SetGridWaiting(bool waiting)                  { m_grid_waiting = waiting; }
        bool IsFinished() const                            { return m_stats.finished; }

        static bool IsRecoveryClear(const Car* car, const math::Vector3& candidate);
        void RecoverAt(size_t index);

        // Live runtime difficulty/settings updates (rebuilds speed profile immediately)
        void SetDifficulty(AiDifficulty difficulty);
        void ApplySettings(const AiDriverSettings& settings);

        static AiDriverProfile BuildProfile(const AiDriverSettings& settings);

    private:
        friend class Car;

        // What the driver believes the car can do, seeded accurately from its spec and refined live from telemetry
        struct CarModel
        {
            void Seed(Physics* physics);
            void Measure(Physics* physics, float delta_time, float speed, bool on_road);
            float CorneringLimit(float speed) const; // m/s^2 the car can corner with at this speed
            float LowGripFactor() const;           // 0 above 0.92 g, 1 below 0.67 g
            float BrakingLimit(float speed) const;   // m/s^2 the car can stop with at this speed
            float AccelLimit(float speed, float traction = 1.0f) const; // m/s^2 net forward acceleration at this speed
            float AeroDragDecel(float speed) const;  // m/s^2 aerodynamic + rolling drag at this speed
            float Key() const;                       // moves when the speed plan is out of date

            // Tire peak cornering acceleration over mass, fitted as grip_lateral * (1 + aero * v^2)
            float grip_lateral      = 10.5f;   // m/s^2 at standstill
            float aero              = 0.0f;    // fractional grip gain per (m/s)^2
            float aero_prior        = 0.0f;    // from the car's lift/ground-effect coefficients
            float drag_coeff_mass   = 0.0003f; // 0.5 * rho * Cd * A / mass (1/m)
            float rolling_decel     = 0.14f;   // m/s^2
            float long_ratio        = 1.0f;    // peak drive/brake force over peak cornering force
            float balance           = 0.92f;   // share of total tire grip chassis achieves before one axle saturates
            float brake_efficiency  = 0.88f;   // seeded realistically for ABS-equipped cars and refined on stops
            float brake_decel       = 15.0f;   // brake force per unit mass at full pedal
            float peak_power_w      = 350000.0f; // peak wheel power (W) for forward acceleration pass
            float traction_ratio    = 0.65f;   // share of vehicle weight on driven axle(s) for launch/low-speed accel
            float roll_limit        = 1000.0f; // m/s^2 dynamic rollover ceiling (critical for tall UTVs)
            float mass              = 1500.0f;
            float length            = 4.6f;
            float width             = 2.0f;
            float peak_slip         = 0.11f;   // slip ratio where tires make peak braking force
            float slip_normal       = 0.08f;   // radians of body slip at limit cornering
            float understeer        = 0.0003f; // extra curvature gain per (m/s)^2
            float steering_rate     = 1.5f;    // rack speed in input units / second
            float relaxation_length = 0.35f;   // tire relaxation length (m)
            bool drs_available      = false;
            bool is_awd             = false;

            // Smoothed tire utilization telemetry
            float front_use   = 0.0f;
            float rear_use    = 0.0f;
            float lateral_use = 0.0f;

        private:
            void SolveFit();
            float fit_weight = 0.0f;
            float fit_x      = 0.0f;
            float fit_y      = 0.0f;
            float fit_xx     = 0.0f;
            float fit_xy     = 0.0f;
        };

        // Per racing-line point
        struct Plan
        {
            float speed          = 0.0f;  // target speed in m/s
            float grip_scale     = 1.0f;  // learned local grip scale
            float max_use_seen   = 0.0f;  // highest tire use observed here this lap
            float max_error_seen = 0.0f;  // worst tracking error observed here this lap
            bool trouble         = false; // this lap the car slid, ran wide, or left the road here
        };

        // Controls temporarily overridden by the AI and restored on handback
        struct Handback
        {
            bool externally_controlled     = false;
            bool manual_transmission       = false;
            bool brake_reverse             = true;
            bool abs                       = true;
            bool tc                        = true;
            bool yaw_control               = true;
            bool drs_active                = false;
            car::assist_settings assists;
        };

        // Tracked rival/traffic car state
        struct TrafficCar
        {
            math::Vector3 position;
            math::Vector3 velocity;
            size_t index           = 0;
            float last_along       = 0.0f;
            bool was_ahead         = false;
        };

        // Closest rival/obstacle in the active driving corridor
        struct Blocker
        {
            bool found    = false;
            float gap     = 0.0f; // bumper to bumper, meters
            float speed   = 0.0f; // along the line, m/s (negative if oncoming)
            bool can_queue = false; // a car ahead, except one facing us on an open road
            float decel   = 0.0f; // lead car braking, m/s^2
        };

        void Possess(Car* car);
        void Release();
        void Tick(float delta_time);
        void WatchTrafficOpenRoad(float delta_time, float speed, float plan_speed);
        void WatchTrafficRace(float delta_time, float speed, float plan_speed);
        float LeadDeceleration(const Car* car, float speed) const;
        float ObstacleGap(float offset, float speed, float minimum_reach = 20.0f) const;

        Physics* GetPhysics() const;
        float SpeedAt(float distance) const;
        void BuildPlan();
        void PlaceOnLine(size_t index);
        void CompleteLap();

        std::shared_ptr<RacingLine> m_line;
        AiDriverSettings m_settings;
        AiDriverProfile m_profile;
        AiDriverStats m_stats;
        CarModel m_model;
        Handback m_handback;
        std::vector<Plan> m_plan;
        Car* m_car = nullptr;
        std::string m_name;

        // Pose on the racing line
        size_t m_index        = 0;
        float m_distance      = 0.0f;
        float m_line_error    = 0.0f;
        float m_center_offset = 0.0f;
        float m_yaw_rate      = 0.0f;

        // Control state
        float m_steering          = 0.0f;
        float m_throttle          = 0.0f;
        float m_brake             = 0.0f;
        float m_brake_limit       = 1.0f;
        float m_hold_time         = 0.0f;
        float m_race_clock        = 0.0f; // seconds since launch (for organic humanization wave & grid sorting)
        float m_light_sample_time = 0.0f;
        int m_light_dark          = -1;
        bool m_grid_waiting       = false;
        bool m_timing             = false;
        uint32_t m_seed           = 1;

        // Traffic & racecraft state
        std::vector<uint64_t> m_traffic_sources;
        std::unordered_map<const Car*, TrafficCar> m_traffic;
        Blocker m_blocker;
        const Car* m_pass_car   = nullptr; // compared by identity only; never dereferenced
        float m_pass_target     = 0.0f;    // meters right of the racing line the car wants to drive at
        float m_pass_offset     = 0.0f;    // current smoothed lane offset
        float m_pass_rate       = 0.0f;    // lateral offset velocity (m/s)
        float m_pass_commit     = 0.0f;    // lane commitment timer
        float m_defend_commit   = 0.0f;    // defensive move timer (one clean move per braking zone)
        float m_defend_cooldown = 0.0f;
        float m_attack_bonus    = 0.0f;    // temporary extra late-braking aggression when out-braking a rival
        float m_obstacle_gap    = 1000.0f;
        float m_obstacle_time   = 0.0f;
        float m_corridor_speed  = 150.0f;

        // Learning & recovery timers
        float m_previous_speed      = 0.0f;
        float m_decel               = 0.0f;
        float m_accel               = 0.0f;
        float m_full_brake_time     = 0.0f;
        float m_saturated_time      = 0.0f;
        float m_stuck_time          = 0.0f;
        float m_upside_time         = 0.0f;
        float m_wrong_way_time      = 0.0f;
        float m_recovery_retry_time = 0.0f;
        float m_rebuild_time        = 0.0f;
        float m_log_time            = 0.0f;
        float m_trace_time          = 0.0f;
        FILE* m_trace               = nullptr;
        float m_plan_key            = 0.0f;
        float m_lap_error_max       = 0.0f;
        bool m_excursion            = false;
    };
}
