/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "car_physics.h"
#include "ai_driver.h"
#include "car.h"
#include "car_presets.h"
#include "car_simulation.h"
#include "racing_line.h"
#include "../world/entity.h"
#include "../world/world.h"
#include "../world/environment/environment.h"
#include "../world/components/light.h"
#include "../world/components/physics.h"
#include "../world/components/traffic.h"
#include "../physics/physics_world.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>

using namespace std;
using namespace spartan::math;

namespace spartan
{
    namespace
    {
        constexpr float gravity             = 9.81f;
        constexpr float pi                  = 3.14159265f;
        constexpr float traffic_range       = 260.0f;
        constexpr float open_car_length     = 5.2f;
        constexpr float open_corridor       = 2.6f;
        constexpr float open_pass_spacing   = 3.4f;
        constexpr float traffic_pace        = 17.0f; // highest ambient road cruise speed in Traffic::SpawnCar
        constexpr uint32_t wheel_count      = static_cast<uint32_t>(WheelIndex::Count);

        Vector3 planar(Vector3 value)
        {
            value.y = 0.0f;
            return value;
        }

        Vector3 planar_direction(Vector3 value)
        {
            value.y = 0.0f;
            if (value.LengthSquared() > 1e-8f)
            {
                value.Normalize();
            }
            return value;
        }

        float wrap_angle(float angle)
        {
            while (angle > pi)
            {
                angle -= 2.0f * pi;
            }
            while (angle < -pi)
            {
                angle += 2.0f * pi;
            }
            return angle;
        }

        string to_lower_copy(string text)
        {
            for (char& ch : text)
            {
                ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            }
            return text;
        }
    }

    const char* AiDifficultyToString(AiDifficulty difficulty)
    {
        switch (difficulty)
        {
            case AiDifficulty::Rookie: return "rookie";
            case AiDifficulty::Club:   return "club";
            case AiDifficulty::Pro:    return "pro";
            case AiDifficulty::Expert: return "expert";
            case AiDifficulty::Senna:  return "senna";
            default:                   return "pro";
        }
    }

    const char* AiDifficultyDisplayName(AiDifficulty difficulty)
    {
        switch (difficulty)
        {
            case AiDifficulty::Rookie: return "Rookie";
            case AiDifficulty::Club:   return "Club";
            case AiDifficulty::Pro:    return "Pro";
            case AiDifficulty::Expert: return "Expert";
            case AiDifficulty::Senna:  return "Senna";
            default:                   return "Pro";
        }
    }

    bool AiDifficultyFromString(const std::string& text, AiDifficulty& out)
    {
        const string lower = to_lower_copy(text);
        if (lower == "rookie" || lower == "easy" || lower == "0")
        {
            out = AiDifficulty::Rookie;
            return true;
        }
        if (lower == "club" || lower == "amateur" || lower == "medium" || lower == "1")
        {
            out = AiDifficulty::Club;
            return true;
        }
        if (lower == "pro" || lower == "hard" || lower == "2")
        {
            out = AiDifficulty::Pro;
            return true;
        }
        if (lower == "expert" || lower == "very_hard" || lower == "3")
        {
            out = AiDifficulty::Expert;
            return true;
        }
        if (lower == "senna" || lower == "alien" || lower == "legend" || lower == "ace" || lower == "4")
        {
            out = AiDifficulty::Senna;
            return true;
        }
        return false;
    }

    AiDifficulty AiDifficultyFromSkill(float skill)
    {
        if (skill < 0.35f)
        {
            return AiDifficulty::Rookie;
        }
        if (skill < 0.60f)
        {
            return AiDifficulty::Club;
        }
        if (skill < 0.82f)
        {
            return AiDifficulty::Pro;
        }
        if (skill < 0.94f)
        {
            return AiDifficulty::Expert;
        }
        return AiDifficulty::Senna;
    }

    float AiDifficultyDefaultSkill(AiDifficulty difficulty)
    {
        switch (difficulty)
        {
            case AiDifficulty::Rookie: return 0.25f;
            case AiDifficulty::Club:   return 0.50f;
            case AiDifficulty::Pro:    return 0.78f;
            case AiDifficulty::Expert: return 0.92f;
            case AiDifficulty::Senna:  return 1.00f;
            default:                   return 0.78f;
        }
    }

    float AiDifficultyDefaultAggression(AiDifficulty difficulty)
    {
        switch (difficulty)
        {
            case AiDifficulty::Rookie: return 0.20f;
            case AiDifficulty::Club:   return 0.42f;
            case AiDifficulty::Pro:    return 0.68f;
            case AiDifficulty::Expert: return 0.84f;
            case AiDifficulty::Senna:  return 0.96f;
            default:                   return 0.68f;
        }
    }

    AiDriverProfile AiDriver::BuildProfile(const AiDriverSettings& settings)
    {
        // Pace and racecraft before applying individual skill and aggression.
        static constexpr AiDriverProfile presets[5] =
        {
            // grip  brake  accel  reaction throttle trail steer  wander attack defend braking bonus
            { 0.80f,  0.82f, 0.90f, 0.18f, 0.86f, 0.50f, 0.84f, 0.14f, 0.35f, 0.10f, 0.000f }, // Rookie
            { 0.86f,  0.87f, 0.95f, 0.13f, 0.92f, 0.68f, 0.91f, 0.08f, 0.55f, 0.35f, 0.015f }, // Club
            { 0.915f, 0.91f, 1.00f, 0.09f, 0.97f, 0.84f, 0.96f, 0.04f, 0.75f, 0.65f, 0.030f }, // Pro
            { 0.945f, 0.94f, 1.00f, 0.06f, 1.00f, 0.93f, 0.99f, 0.01f, 0.88f, 0.85f, 0.040f }, // Expert
            { 0.965f, 0.96f, 1.00f, 0.04f, 1.00f, 0.98f, 1.00f, 0.00f, 0.96f, 0.95f, 0.045f }  // Senna
        };
        // Above about 0.97 of the grip the tires overheat. The first lap is no
        // quicker and every lap after it is slower.

        const uint32_t tier = clamp<uint32_t>(static_cast<uint32_t>(settings.difficulty), 0u, 4u);
        AiDriverProfile profile = presets[tier];

        // Allow skill to nudge pace within a tier without breaking tier identity
        const float default_skill = AiDifficultyDefaultSkill(static_cast<AiDifficulty>(tier));
        const float skill_delta   = clamp(settings.skill - default_skill, -0.20f, 0.20f);
        profile.corner_grip_use   = clamp(profile.corner_grip_use + skill_delta * 0.18f, 0.70f, 0.99f);
        profile.brake_use         = clamp(profile.brake_use + skill_delta * 0.16f, 0.75f, 1.00f);
        profile.accel_use         = clamp(profile.accel_use + skill_delta * 0.20f, 0.75f, 1.00f);
        profile.steer_precision   = clamp(profile.steer_precision + skill_delta * 0.25f, 0.65f, 1.00f);

        // Blend aggression onto racecraft parameters
        const float agg           = clamp(settings.aggression, 0.0f, 1.0f);
        profile.overtake_boldness = clamp(0.35f * profile.overtake_boldness + 0.65f * agg, 0.10f, 1.00f);
        profile.defense_strength  = clamp(profile.defense_strength * (0.5f + 0.7f * agg), 0.0f, 1.00f);
        profile.pass_clearance    = clamp(1.45f - 0.55f * profile.overtake_boldness, 0.90f, 1.45f);
        profile.follow_headway_s  = clamp(0.52f - 0.28f * profile.overtake_boldness, 0.24f, 0.52f);
        profile.lane_change_rate  = clamp(2.8f + 2.0f * profile.overtake_boldness, 2.8f, 4.8f);
        profile.late_brake_bonus  = clamp(profile.late_brake_bonus * (0.5f + 0.8f * agg), 0.0f, 0.09f);

        return profile;
    }

    void AiDriver::CarModel::Seed(Physics* physics)
    {
        car::Simulation* simulation = physics ? CarPhysics::Get(*physics).GetVehicleSimulation() : nullptr;
        if (!simulation)
        {
            return;
        }
        const car::car_preset& spec = simulation->get_spec();
        length = max(spec.length, 1.0f);
        width  = max(spec.width, 0.5f);
        if (spec.mass > 100.0f)
        {
            mass = spec.mass;
        }

        // Downforce & ground-effect prior
        const float base_lift = -(spec.lift_coeff_front + spec.lift_coeff_rear);
        const float ge_scale  = spec.ground_effect_enabled ? clamp(1.0f + (spec.ground_effect_multiplier - 1.0f) * 0.45f, 1.0f, 1.6f) : 1.0f;
        aero_prior            = clamp(0.5f * 1.225f * base_lift * ge_scale * spec.frontal_area / (mass * gravity), -5e-5f, 6e-4f);
        aero                  = aero_prior;
        drag_coeff_mass       = clamp(0.5f * 1.225f * max(spec.drag_coeff, 0.15f) * max(spec.frontal_area, 0.8f) / mass, 5e-5f, 5e-3f);
        rolling_decel         = clamp(max(spec.rolling_resistance, 0.008f) * gravity, 0.05f, 0.5f);

        // Tire grip, longitudinal ratio, and braking capability
        grip_lateral      = clamp(spec.tire_friction * max(fabsf(spec.lat_D), 0.5f) * 0.86f, 0.5f, 2.5f) * gravity;
        long_ratio        = clamp(fabsf(spec.long_D) / max(fabsf(spec.lat_D), 0.1f), 0.75f, 1.35f);
        const float shape = max(spec.long_C, 1.05f);
        peak_slip         = clamp(tanf(pi / (2.0f * shape)) / max(spec.long_B, 1.0f), 0.04f, 0.30f);

        // Realistic initial brake efficiency from brake hardware vs tire peak force (accounts for ABS & pitch load transfer)
        brake_decel                  = spec.brake_force > 100.0f ? spec.brake_force / mass : grip_lateral * long_ratio;
        const float max_tire_brake_n = mass * grip_lateral * long_ratio;
        const float hardware_ratio   = spec.brake_force > 100.0f ? clamp(spec.brake_force / max(max_tire_brake_n, 1000.0f), 0.45f, 1.0f) : 0.90f;
        const float susp_brake_scale = spec.suspension_height > 0.65f ? 0.54f : 0.77f;
        brake_efficiency             = clamp(hardware_ratio * susp_brake_scale, 0.42f, 0.77f);
        balance                      = 0.88f;

        // Peak torque and peak power occur at different engine speeds.
        // Use the same torque normalization as the simulation's engine map.
        float power = max(spec.engine_peak_torque, 100.0f) * max(spec.engine_peak_torque_rpm, 3500.0f);
        if (spec.engine_map_count >= 2 && spec.engine_map_count <= 16)
        {
            float peak_torque = 1.0f;
            float peak_power = 0.0f;
            for (int i = 0; i < spec.engine_map_count; ++i)
            {
                peak_torque = max(peak_torque, spec.engine_map_torque[i]);
                peak_power = max(peak_power, spec.engine_map_torque[i] * spec.engine_map_rpm[i]);
            }
            power = peak_power * spec.engine_peak_torque / peak_torque;
        }
        const float ice_w      = power * (2.0f * pi / 60.0f) * 0.92f;
        const float motor_w    = max(spec.electric_motor_power_kw, 0.0f) * 1000.0f * 0.92f;
        peak_power_w           = clamp(ice_w + motor_w, 40000.0f, 1500000.0f);
        const int drive        = simulation->active_drivetrain();
        is_awd                 = drive == 2;
        traction_ratio         = is_awd ? 0.95f : (drive == 0 ? 0.68f : 0.55f);

        // Analytical rollover threshold so tall long-travel vehicles (UTVs/SUVs) never tip on lap 1
        const float half_track = max(spec.track_front, width * 0.75f) * 0.5f;
        const auto ride        = simulation->design_ride_pose();
        const float cg_height  = clamp(ride.ground_height(spec.center_of_mass_y, spec.center_of_mass_z), 0.30f, 1.60f);
        const float tall_soft  = spec.suspension_height > 0.65f ? 0.72f : 0.88f;
        roll_limit             = clamp(tall_soft * (half_track / cg_height) * gravity, 6.5f, 30.0f);

        // Steering rack & tire relaxation dynamics for lead compensation
        steering_rate     = clamp(spec.steering_rate, 0.6f, 5.0f);
        relaxation_length = clamp(spec.tire_relaxation_length, 0.1f, 1.0f);
        drs_available     = spec.drs_enabled;
    }

    void AiDriver::CarModel::Measure(Physics* physics, float delta_time, float speed, bool on_road)
    {
        float peak_lateral      = 0.0f;
        float peak_longitudinal = 0.0f;
        float load              = 0.0f;
        uint32_t grounded       = 0;
        float front_used = 0.0f, front_peak = 0.0f, rear_used = 0.0f, rear_peak = 0.0f, front_lateral = 0.0f, rear_lateral = 0.0f;
        const auto* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
        float response_sum = 0.0f;
        for (uint32_t w = 0; w < wheel_count; w++)
        {
            const WheelIndex wheel = static_cast<WheelIndex>(w);
            const float peak       = CarPhysics::Get(*physics).GetWheelPeakLateralForce(wheel);
            const float used       = CarPhysics::Get(*physics).GetWheelFrictionUse(wheel) * peak;
            const float lateral    = fabsf(CarPhysics::Get(*physics).GetWheelLateralForce(wheel));
            if (wheel == WheelIndex::FrontLeft || wheel == WheelIndex::FrontRight)
            {
                front_used    += used;
                front_peak    += peak;
                front_lateral += lateral;
                if (simulation)
                {
                    const int index = wheel == WheelIndex::FrontLeft ? car::front_left : car::front_right;
                    response_sum += peak * simulation->get_wheel_state(index).lateral_response_m;
                }
            }
            else
            {
                rear_used    += used;
                rear_peak    += peak;
                rear_lateral += lateral;
            }
            if (CarPhysics::Get(*physics).GetWheelTireLoad(wheel) > 50.0f)
            {
                grounded++;
                load              += CarPhysics::Get(*physics).GetWheelTireLoad(wheel);
                peak_lateral      += peak;
                peak_longitudinal += CarPhysics::Get(*physics).GetWheelPeakLongitudinalForce(wheel);
            }
        }
        const float smoothing = min(1.0f, delta_time / 0.08f);
        // The loaded front tire dominates the response during a reversal.
        // Preserve the last estimate if both tires leave the road.
        if (front_peak > 1.0f && response_sum > 0.0f)
            relaxation_length += (response_sum / front_peak - relaxation_length) * smoothing;
        front_use            += ((front_peak > 1.0f ? front_used / front_peak : 0.0f) - front_use) * smoothing;
        rear_use             += ((rear_peak > 1.0f ? rear_used / rear_peak : 0.0f) - rear_use) * smoothing;
        lateral_use          += (max(front_peak > 1.0f ? front_lateral / front_peak : 0.0f, rear_peak > 1.0f ? rear_lateral / rear_peak : 0.0f) - lateral_use) * smoothing;
        if (grounded < 4 || !on_road || peak_lateral <= 0.0f)
        {
            return;
        }

        if (fabsf(speed) < 0.3f)
        {
            mass += (load / gravity - mass) * min(1.0f, delta_time * 2.0f);
        }

        // Exponentially forgetting weighted least squares of tire grip vs v^2 (downforce + tire temp adaptation)
        const float forget = expf(-delta_time / 35.0f);
        const float x      = speed * speed;
        // Remove the tire speed effect before inferring downforce and brake capacity.
        const float nominal_peak = peak_lateral / car::lateral_speed_factor(speed);
        const float y      = nominal_peak / mass;
        fit_weight         = fit_weight * forget + delta_time;
        fit_x              = fit_x * forget + delta_time * x;
        fit_y              = fit_y * forget + delta_time * y;
        fit_xx             = fit_xx * forget + delta_time * x * x;
        fit_xy             = fit_xy * forget + delta_time * x * y;
        long_ratio        += (clamp(peak_longitudinal / (car::longitudinal_speed_factor(speed) * nominal_peak), 0.55f, 2.0f) - long_ratio) * min(1.0f, delta_time);
        SolveFit();
    }

    void AiDriver::CarModel::SolveFit()
    {
        const float reference = 2500.0f;
        const float prior     = max(fit_weight, 0.05f) * reference * reference * 0.05f;
        const float a11       = fit_weight;
        const float a12       = fit_x;
        const float a22       = fit_xx + prior;
        const float r1        = fit_y;
        const float r2        = fit_xy + prior * grip_lateral * aero_prior;
        const float det       = a11 * a22 - a12 * a12;
        if (a11 < 0.05f || fabsf(det) < 1e-9f * a22)
        {
            return;
        }
        const float intercept = (r1 * a22 - a12 * r2) / det;
        const float slope     = (a11 * r2 - a12 * r1) / det;
        if (intercept > 2.0f && intercept < 40.0f)
        {
            grip_lateral = intercept;
            aero         = clamp(slope / intercept, -5e-5f, 6e-4f);
        }
    }

    float AiDriver::CarModel::CorneringLimit(float speed) const
    {
        return min(grip_lateral * balance * car::lateral_speed_factor(speed) * (1.0f + aero * speed * speed), roll_limit);
    }

    float AiDriver::CarModel::LowGripFactor() const
    {
        // Use the measured surface grip without downforce. A fast car will
        // lose that downforce during the very stop we are planning.
        return clamp((0.92f * gravity - grip_lateral * balance) / (0.25f * gravity), 0.0f, 1.0f);
    }

    float AiDriver::CarModel::BrakingLimit(float speed) const
    {
        return min(brake_decel, grip_lateral * long_ratio * car::longitudinal_speed_factor(speed) * brake_efficiency * (1.0f + aero * speed * speed));
    }

    float AiDriver::CarModel::AeroDragDecel(float speed) const
    {
        return drag_coeff_mass * speed * speed + rolling_decel;
    }

    float AiDriver::CarModel::AccelLimit(float speed, float traction) const
    {
        const float power_accel    = peak_power_w / (mass * max(speed, 8.0f));
        const float traction_accel = grip_lateral * long_ratio * car::longitudinal_speed_factor(speed) * traction_ratio * (1.0f + aero * speed * speed);
        // Cornering consumes tire force, not engine power. At high speed
        // the engine may already be delivering less than the tires can take.
        return max(min(power_accel, traction_accel * traction) - AeroDragDecel(speed), 0.0f);
    }

    float AiDriver::CarModel::Key() const
    {
        return CorneringLimit(30.0f) + BrakingLimit(30.0f) + aero * 1e4f + roll_limit * 0.25f;
    }

    AiDriver::AiDriver(shared_ptr<RacingLine> line, const AiDriverSettings& settings) : m_line(move(line)), m_settings(settings)
    {
        m_settings.skill      = clamp(m_settings.skill, 0.0f, 1.0f);
        m_settings.aggression = clamp(m_settings.aggression, 0.0f, 1.0f);
        m_settings.max_speed  = clamp(m_settings.max_speed, 5.0f, 150.0f);
        m_profile             = BuildProfile(m_settings);
    }

    AiDriver::~AiDriver()
    {
        PhysicsWorld::RemoveCollisionInterest(this);
        if (m_trace)
        {
            fclose(m_trace);
        }
    }

    void AiDriver::SetDifficulty(AiDifficulty difficulty)
    {
        m_settings.difficulty = difficulty;
        m_settings.skill      = AiDifficultyDefaultSkill(difficulty);
        m_settings.aggression = AiDifficultyDefaultAggression(difficulty);
        m_profile             = BuildProfile(m_settings);
        if (!m_plan.empty())
        {
            BuildPlan();
        }
    }

    void AiDriver::ApplySettings(const AiDriverSettings& settings)
    {
        m_settings            = settings;
        m_settings.skill      = clamp(m_settings.skill, 0.0f, 1.0f);
        m_settings.aggression = clamp(m_settings.aggression, 0.0f, 1.0f);
        m_settings.max_speed  = clamp(m_settings.max_speed, 5.0f, 150.0f);
        m_profile             = BuildProfile(m_settings);
        if (!m_plan.empty())
        {
            BuildPlan();
        }
    }

    Physics* AiDriver::GetPhysics() const
    {
        Entity* vehicle = m_car ? m_car->GetRootEntity() : nullptr;
        return vehicle ? vehicle->GetComponent<Physics>() : nullptr;
    }

    void AiDriver::Possess(Car* car)
    {
        m_car  = car;
        m_name = car->GetDisplayName();
        m_seed = static_cast<uint32_t>(car->GetRootEntity() ? (car->GetRootEntity()->GetObjectId() & 0xffffffffu) : 1u);

        Physics* physics                 = GetPhysics();
        m_handback.externally_controlled = car->IsExternallyControlled();
        car->SetExternallyControlled(true);
        if (physics)
        {
            m_handback.manual_transmission = CarPhysics::Get(*physics).GetManualTransmission();
            m_handback.brake_reverse       = CarPhysics::Get(*physics).GetVehicleBrakeReverseEnabled();
            m_handback.abs                 = CarPhysics::Get(*physics).GetAbsEnabled();
            m_handback.tc                  = CarPhysics::Get(*physics).GetTcEnabled();
            m_handback.drs_active          = CarPhysics::Get(*physics).GetDrsActive();
            CarPhysics::Get(*physics).SetManualTransmission(false);
            CarPhysics::Get(*physics).SetVehicleBrakeReverseEnabled(false);
            if (car::Simulation* simulation = CarPhysics::Get(*physics).GetVehicleSimulation())
            {
                const auto& spec = simulation->get_spec();
                m_handback.assists = spec.assists;
                m_handback.yaw_control = spec.yaw_control_enabled;
                simulation->set_abs_level(3);
                simulation->set_tc_level(3);
                simulation->set_stability_level(5);
                simulation->set_steering_level(0);
            }
        }

        m_model = CarModel();
        m_model.Seed(physics);
        m_traffic_sources.clear();
        if (m_line->HasTraffic())
        {
            for (Entity* entity : World::GetEntities())
                if (entity && entity->GetComponent<Traffic>())
                    m_traffic_sources.push_back(entity->GetObjectId());
        }
        m_plan.assign(m_line->GetCount(), Plan());
        m_stats = AiDriverStats();
        m_profile = BuildProfile(m_settings);
        BuildPlan();

        Entity* vehicle = car->GetRootEntity();
        const RacingLine::Projection projection = m_line->Project(vehicle->GetPosition(), 0, true);
        const RacingLine::Point& point          = m_line->GetPoint(projection.index);
        const bool on_road                      = projection.center_offset > -point.room_left - 2.0f && projection.center_offset < point.room_right + 2.0f;
        const bool facing                       = planar_direction(vehicle->GetForward()).Dot(m_line->DirectionAt(projection.index)) > 0.3f;
        PlaceOnLine(projection.index);
        if (on_road && facing)
        {
            m_distance      = projection.distance;
            m_line_error    = projection.line_error;
            m_center_offset = projection.center_offset;
            m_pass_offset   = projection.line_error;
            m_pass_target   = m_line->HasTraffic() ? 0.0f : projection.line_error;
            // Hold grid lane briefly off the line so rows launch cleanly side-by-side without piling into one lane
            m_pass_commit   = !m_line->HasTraffic() && m_settings.launch_delay > 0.0f ? 1.8f : 0.0f;
        }
        else
        {
            m_car->PlaceAt(point.position, Quaternion::FromLookRotation(m_line->DirectionAt(projection.index), Vector3::Up));
        }

        m_hold_time  = m_settings.launch_delay;
        m_race_clock = 0.0f;
        m_timing     = min(m_distance, m_line->GetLength() - m_distance) < 10.0f;
        if (m_settings.verbose && !m_trace)
        {
            fopen_s(&m_trace, "ai_driver_trace.csv", "w");
            if (m_trace)
            {
                fprintf(m_trace, "time,lap,distance,speed,target,plan,line_error,curvature,feedforward,steer,throttle,brake,front_use,rear_use,lateral_use,body_slip,lateral_accel,long_accel,oversteer,wide,gear,clearance,edge,pass_offset,pass_target,pass_rate,lateral_speed,center_offset,brake_capacity,needed_decel,lateral_limit,follow_speed,applied_steer,road_lateral_speed\n");
            }
        }
        SP_LOG_INFO("ai_driver %s [%s]: taking over at %.0f m%s, mass %.0f kg, grip %.2f g, roll %.2f g, ideal lap %.2f s",
            m_name.c_str(), AiDifficultyDisplayName(m_settings.difficulty), m_distance, on_road && facing ? "" : " (placed on the line)",
            m_model.mass, m_model.grip_lateral / gravity, m_model.roll_limit / gravity, m_stats.ideal_lap);
    }

    void AiDriver::Release()
    {
        PhysicsWorld::RemoveCollisionInterest(this);
        if (!m_car)
        {
            return;
        }
        m_car->SetThrottle(0.0f);
        m_car->SetBrake(0.0f);
        m_car->SetSteering(0.0f);
        m_car->SetHandbrake(0.0f);
        if (Physics* physics = GetPhysics())
        {
            CarPhysics::Get(*physics).SetManualTransmission(m_handback.manual_transmission);
            CarPhysics::Get(*physics).SetVehicleBrakeReverseEnabled(m_handback.brake_reverse);
            CarPhysics::Get(*physics).SetAbsEnabled(m_handback.abs);
            CarPhysics::Get(*physics).SetTcEnabled(m_handback.tc);
            CarPhysics::Get(*physics).SetDrsActive(m_handback.drs_active);
            if (car::Simulation* simulation = CarPhysics::Get(*physics).GetVehicleSimulation())
            {
                simulation->set_stability_level(0);
                auto& spec = simulation->get_spec();
                spec.assists = m_handback.assists;
                spec.yaw_control_enabled = m_handback.yaw_control;
            }
        }
        m_car->SetExternallyControlled(m_handback.externally_controlled);
        SP_LOG_INFO("ai_driver %s: handing the car back after %u laps", m_name.c_str(), m_stats.lap);
        m_car = nullptr;
    }

    float AiDriver::SpeedAt(float distance) const
    {
        float fraction = 0.0f;
        const size_t i = m_line->IndexAt(distance, fraction);
        return m_plan[i].speed + (m_plan[m_line->Wrap(static_cast<int64_t>(i) + 1)].speed - m_plan[i].speed) * fraction;
    }

    void AiDriver::BuildPlan()
    {
        // 3-pass minimum-time velocity profile:
        // Pass 1: Lateral cornering limit (peak curvature, downforce, banking, roll ceiling, learned grip scale)
        // Pass 2: Forward acceleration integration (powertrain + traction ellipse - aero drag - grade)
        // Pass 3: Backward trail-braking integration (braking ellipse + aero drag + grade)
        const size_t count     = m_plan.size();
        const bool closed      = m_line->IsClosed();
        const float grip_use   = m_profile.corner_grip_use;
        // Leave a reserve for ABS cycling and steering on a slippery road.
        const float brake_use  = m_profile.brake_use * (1.0f - 0.20f * m_model.LowGripFactor());
        const float accel_use  = m_profile.accel_use;

        // Pass 1: Cornering speed limit at every point
        for (size_t i = 0; i < count; i++)
        {
            const RacingLine::Point& point = m_line->GetPoint(i);
            Plan& plan                     = m_plan[i];
            const float signed_kappa       = fabsf(point.peak_curvature) > fabsf(point.curvature) ? point.peak_curvature : point.curvature;
            const float kappa              = max(fabsf(signed_kappa), 1e-5f);
            // Banking assists cornering when banking * signed_kappa > 0
            const float bank_assist        = gravity * point.banking * (signed_kappa >= 0.0f ? 1.0f : -1.0f);
            const float g0                 = m_model.grip_lateral * m_model.balance * grip_use * plan.grip_scale;
            // Solve v² k = g(v) (1 + aero v²) + bank. One correction
            // suffices outside the measured band where the factor is constant.
            auto corner_speed = [&](float grip)
            {
                const float room = kappa - grip * m_model.aero;
                return room > 1e-6f ? sqrtf(max(grip + bank_assist * 0.85f, 1.5f) / room) : m_settings.max_speed;
            };
            float speed = corner_speed(g0);
            for (int iteration = 0; iteration < 2; ++iteration)
                speed = corner_speed(g0 * car::lateral_speed_factor(speed));
            // Rollover ceiling (critical for tall off-road UTVs)
            const float roll_cap           = max(m_model.roll_limit * grip_use * plan.grip_scale + bank_assist * 0.6f, 1.5f);
            speed                          = min(speed, sqrtf(roll_cap / kappa));
            plan.speed                     = clamp(speed, 2.0f, m_settings.max_speed);
        }

        if (!closed)
        {
            m_plan[count - 1].speed = 0.0f;
        }

        // Pass 2: Forward acceleration pass (exact arrival speed into every corner)
        const size_t forward_steps = closed ? count * 2 : count - 1;
        for (size_t step_i = 0; step_i < forward_steps; step_i++)
        {
            const size_t i                 = step_i % count;
            const size_t next_i            = m_line->Wrap(static_cast<int64_t>(i) + 1);
            const RacingLine::Point& point = m_line->GetPoint(i);
            const float v                  = m_plan[i].speed;
            const float grip               = max(m_model.CorneringLimit(v) * m_plan[i].grip_scale, 1.0f);
            const float lat_req            = v * v * fabsf(point.curvature);
            const float lat_ratio          = min(lat_req / grip, 0.98f);
            const float ellipse            = sqrtf(max(1.0f - lat_ratio * lat_ratio, 0.05f));
            // On a straight nobody lifts, whatever the tier. The plan stays ahead of
            // the car there so the engine is the limit, not our estimate of it.
            const float straight           = clamp(1.0f - lat_ratio / 0.45f, 0.0f, 1.0f);
            const float a_drive            = m_model.AccelLimit(v, ellipse) * lerp(accel_use, 1.12f, straight) + 0.6f * straight;
            const float a_avail            = max(a_drive - gravity * point.grade, 0.6f * straight);
            const float v_reach            = sqrtf(v * v + 2.0f * a_avail * point.step);
            m_plan[next_i].speed           = min(m_plan[next_i].speed, v_reach);
        }

        // Pass 3: Backward trail-braking pass (exact braking zones with friction ellipse + aero drag + grade)
        const size_t backward_steps = closed ? count * 2 : count;
        for (size_t pass = 0; pass < backward_steps; pass++)
        {
            const size_t i                 = count - 1 - (pass % count);
            const RacingLine::Point& point = m_line->GetPoint(i);
            Plan& plan                     = m_plan[i];
            const Plan& next               = m_plan[m_line->Wrap(static_cast<int64_t>(i) + 1)];
            const float v_next             = next.speed;
            const float grip               = max(m_model.CorneringLimit(v_next) * plan.grip_scale, 1.0f);
            const float lat_ratio          = min(v_next * v_next * fabsf(point.curvature) / grip, 0.97f);
            // Trail braking: higher tiers use more of the combined friction ellipse into the apex
            const float trail_ellipse      = sqrtf(max(1.0f - lat_ratio * lat_ratio, 0.04f));
            const float ellipse_scale      = 0.91f + 0.08f * m_profile.trail_brake_blend - 0.22f * lat_ratio * lat_ratio;
            const float brake_tire         = m_model.BrakingLimit(v_next) * brake_use * trail_ellipse * ellipse_scale;
            const float decel              = max(brake_tire + m_model.AeroDragDecel(v_next) + gravity * point.grade, 0.8f);
            plan.speed                     = min(plan.speed, sqrtf(v_next * v_next + 2.0f * decel * point.step));
        }

        m_plan_key          = m_model.Key();
        m_stats.cornering_g = m_model.CorneringLimit(30.0f) * grip_use / gravity;
        m_stats.braking_g   = m_model.BrakingLimit(30.0f) * brake_use / gravity;

        m_stats.ideal_lap = 0.0f;
        for (size_t i = 0; i + (closed ? 0 : 1) < count; i++)
        {
            const float speed  = (m_plan[i].speed + m_plan[m_line->Wrap(static_cast<int64_t>(i) + 1)].speed) * 0.5f;
            m_stats.ideal_lap += m_line->GetPoint(i).step / max(speed, 1.0f);
        }
    }

    // Both local recovery and the last validated checkpoint must leave
    // space for cars already there and cars approaching at racing speed.
    bool AiDriver::IsRecoveryClear(const Car* car, const Vector3& candidate)
    {
        for (Car* other : Car::GetAll())
        {
            Entity* root = other && other != car ? other->GetRootEntity() : nullptr;
            if (!root || !root->IsActive())
                continue;

            // Distant traffic moves on splines with its rigid body asleep.
            Physics* body = root->GetComponent<Physics>();
            Vector3 velocity = body ? body->GetLinearVelocity() : Vector3::Zero;
            if (!body || !CarPhysics::Get(*body).IsVehicleSimulationActive() || !velocity.IsFinite())
                velocity = root->GetForward() * traffic_pace;
            const Vector3 relative = root->GetPosition() - candidate;
            const float time       = clamp(-relative.Dot(velocity) / max(velocity.LengthSquared(), 0.01f), 0.0f, 2.0f);
            if ((relative + velocity * time).LengthSquared() < 12.0f * 12.0f)
                return false;
        }
        return true;
    }

    void AiDriver::RecoverAt(size_t index)
    {
        if (!m_car || !m_line || index >= m_line->GetCount())
            return;
        PlaceOnLine(index);
        m_stats.finished = false;
        m_stats.following = false;
        m_car->PlaceAt(m_line->GetPoint(index).position, Quaternion::FromLookRotation(m_line->DirectionAt(index), Vector3::Up));
        ++m_stats.resets;
    }

    void AiDriver::PlaceOnLine(size_t index)
    {
        m_index               = index;
        m_distance            = m_line->GetPoint(index).distance;
        m_line_error          = 0.0f;
        m_center_offset       = m_line->GetPoint(index).offset;
        m_steering            = 0.0f;
        m_throttle            = 0.0f;
        m_brake               = 0.0f;
        m_stuck_time          = 0.0f;
        m_upside_time         = 0.0f;
        m_wrong_way_time      = 0.0f;
        m_recovery_retry_time = 0.0f;
        m_previous_speed      = 0.0f;
        m_yaw_rate            = 0.0f;
        m_decel               = 0.0f;
        m_accel               = 0.0f;
        m_saturated_time      = 0.0f;
        m_brake_limit         = 1.0f;
        m_pass_target         = 0.0f;
        m_pass_offset         = 0.0f;
        m_pass_rate           = 0.0f;
        m_pass_commit         = 0.0f;
        m_defend_commit       = 0.0f;
        m_defend_cooldown     = 0.0f;
        m_attack_bonus        = 0.0f;
        m_pass_car            = nullptr;
        m_blocker             = Blocker();
        m_obstacle_gap        = 1000.0f;
        m_obstacle_time       = 0.0f;
        m_corridor_speed      = m_settings.max_speed;
    }

    float AiDriver::LeadDeceleration(const Car* car, float speed) const
    {
        if (const AiDriver* driver = car->GetAiDriver())
            return driver->m_brake > 0.05f ? clamp(driver->m_decel, 0.0f, 16.0f) : 0.0f;
        if (Physics* body = car->GetRootEntity()->GetComponent<Physics>(); body && CarPhysics::Get(*body).IsVehicleSimulationActive())
            return CarPhysics::Get(*body).GetVehicleBrake() * m_model.BrakingLimit(speed);
        return 0.0f;
    }

    float AiDriver::ObstacleGap(float offset, float speed, float minimum_reach) const
    {
        const float stopping = speed * speed / max(m_model.BrakingLimit(speed), 1.0f) + speed + 15.0f;
        const float reach = min(max(stopping, minimum_reach), 180.0f);
        for (float ahead = 0.0f; ahead < reach; ahead += 5.0f)
        {
            float blend_a = 0.0f, blend_b = 0.0f;
            const size_t ai    = m_line->IndexAt(m_distance + ahead, blend_a);
            const size_t bi    = m_line->IndexAt(m_distance + ahead + 5.0f, blend_b);
            const auto& a      = m_line->GetPoint(ai);
            const auto& b      = m_line->GetPoint(bi);
            const auto& a_next = m_line->GetPoint(m_line->Wrap(static_cast<int64_t>(ai) + 1));
            const auto& b_next = m_line->GetPoint(m_line->Wrap(static_cast<int64_t>(bi) + 1));
            const Vector3 from    = Vector3::Lerp(a.position, a_next.position, blend_a) + a.line_right * offset + Vector3::Up * 0.6f;
            const Vector3 to      = Vector3::Lerp(b.position, b_next.position, blend_b) + b.line_right * offset + Vector3::Up * 0.6f;
            const Vector3 segment = to - from;
            if (segment.LengthSquared() < 0.01f)
            {
                continue;
            }
            PhysicsRaycastHit hit;
            if (PhysicsWorld::BoxCastStatic(from, segment, Vector3(m_model.width * 0.5f + 0.2f, 0.25f, 0.1f), segment.Length(), hit) && hit.normal.y < 0.65f)
            {
                return max(0.0f, ahead + hit.distance - m_model.length * 0.5f);
            }
        }
        return 1000.0f;
    }

    void AiDriver::WatchTrafficRace(float delta_time, float speed, float plan_speed)
    {
        const Vector3 position      = m_car->GetRootEntity()->GetPosition();
        const float track_length    = m_line->GetLength();
        const float my_half_w       = m_model.width * 0.5f;
        const float my_half_l       = m_model.length * 0.5f;
        // Keep a clean margin inside kerbs so overtaking lanes clear gantry pillars and trackside barriers
        const float edge_clearance  = max(my_half_w + 1.65f, 2.65f);
        const RacingLine::Point& here = m_line->GetPoint(m_index);

        struct Rival
        {
            float along            = 0.0f; // center-to-center distance along line
            float lateral          = 0.0f; // right of racing line
            float speed            = 0.0f; // along line
            float lateral_speed    = 0.0f;
            float intended_lateral = 0.0f;
            float half_w           = 1.0f;
            float half_l           = 2.3f;
            size_t index           = 0;
            const Car* car         = nullptr;
        };

        const float sight = max(traffic_range, speed * speed / max(m_model.BrakingLimit(speed) * 1.35f, 2.0f) + 20.0f);
        vector<Rival> rivals;
        unordered_map<const Car*, TrafficCar> seen;
        for (Car* other : Car::GetAll())
        {
            Entity* root = other && other != m_car ? other->GetRootEntity() : nullptr;
            if (!root || !root->IsActive())
            {
                continue;
            }
            const Vector3 at = root->GetPosition();
            if (Vector3::DistanceSquared(at, position) > sight * sight)
            {
                continue;
            }

            TrafficCar track = { at, Vector3::Zero, m_index, 0.0f, false };
            const auto known = m_traffic.find(other);
            if (known != m_traffic.end())
            {
                const Vector3 measured = (at - known->second.position) / max(delta_time, 1e-4f);
                track.velocity         = measured.Length() < 110.0f ? known->second.velocity + (measured - known->second.velocity) * min(1.0f, delta_time / 0.15f) : known->second.velocity;
                track.last_along       = known->second.last_along;
                track.was_ahead        = known->second.was_ahead;
            }

            RacingLine::Projection projection = m_line->Project(at, known != m_traffic.end() ? known->second.index : m_index, known == m_traffic.end());
            track.index = projection.index;
            float other_half_w = 1.0f;
            float other_half_l = 2.35f;
            if (Physics* body = root->GetComponent<Physics>(); body && CarPhysics::Get(*body).IsVehicleSimulationActive())
            {
                const Vector3 velocity = body->GetLinearVelocity();
                if (velocity.IsFinite())
                    track.velocity = velocity;
                if (const car::Simulation* sim = CarPhysics::Get(*body).GetVehicleSimulation())
                {
                    other_half_w = max(sim->get_spec().width * 0.5f, 0.7f);
                    other_half_l = max(sim->get_spec().length * 0.5f, 1.5f);
                }
            }

            float along = projection.distance - m_distance;
            if (m_line->IsClosed() && fabsf(along) > track_length * 0.5f)
            {
                along -= copysignf(track_length, along);
            }

            const RacingLine::Point& point = m_line->GetPoint(projection.index);
            const bool on_track = projection.center_offset > -point.room_left - 2.5f && projection.center_offset < point.room_right + 2.5f
                && fabsf(at.y - point.position.y) < 4.5f
                && (m_line->IsClosed() || fabsf((at - point.position).Dot(point.direction)) < point.step + 4.0f);

            // Track completed clean overtakes
            if (on_track && m_race_clock > 3.0f && speed > 6.0f)
            {
                if (track.was_ahead && along < -my_half_l - other_half_l && fabsf(along - track.last_along) < 40.0f)
                {
                    m_stats.overtakes++;
                    track.was_ahead = false;
                }
                else if (along > my_half_l + other_half_l && along < 80.0f)
                {
                    track.was_ahead = true;
                }
            }
            track.last_along = along;
            seen[other]      = track;

            if (on_track && along > -55.0f && along < sight)
            {
                float intended = projection.line_error;
                if (const AiDriver* driver = other->GetAiDriver(); driver && driver->m_line->GetTrackEntityId() == m_line->GetTrackEntityId())
                {
                    intended = driver->m_pass_target;
                }
                const float along_speed = track.velocity.Dot(m_line->DirectionAt(projection.index));
                const float lat_speed   = track.velocity.Dot(point.line_right);
                rivals.push_back({ along, projection.line_error, along_speed, lat_speed, intended, other_half_w, other_half_l, projection.index, other });
            }
        }
        m_traffic         = move(seen);
        m_pass_commit     = max(m_pass_commit - delta_time, 0.0f);
        m_defend_commit   = max(m_defend_commit - delta_time, 0.0f);
        m_defend_cooldown = max(m_defend_cooldown - delta_time, 0.0f);
        m_attack_bonus    = max(m_attack_bonus - delta_time * 0.25f, 0.0f);

        // Local drivable offset bounds (relative to racing line) and short corridor lookahead
        const float local_min = min(0.0f, -here.room_left + edge_clearance - here.offset);
        const float local_max = max(0.0f, here.room_right - edge_clearance - here.offset);

        float corridor_min = local_min;
        float corridor_max = local_max;
        const float look_dist = clamp(speed * 2.0f, 18.0f, 85.0f);
        for (float d = 6.0f; d <= look_dist; d += 6.0f)
        {
            float frac = 0.0f;
            const auto& pt = m_line->GetPoint(m_line->IndexAt(m_distance + d, frac));
            corridor_min   = max(corridor_min, min(0.0f, -pt.room_left + edge_clearance - pt.offset));
            corridor_max   = min(corridor_max, max(0.0f, pt.room_right - edge_clearance - pt.offset));
        }

        // Side-by-side racing room: never squeeze or turn into an overlapping rival
        float side_min = local_min;
        float side_max = local_max;
        bool side_by_side = false;
        const float side_gap = m_profile.pass_clearance;
        for (const Rival& r : rivals)
        {
            // Hold a side before the noses overlap. During a turn-in there
            // may already be lateral speed that the rack cannot undo in time.
            const float closing = r.along > 0.0f ? speed - r.speed : r.speed - speed;
            const float overlap = my_half_l + r.half_l + 2.0f + clamp(closing * 1.1f, 0.0f, 12.0f);
            if (fabsf(r.along) >= overlap || fabsf(r.lateral - m_line_error) < 0.8f * (my_half_w + r.half_w))
                continue;

            side_by_side = true;
            const float sep = my_half_w + r.half_w + side_gap;
            // Spend some of the preferred side clearance before pushing
            // the outside car past the usable width at the next apex.
            const float give = max(0.0f, side_gap - 0.4f);
            const float drift = clamp(r.lateral_speed * 0.35f, -0.8f, 0.8f);
            // The inside car must make space too. Leave a lane through
            // the next apex before the outside car runs out of road.
            if (r.lateral < m_line_error)
            {
                const float room = max(corridor_min, r.lateral + max(0.0f, drift)) + sep;
                side_min = max(side_min, room - clamp(room - corridor_max, 0.0f, give));
            }
            else
            {
                const float room = min(corridor_max, r.lateral + min(0.0f, drift)) - sep;
                side_max = min(side_max, room + clamp(corridor_min - room, 0.0f, give));
            }
        }
        if (side_min > side_max)
        {
            const float mid = clamp((side_min + side_max) * 0.5f, local_min, local_max);
            side_min = side_max = mid;
        }

        // Build candidate lateral offsets across the full drivable track width
        vector<float> candidates;
        candidates.reserve(24);
        auto add_candidate = [&](float offset)
        {
            const float clamped = clamp(offset, side_min, side_max);
            for (float existing : candidates)
            {
                if (fabsf(existing - clamped) < 0.35f)
                {
                    return;
                }
            }
            candidates.push_back(clamped);
        };

        add_candidate(0.0f);
        add_candidate(m_pass_target);
        add_candidate(m_line_error);

        // Inside & outside lines of upcoming/current corner
        const float corner_dir = here.corner_direction;
        if (corner_dir != 0.0f)
        {
            const float inside_edge  = corner_dir > 0.0f ? corridor_max : corridor_min;
            const float outside_edge = corner_dir > 0.0f ? corridor_min : corridor_max;
            add_candidate(inside_edge);
            add_candidate(inside_edge * 0.6f);
            add_candidate(outside_edge * 0.7f);
        }

        // Tight overtaking lanes beside every rival ahead
        const float pass_scan = clamp(speed * 3.0f, 55.0f, 150.0f);
        for (const Rival& r : rivals)
        {
            if (r.along > -4.0f && r.along < pass_scan)
            {
                const float sep = my_half_w + r.half_w + m_profile.pass_clearance;
                add_candidate(r.lateral - sep);
                add_candidate(r.lateral + sep);
                add_candidate(r.lateral - sep - 1.2f);
                add_candidate(r.lateral + sep + 1.2f);
            }
        }

        // Uniform track-width lattice so 3-wide/multi-car packs always have a clear escape lane
        const float span = corridor_max - corridor_min;
        if (span > 2.0f)
        {
            for (int k = 0; k <= 6; k++)
            {
                add_candidate(corridor_min + span * (static_cast<float>(k) / 6.0f));
            }
        }

        // Check for a faster rival attacking from behind (for defensive line selection)
        const Rival* attacker_behind = nullptr;
        for (const Rival& r : rivals)
        {
            if (r.along < -my_half_l - r.half_l && r.along > -min(32.0f, 10.0f + 2.0f * (r.speed - speed)) && r.speed > speed + 0.6f)
            {
                if (!attacker_behind || r.along > attacker_behind->along)
                {
                    attacker_behind = &r;
                }
            }
        }

        // Identify closest slower rival ahead on our current line
        const Rival* primary_ahead = nullptr;
        for (const Rival& r : rivals)
        {
            if (r.along > 0.0f && r.along < pass_scan && r.speed < plan_speed + 2.0f)
            {
                if (fabsf(r.lateral - m_line_error) < my_half_w + r.half_w + 1.5f || fabsf(r.lateral) < my_half_w + r.half_w + 1.2f)
                {
                    if (!primary_ahead || r.along < primary_ahead->along)
                    {
                        primary_ahead = &r;
                    }
                }
            }
        }

        const bool approaching_corner = !here.in_corner && here.corner_distance > 5.0f && here.corner_distance < 120.0f && corner_dir != 0.0f;
        const bool in_grid_launch     = m_race_clock < 2.2f;
        // Use the same response for steering and traffic prediction. Subtract
        // the signed acceleration already needed to follow the bend from the
        // tire budget in each direction. Reserve time for steering and tire lag.
        const float available = m_model.CorneringLimit(speed) * m_profile.corner_grip_use;
        const float response  = 0.2f / m_model.steering_rate + 0.14f + m_model.relaxation_length / max(speed, 6.0f);
        const float bend = m_line->CurvatureAt(m_distance + max(speed, 0.0f) * (response + 0.6f));
        const float turn_load = clamp(speed * speed * fabsf(bend) / available, 0.0f, 1.0f);
        const float max_rate = (in_grid_launch ? min(1.6f, m_profile.lane_change_rate) : m_profile.lane_change_rate)
            * clamp(speed / 6.0f, 0.20f, 1.0f) * (1.0f - 0.6f * turn_load);
        auto advance_lane = [&](float& offset, float& rate, float target, float lateral, float dt)
        {
            const float remaining = target - offset;
            const float spare     = max(available - (remaining > 0.0f ? lateral : -lateral), 0.0f);
            const float frequency = min(1.0f / response, sqrtf(spare / max(fabsf(remaining), 0.01f)));
            // Moving to the outside is easy. Stopping that motion while
            // the car is loaded up takes the same grip needed for turn-in.
            const float stopping = max(available + (remaining > 0.0f ? lateral : -lateral), 0.0f);
            const float limit = min(max_rate, sqrtf(stopping * fabsf(remaining)));
            const float desired = clamp(0.5f * frequency * remaining, -limit, limit);
            const float accel     = (desired - rate) * (1.7f / response);
            rate   += clamp(accel, -max(available + lateral, 0.0f), max(available - lateral, 0.0f)) * dt;
            offset += rate * dt;
        };

        constexpr int steps = 12;
        constexpr float interval = 0.2f;
        float corner_lat[steps], left_limit[steps], right_limit[steps];
        for (int i = 0; i < steps; ++i)
        {
            const float distance = m_distance + speed * interval * i;
            const float pace = min(speed, SpeedAt(distance));
            corner_lat[i] = pace * pace * m_line->CurvatureAt(distance);
            float fraction = 0.0f;
            const auto& point = m_line->GetPoint(m_line->IndexAt(distance + speed * interval, fraction));
            left_limit[i]  = min(0.0f, -point.room_left + edge_clearance - point.offset);
            right_limit[i] = max(0.0f, point.room_right - edge_clearance - point.offset);
        }
        auto predict_lane = [&](float target)
        {
            array<float, steps + 1> path;
            float offset = m_line_error;
            float rate   = m_pass_rate;
            path[0] = offset;
            for (int i = 0; i < steps; ++i)
            {
                // Integrate faster than the shortest steering response.
                for (int sub = 0; sub < 4; ++sub)
                {
                    advance_lane(offset, rate, target, corner_lat[i], interval / 4);
                }
                path[i + 1] = offset;
            }
            return path;
        };

        // A car still accelerating from the previous bend may be well
        // below the theoretical line speed. Only leave the line for pace
        // we can actually reach in the next part of the maneuver.
        const float attainable = min(plan_speed, max(speed, 0.0f) + 1.25f * m_model.AccelLimit(speed));
        const float braking_load = clamp((speed - SpeedAt(m_distance + max(speed, 0.0f))) / max(m_model.BrakingLimit(speed), 1.0f), 0.0f, 1.0f);
        const float hold_line = 3.0f * m_model.LowGripFactor() * braking_load;

        // Score candidate lanes over the next 2.4 seconds.
        float best_offset     = clamp(m_line_error, side_min, side_max);
        float best_score      = -1e9f;
        bool best_is_defend   = false;
        bool best_is_slip     = false;
        bool best_inside_pass = false;

        for (float cand : candidates)
        {
            const float shift_dist = fabsf(cand - m_line_error);
            const auto path        = predict_lane(cand);

            // Check if changing to cand collides with any rival along the swept maneuver
            bool merge_safe       = true;
            float achievable_v    = attainable;
            float min_rival_gap   = 200.0f;
            for (const Rival& r : rivals)
            {
                const float req_lat = my_half_w + r.half_w + side_gap * 0.85f;
                const float req_lon = my_half_l + r.half_l + 0.9f;

                // Swept collision check during lane transition + following horizon
                for (int i = 0; i <= steps; ++i)
                {
                    const float t       = interval * i;
                    const float my_lat  = path[i];
                    const float drift   = clamp(r.lateral_speed * min(t, 0.6f), -2.0f, 2.0f);
                    const float intent  = clamp(r.intended_lateral - r.lateral, -max_rate * t, max_rate * t);
                    const float r_lat   = r.lateral + lerp(drift, intent, clamp((t - 0.25f) * 0.5f, 0.0f, 0.65f));
                    const float r_along = r.along + (r.speed - speed) * t;

                    // Include the transition, not just the endpoint. A lead
                    // car may still be clearing our chosen side when we arrive.
                    if (fabsf(r_along) < req_lon && fabsf(my_lat - r_lat) < req_lat)
                    {
                        const bool moving_closer = (cand - m_line_error) * (r.lateral - m_line_error) > 0.0f;
                        if (r.along < req_lon && moving_closer && shift_dist > 0.25f)
                        {
                            merge_safe = false;
                            break;
                        }
                        if (r.along >= req_lon && t < 1.5f)
                            achievable_v = min(achievable_v, max(0.0f, r.speed));
                    }

                    // If rival occupies the candidate lane ahead, our speed along this lane is capped by theirs
                    if (r.along > 0.0f && r.along < pass_scan && fabsf(cand - r_lat) < req_lat)
                    {
                        const float gap_now = max(r.along - my_half_l - r.half_l, 0.0f);
                        min_rival_gap       = min(min_rival_gap, gap_now);
                        const float v_cap   = max(r.speed, 0.0f) + max(gap_now - speed * m_profile.follow_headway_s, 0.0f) * 0.45f;
                        achievable_v        = min(achievable_v, v_cap);
                    }
                }
                if (!merge_safe)
                {
                    break;
                }
            }
            if (!merge_safe)
            {
                continue;
            }

            // Base score: strongly prioritize unobstructed racing speed
            float score = achievable_v * 4.5f;

            // Racing-line affinity: strong inside corners, light on straights
            const float corner_weight = here.in_corner ? 0.95f : (approaching_corner ? 0.50f : 0.22f);
            score -= fabsf(cand) * corner_weight;
            // Settling on one line is faster than weaving across a braking
            // zone. At high lateral load leave the tires free for turn-in.
            const float load = fabsf(corner_lat[0]) / max(available, 1.0f);
            score -= fabsf(cand - m_pass_offset) * (clamp((load - 0.4f) * 3.0f, 0.0f, 1.5f) + hold_line);

            // A safe endpoint can still take us over the kerb while the
            // racing line crosses the road. Check the swept path as well.
            float outside = max(max(corridor_min - cand, cand - corridor_max), 0.0f);
            for (int i = 0; i < steps; ++i)
            {
                outside = max(outside, max(left_limit[i] - path[i + 1], path[i + 1] - right_limit[i]));
            }
            score -= outside * 32.0f;

            // Hysteresis: avoid jittering between equally good lanes
            score -= fabsf(cand - m_pass_target) * (m_pass_commit > 0.0f ? 1.4f : 0.14f);

            // Grid launch stability: hold grid lane cleanly for the first 2 seconds unless directly blocked
            if (in_grid_launch && min_rival_gap > 12.0f)
            {
                score -= fabsf(cand - m_pass_target) * 2.5f;
            }

            bool inside_pass = false;
            bool is_slip     = false;
            bool is_defend   = false;

            // Attacking racecraft when closing on a rival ahead
            if (primary_ahead)
            {
                const float speed_adv = attainable - primary_ahead->speed;
                const float gap_now   = max(primary_ahead->along - my_half_l - primary_ahead->half_l, 0.0f);

                // Slipstream on long straight when speed advantage is modest: tuck behind until close, then pop out
                if (here.straight_ahead > 75.0f && speed_adv > 0.5f && speed_adv < 6.0f && gap_now > 10.0f && gap_now < 42.0f)
                {
                    if (fabsf(cand - primary_ahead->lateral) < 0.9f)
                    {
                        score  += 3.2f * m_profile.overtake_boldness;
                        is_slip = true;
                    }
                }

                // Out-brake a nearby rival on the inside before turn-in
                if (approaching_corner && gap_now < min(45.0f, 10.0f + 2.0f * (speed - primary_ahead->speed)) && achievable_v >= plan_speed - 2.0f)
                {
                    const bool on_inside = (cand - primary_ahead->lateral) * corner_dir > 0.5f;
                    if (on_inside)
                    {
                        score      += 5.5f * m_profile.overtake_boldness;
                        inside_pass = true;
                    }
                    else if (gap_now < 18.0f && (primary_ahead->lateral * corner_dir > 0.5f))
                    {
                        // Over-under switchback: rival defended inside, open the outside entry to square off exit
                        score += 2.6f * m_profile.overtake_boldness;
                    }
                }
            }

            // Defensive driving: cover the inside line once before a braking zone when a faster rival attacks
            if (!primary_ahead && !side_by_side && attacker_behind && approaching_corner && load < 0.45f
                && m_profile.defense_strength > 0.1f && m_defend_cooldown <= 0.0f)
            {
                const float inside_pos = corner_dir > 0.0f
                    ? min(corridor_max, max(corridor_min, corridor_max - 1.2f))
                    : max(corridor_min, min(corridor_max, corridor_min + 1.2f));
                // Always leave at least one full car's width on the outside (clean FIA-style defense)
                const float outside_room = corner_dir > 0.0f ? (cand - corridor_min) : (corridor_max - cand);
                if (outside_room >= m_model.width + 1.2f && fabsf(cand - inside_pos) < 2.2f)
                {
                    score    += 4.8f * m_profile.defense_strength;
                    is_defend = true;
                }
            }

            if (score > best_score)
            {
                best_score       = score;
                best_offset      = cand;
                best_is_defend   = is_defend;
                best_is_slip     = is_slip;
                best_inside_pass = inside_pass;
            }
        }

        // Commit lane changes smoothly without erratic weaving
        if (fabsf(best_offset - m_pass_target) > 0.45f)
        {
            if (best_is_defend && m_defend_commit <= 0.0f)
            {
                m_defend_commit   = 1.6f;
                m_defend_cooldown = 4.5f;
            }
            m_pass_target = best_offset;
            m_pass_commit = best_is_defend ? 1.5f : 0.45f;
        }
        else
        {
            m_pass_target = best_offset;
        }
        m_pass_target = clamp(m_pass_target, side_min, side_max);
        if (best_inside_pass)
        {
            m_attack_bonus = m_profile.late_brake_bonus;
        }

        const auto selected_path = predict_lane(m_pass_target);
        advance_lane(m_pass_offset, m_pass_rate, m_pass_target, corner_lat[0], delta_time);

        // Corridor safety speed if track narrows while we're boxed out by a rival
        m_corridor_speed = m_settings.max_speed;
        if (m_pass_offset < local_min - 0.1f || m_pass_offset > local_max + 0.1f)
            m_corridor_speed = max(speed * 0.85f, 10.0f);

        // If the line crosses the road faster than we can get back to it,
        // free up enough lateral acceleration to move in before the kerb.
        for (int i = 0; i < steps; ++i)
        {
            const float outside = max(left_limit[i] - selected_path[i + 1], selected_path[i + 1] - right_limit[i]);
            if (outside > 0.2f && fabsf(m_pass_offset) > 0.5f)
            {
                const float time = max(interval * (i + 1) - response, 0.5f);
                const float reserve = clamp(2.0f * outside / (time * time * available), 0.0f, 0.28f);
                m_corridor_speed = min(m_corridor_speed, max(plan_speed * sqrtf(1.0f - reserve), 10.0f));
            }
        }

        // Moving outwards in a turn costs additional inward acceleration
        // to arrest the lane change. Reserve v_lat^2 / (2 * room) before
        // spending the rest of the tire budget on following the bend.
        const float curvature = m_line->CurvatureAt(m_distance + max(speed, 0.0f) * response);
        if (curvature * m_pass_rate < 0.0f)
        {
            const float direction = m_pass_rate > 0.0f ? 1.0f : -1.0f;
            const float room = max(direction * (m_pass_target - m_pass_offset), fabsf(m_pass_rate) * response);
            const float reserve = m_pass_rate * m_pass_rate / (2.0f * max(room, 0.01f));
            const float corner_speed = sqrtf(max(available - reserve, 0.0f) / max(fabsf(curvature), 1e-5f));
            m_corridor_speed = min(m_corridor_speed, max(corner_speed, 6.0f));
        }

        // Longitudinal blocker check: strictly cars that truly overlap our actual swept lane
        const Rival* blocker = nullptr;
        float blocker_gap    = 1000.0f;
        for (const Rival& r : rivals)
        {
            if (r.along <= 0.0f)
            {
                continue;
            }
            const float gap_m       = max(r.along - my_half_l - r.half_l, 0.0f);
            const float lat_horizon = clamp(gap_m / max(speed - r.speed, 4.0f), 0.0f, 1.0f);
            const float r_lat_pred  = r.lateral + clamp(r.lateral_speed * lat_horizon, -1.8f, 1.8f);
            const float sample      = lat_horizon / interval;
            const int index         = static_cast<int>(sample);
            const float my_lat_path = lerp(selected_path[index], selected_path[index + 1], sample - index);
            const float body_clear  = my_half_w + r.half_w + 0.28f;
            const bool overlaps_now = fabsf(r.lateral - m_line_error) < body_clear && gap_m < max(14.0f, speed * 0.65f);
            const bool overlaps_fut = fabsf(r_lat_pred - my_lat_path) < body_clear;
            if ((overlaps_now || overlaps_fut) && gap_m < blocker_gap)
            {
                blocker     = &r;
                blocker_gap = gap_m;
            }
        }

        // A point-to-point race can have roadside objects inside the road mesh.
        if (!m_line->IsClosed() && (m_obstacle_time -= delta_time) <= 0.0f)
        {
            m_obstacle_time = 0.1f;
            m_obstacle_gap = ObstacleGap(m_pass_offset, speed);
        }
        m_blocker      = Blocker();
        if (blocker)
        {
            m_blocker = { true, blocker_gap, blocker->speed, true };
            m_blocker.decel = LeadDeceleration(blocker->car, speed);
        }

        m_stats.passing       = fabsf(m_pass_target) > 0.75f && !best_is_defend && !best_is_slip;
        m_stats.defending     = best_is_defend || m_defend_commit > 0.0f;
        m_stats.slipstreaming = best_is_slip;
        m_stats.following     = m_blocker.found && m_blocker.gap < 35.0f;
    }

    void AiDriver::WatchTrafficOpenRoad(float delta_time, float speed, float plan_speed)
    {
        const Vector3 position      = m_car->GetRootEntity()->GetPosition();
        const float length          = m_line->GetLength();
        const float edge_clearance  = max(1.5f, m_model.width * 0.5f + 0.4f);
        const float sight           = min(500.0f, m_line->IsClosed() ? length * 0.5f : length);
        const auto& here            = m_line->GetPoint(m_index);
        vector<const Traffic*> sources;
        for (uint64_t id : m_traffic_sources)
            if (Entity* entity = World::GetEntityById(id))
                if (Traffic* traffic = entity->GetComponent<Traffic>())
                    sources.push_back(traffic);
        auto distance_ahead = [&](float distance)
        {
            float along = distance - m_distance;
            if (m_line->IsClosed() && fabsf(along) > length * 0.5f)
                along -= copysignf(length, along);
            return along;
        };

        struct Nearby
        {
            float along            = 0.0f;
            float lateral          = 0.0f;
            float speed            = 0.0f;
            float intended_lateral = 0.0f;
            float lateral_speed    = 0.0f;
            const Car* car         = nullptr;
            bool oncoming          = false;
            bool crossing          = false;
        };
        // Around a junction, two cars following the same road can trace
        // quite different arcs. Keep the leader in view until both have
        // straightened out instead of accelerating alongside it mid-turn.
        const float approach_speed = max(speed, 0.0f);
        const float stop_distance = approach_speed * approach_speed / max(m_model.BrakingLimit(speed) * 1.4f, 2.0f);
        const float turn_preview = clamp(stop_distance + approach_speed * 0.4f + 10.0f, 35.0f, 160.0f);
        bool tight_turn = false;
        for (float d = 0.0f; d <= turn_preview; d += 5.0f)
        {
            if (fabsf(m_line->CurvatureAt(m_distance + d)) > 0.025f)
            {
                tight_turn = true;
                break;
            }
        }
        vector<Nearby> nearby;
        m_obstacle_time -= delta_time;
        const bool scan_obstacles = m_obstacle_time <= 0.0f;
        if (scan_obstacles)
        {
            m_obstacle_time         = 0.1f;
            // Even when following slow traffic, look far enough ahead to
            // plan a way around a blocked lane before closing the gap.
            const float current_gap = ObstacleGap(m_line_error, speed, 50.0f);
            const float target_gap  = ObstacleGap(m_pass_target, speed, 50.0f);
            if (current_gap > target_gap + 5.0f && target_gap < max(30.0f, speed * 4.0f))
            {
                m_pass_target = m_line_error;
                m_pass_offset = m_line_error;
                m_pass_rate   = 0.0f;
            }
            m_obstacle_gap = current_gap;
        }
        else if (m_obstacle_gap < 1000.0f)
        {
            m_obstacle_gap = max(0.0f, m_obstacle_gap - max(speed, 0.0f) * delta_time);
        }
        if (m_obstacle_gap < 180.0f)
        {
            nearby.push_back({ m_obstacle_gap + open_car_length, m_line_error, 0.0f, m_line_error });
        }

        unordered_map<const Car*, TrafficCar> seen;
        for (Car* other : Car::GetAll())
        {
            Entity* root = other && other != m_car ? other->GetRootEntity() : nullptr;
            if (!root || !root->IsActive())
            {
                continue;
            }
            const Vector3 at = root->GetPosition();
            if (Vector3::DistanceSquared(at, position) > sight * sight)
            {
                continue;
            }
            TrafficCar track = { at, Vector3::Zero };
            const auto known = m_traffic.find(other);
            // Distant traffic runs on splines. A pooled car can reappear on a
            // different road in one tick, invalidating both velocity and hint.
            const bool tracked = known != m_traffic.end() && Vector3::DistanceSquared(at, known->second.position) < 225.0f;
            if (tracked)
            {
                const Vector3 measured = (at - known->second.position) / max(delta_time, 1e-4f);
                track.velocity         = known->second.velocity + (measured - known->second.velocity) * min(1.0f, delta_time / 0.12f);
            }
            const auto projection = m_line->Project(at, tracked ? known->second.index : m_index, !tracked);
            track.index = projection.index;
            if (Physics* body = root->GetComponent<Physics>(); body && CarPhysics::Get(*body).IsVehicleSimulationActive())
            {
                const Vector3 velocity = body->GetLinearVelocity();
                if (velocity.IsFinite())
                    track.velocity = velocity;
            }
            else if (!tracked && root->GetForward().Dot(m_line->DirectionAt(track.index)) < -0.5f)
            {
                track.velocity = root->GetForward() * traffic_pace;
            }
            auto& entry = seen[other];
            entry = track;
            const float along = distance_ahead(projection.distance);
            const RacingLine::Point& point = m_line->GetPoint(projection.index);
            const float margin = tight_turn && along < 30.0f ? 3.5f : 1.5f;
            const bool on_line = projection.center_offset > -point.room_left - margin && projection.center_offset < point.room_right + margin
                && fabsf(at.y - point.position.y) < 4.0f && fabsf((at - point.position).Dot(point.direction)) < point.step + 4.0f;
            if (on_line && along > -80.0f && along < sight)
            {
                float intended = projection.line_error;
                if (const AiDriver* driver = other->GetAiDriver(); driver && driver->m_line == m_line)
                {
                    intended = driver->m_pass_target;
                }
                const float longitudinal = track.velocity.Dot(point.direction);
                const float alignment = root->GetForward().Dot(point.direction);
                const bool oncoming = longitudinal < -1.0f || alignment < -0.5f;
                // A single move in a passing lane can clear more than one car.
                // Count each bumper we actually cleared, even before merging.
                if (alignment > 0.5f && !oncoming)
                {
                    entry.was_ahead = tracked && known->second.was_ahead;
                    if (along > open_car_length)
                        entry.was_ahead = true;
                    else if (along < -open_car_length && entry.was_ahead && speed > 3.0f)
                    {
                        ++m_stats.overtakes;
                        entry.was_ahead = false;
                    }
                }
                // Two lanes can converge into one tight junction. Protect
                // the passing line as well as the home line while closing
                // on a driver who has to swing across to make the turn.
                if (tight_turn && !oncoming && alignment > 0.5f && longitudinal > 0.5f
                    && along > 0.0f && along < turn_preview && fabsf(projection.line_error) < 5.5f)
                    intended = m_pass_target;
                nearby.push_back({ along, projection.line_error, longitudinal, intended, track.velocity.Dot(point.right), other, oncoming, fabsf(alignment) < 0.5f });
                // In stop-and-go traffic a turning car can slow almost to
                // rest before reaching our lane. Keep its crossing clear
                // even if extrapolating its speed no longer reaches us.
                const float across = root->GetForward().Dot(point.right);
                if (oncoming && along > 0.0f && along < 35.0f && fabsf(across) > 0.35f)
                {
                    const float lane = clamp(projection.line_error, min(m_line_error, m_pass_target), max(m_line_error, m_pass_target));
                    const float travel = (lane - projection.line_error) / across;
                    const float conflict = along + alignment * travel;
                    if (travel >= 0.0f && travel < 12.0f && conflict > 0.0f)
                        nearby.push_back({ conflict, projection.line_error, 0.0f, lane, 0.0f, other, false, true });
                }
                if (along < 0.0f || (alignment > 0.85f && fabsf(projection.line_error) < open_corridor))
                    continue;
            }

            // A car approaching in the other lane may be turning across us.
            // Follow the committed turn through the junction, even before its
            // heading has changed. For free-driving cars use measured velocity.
            const float other_speed = planar(track.velocity).Length();
            const float reach = max(65.0f, speed * 4.5f) + other_speed * 4.5f;
            if (other_speed < 1.0f || Vector3::DistanceSquared(at, position) > reach * reach
                || (along <= 0.0f && track.velocity.Dot(point.direction) > 0.9f * other_speed))
            {
                continue;
            }
            float progress = 0.0f;
            const road_traffic::Path* path = nullptr;
            for (const Traffic* traffic : sources)
            {
                path = traffic->GetRoadPath(other, progress);
                if (path)
                    break;
            }
            // A fast crossing car can travel more than three lanes in
            // 0.75 seconds. Limit the gap between probes to one lane.
            const float horizon = path ? 4.5f : 2.25f;
            const float step = horizon / ceilf(horizon * clamp(other_speed / 3.5f, 2.0f, 25.0f));
            const float left = min(m_line_error, m_pass_target);
            const float right = max(m_line_error, m_pass_target);
            for (float t = step; t < horizon + 0.5f * step; t += step)
            {
                const auto pose = path ? path->Sample(progress + other_speed * t) : road_traffic::Pose{ at + planar(track.velocity) * t, planar(track.velocity) / other_speed };
                const Vector3 future = pose.position;
                float fraction = 0.0f;
                const size_t hint = m_line->IndexAt(projection.distance - other_speed * t, fraction);
                const RacingLine::Projection crossing = m_line->Project(future, hint, false);
                const RacingLine::Point& future_point = m_line->GetPoint(crossing.index);
                // Follow the turn all the way into the lane we actually
                // occupy. Its first intersection with the home lane may
                // still be clear of a driver partway through a pass.
                const float lane = clamp(crossing.line_error, left, right);
                if (fabsf(future.y - future_point.position.y) >= 4.0f
                    || fabsf(crossing.line_error - lane) >= open_corridor + 0.5f
                    || fabsf((future - future_point.position).Dot(future_point.direction)) >= future_point.step + 4.0f)
                    continue;
                const float alignment    = pose.tangent.Dot(future_point.direction);
                const float future_along = distance_ahead(crossing.distance);
                const float arrival      = future_along / max(speed, 3.0f);
                // A merging car may already be parallel when it reaches
                // us. Make room for it as a moving leader before the two
                // lanes meet, even when it is still outside the road edge.
                if (alignment >= 0.75f && t <= 2.5f && along > 0.0f && future_along > along
                    && fabsf(crossing.line_error - lane) < open_corridor
                    && fabsf(projection.line_error - lane) > fabsf(crossing.line_error - lane) + 0.75f)
                {
                    const float pace = min(other_speed * alignment, (future_along - along) / t);
                    nearby.push_back({ along, projection.line_error, pace, lane, 0.0f, other, false, true });
                    break;
                }
                // Cutting across opposing traffic at a shallow fork still
                // requires a stop. Exclude only nearly parallel oncoming
                // cars, which are handled by the lane and closing checks.
                if (alignment > -0.97f && alignment < 0.85f && future_along > 0.0f && fabsf(arrival - t) < 1.8f)
                {
                    // Stop short of the intersection itself. At a shallow
                    // angle the turning car still travels towards us after
                    // its front corner first reaches our lane.
                    const float across = pose.tangent.Dot(future_point.right);
                    const float travel = fabsf(across) > 0.1f ? clamp((lane - crossing.line_error) / across, 0.0f, 8.0f) : 0.0f;
                    const float conflict = future_along + min(0.0f, alignment) * travel;
                    nearby.push_back({ max(0.1f, conflict), crossing.line_error, 0.0f, lane, 0.0f, other, false, true });
                    break;
                }
            }
        }
        m_traffic     = move(seen);
        m_pass_commit = max(m_pass_commit - delta_time, 0.0f);

        // The reference path on a live route runs down the rightmost lane.
        // Derive the road divider from the two edges. On a four-lane road
        // there is an entire passing lane before reaching opposing traffic.
        auto divider = [](const RacingLine::Point& point)
        {
            return (point.room_right - point.room_left) * 0.5f;
        };
        auto left_limit = [&](const RacingLine::Point& point)
        {
            const float middle = divider(point);
            const float edge = -middle >= open_corridor + edge_clearance ? middle : -point.room_left;
            return edge + edge_clearance - point.offset;
        };
        auto borrows_lane = [&](const RacingLine::Point& point, float offset)
        {
            return divider(point) < -0.5f && point.offset + offset - edge_clearance < divider(point);
        };

        float minimum_offset = -numeric_limits<float>::max();
        float maximum_offset = numeric_limits<float>::max();
        for (float seconds = 0.0f; seconds <= 2.5f; seconds += 0.15f)
        {
            float fraction    = 0.0f;
            const auto& point = m_line->GetPoint(m_line->IndexAt(m_distance + max(speed, 5.0f) * seconds, fraction));
            minimum_offset    = max(minimum_offset, left_limit(point));
            maximum_offset    = min(maximum_offset, point.room_right - edge_clearance - point.offset);
        }
        if (minimum_offset > maximum_offset)
        {
            minimum_offset = left_limit(here);
            maximum_offset = max(minimum_offset, here.room_right - edge_clearance - here.offset);
        }

        // A wet lane change needs time to unwind steering before the car
        // reaches the new line, especially on the return towards the verge.
        const float low_grip = m_model.LowGripFactor();
        const float wet_speed = low_grip * clamp((speed - 20.0f) / 22.0f, 0.0f, 1.0f);
        const float response = 1.0f - 0.40f * low_grip - 0.25f * wet_speed;
        const float rate = clamp(speed * 0.13f, 1.8f, clamp(m_profile.lane_change_rate, 2.5f, 3.8f)) * response;
        const float lateral_budget = max(0.8f, m_model.CorneringLimit(speed) * (0.70f - 0.4f * wet_speed) - speed * speed * fabsf(here.curvature));
        auto shift_time = [&](float shift)
        {
            // Allow for steering lag and both accelerating and arresting lateral motion.
            return 0.25f + max(1.5f * fabsf(shift) / rate, 2.0f * sqrtf(fabsf(shift) / lateral_budget));
        };

        auto merge_clear = [&](float target, bool escaping = false)
        {
            const float duration = shift_time(target - m_line_error);
            for (const Nearby& car : nearby)
            {
                // On the brakes we may stay alongside much longer than a
                // constant-speed prediction suggests. Before turning back,
                // either clear the other car or have room to slot in behind.
                if (target == 0.0f && !car.oncoming && car.along > -open_car_length - 2.0f
                    && (fabsf(car.lateral) < open_corridor + 0.4f || fabsf(car.intended_lateral) < open_corridor + 0.4f))
                {
                    const float closing = max(speed - car.speed, 0.0f);
                    const float decel = max(2.0f, m_model.BrakingLimit(speed) * m_profile.brake_use * 0.72f);
                    if (car.along < open_car_length + 2.0f + closing * 0.35f + closing * closing / (2.0f * decel))
                        return false;
                }
                // A slower car behind us need not veto a move away from it.
                if (car.along < -open_car_length && car.speed <= speed
                    && (m_line_error - car.lateral) * (target - m_line_error) >= 0.0f
                    && fabsf(target - car.lateral) > open_corridor + 0.4f && fabsf(car.lateral_speed) < 0.5f)
                    continue;
                // An approaching car must never veto moving away from it.
                if (escaping && car.oncoming && car.lateral < target - open_corridor)
                    continue;
                for (float t = 0.0f; t < duration + 0.35f; t += 0.15f)
                {
                    const float end = t + 0.15f;
                    const float a   = car.along + (car.speed - speed) * t;
                    const float b   = car.along + (car.speed - speed) * end;
                    if (min(a, b) > open_car_length + 2.0f || max(a, b) < -open_car_length - 2.0f)
                    {
                        continue;
                    }
                    const auto offset_at = [&](float time)
                    {
                        const float u = clamp(time / duration, 0.0f, 1.0f);
                        return m_line_error + (target - m_line_error) * u * u * (3.0f - 2.0f * u);
                    };
                    const float other_a     = car.lateral + car.lateral_speed * min(t, 0.65f);
                    const float other_b     = car.lateral + car.lateral_speed * min(end, 0.65f);
                    const float uncertainty = min(0.15f + 0.10f * end, 0.45f);
                    const float left        = min({ other_a, other_b, car.intended_lateral }) - open_corridor - uncertainty;
                    const float right       = max({ other_a, other_b, car.intended_lateral }) + open_corridor + uncertainty;
                    if (max(offset_at(t), offset_at(end)) > left && min(offset_at(t), offset_at(end)) < right)
                    {
                        return false;
                    }
                }
            }
            return true;
        };

        auto overlaps = [](const Nearby& car, float offset, float margin = 0.0f)
        {
            const float predicted = car.lateral + car.lateral_speed * 0.65f;
            const float clearance = open_corridor + margin;
            return offset > min({ car.lateral, predicted, car.intended_lateral }) - clearance
                && offset < max({ car.lateral, predicted, car.intended_lateral }) + clearance;
        };
        auto time_to_oncoming = [&](float offset, float pace)
        {
            float time = numeric_limits<float>::max();
            for (const Nearby& car : nearby)
            {
                if (car.oncoming && car.along > 0.0f && overlaps(car, offset, 0.4f))
                {
                    // Reserve closing distance even on first sight of a spline
                    // vehicle, before its measured velocity has settled.
                    const float closing = max(pace, 0.0f) + max(-car.speed, traffic_pace);
                    time = min(time, (car.along - open_car_length) / closing);
                }
            }
            return time;
        };

        const Nearby* leader = nullptr;
        const Nearby* passing = nullptr;
        for (const Nearby& car : nearby)
        {
            if (car.car && car.car == m_pass_car)
                passing = &car;
            if (car.along > 0.0f && overlaps(car, 0.0f) && (!leader || car.along < leader->along))
                leader = &car;
        }

        m_corridor_speed = m_settings.max_speed;
        const float braking = max(2.0f, m_model.BrakingLimit(speed) * m_profile.brake_use);
        const float return_time = shift_time(max(fabsf(m_pass_target), fabsf(m_line_error)));
        const float approach = min(time_to_oncoming(m_pass_target, speed), time_to_oncoming(m_line_error, speed));
        bool escaping = false;

        // A guardrail end or parked vehicle can intrude into the outer
        // part of a lane. Try a small correction on our own side first.
        // A full-width pass may have no room to merge before a junction.
        if (scan_obstacles && m_pass_target == 0.0f && m_obstacle_gap < 180.0f)
        {
            float fraction = 0.0f;
            const auto& road = m_line->GetPoint(m_line->IndexAt(m_distance + m_obstacle_gap, fraction));
            for (float offset : { -0.65f, 0.65f, -1.25f, 1.25f, -1.85f, 1.85f })
            {
                if (offset < minimum_offset || offset > maximum_offset || borrows_lane(here, offset)
                    || borrows_lane(road, offset) || offset < left_limit(road) || road.offset + offset > road.room_right - edge_clearance)
                    continue;
                const float reach = min(180.0f, m_obstacle_gap + 10.0f);
                if (merge_clear(offset) && ObstacleGap(offset, speed, reach) > reach)
                {
                    m_pass_target = offset;
                    m_pass_car = nullptr;
                    m_pass_commit = 1.0f;
                    break;
                }
            }
        }

        if (m_pass_target != 0.0f)
        {
            // Re-evaluate the exit every tick. A car can turn into the road or
            // the car being passed can accelerate after the move was accepted.
            const float remaining = passing ? max(0.0f, passing->along + open_car_length + 3.0f) : 0.0f;
            const float clear_time = passing ? remaining / max(0.5f, speed - passing->speed) : 0.0f;
            const bool borrowed = borrows_lane(here, m_pass_target);
            const bool narrows = m_pass_target < minimum_offset || m_pass_target > maximum_offset;
            const bool stalled = passing && remaining > 0.0f && m_pass_commit <= 0.0f && speed < passing->speed + 1.0f;
            const bool abort = approach < clear_time + return_time + 0.8f || narrows || stalled
                || (borrowed && m_pass_commit <= 0.0f && remaining > 0.0f);
            bool rejoin = scan_obstacles && (passing ? remaining <= 0.0f : m_pass_commit <= 0.0f);
            if (rejoin && !abort && !borrowed && m_pass_target < -open_corridor)
            {
                // Unwinding a lane change and turning into a bend both
                // need lateral grip. In a second lane going our way, hold
                // the line through hard braking and merge on the exit.
                const float reach = max(speed, 5.0f) * (return_time + 0.6f);
                for (float d = 0.0f; d <= reach; d += 5.0f)
                {
                    const float pace = min(SpeedAt(m_distance + d), speed + 6.0f);
                    if (pace * pace * fabsf(m_line->PeakCurvatureAt(m_distance + d)) > 0.5f * m_model.CorneringLimit(pace))
                    {
                        rejoin = false;
                        break;
                    }
                }
            }
            if (abort || rejoin)
            {
                const float distance = min(180.0f, max(m_pass_car ? 15.0f : 50.0f, speed * return_time));
                if (merge_clear(0.0f, abort) && ObstacleGap(0.0f, speed, distance) > distance)
                {
                    m_pass_target = 0.0f;
                    m_pass_car = nullptr;
                    m_pass_commit = 0.6f;
                    escaping = approach < return_time + 0.8f;
                }
                else if (abort && passing && remaining > 0.0f)
                {
                    // No gap in the home lane. Drop back behind the leader
                    // unless we are already alongside and clearing its nose
                    // is quicker than losing the overlap under full braking.
                    const float closing = speed - passing->speed;
                    const float back = max(0.0f, open_car_length + 3.0f - passing->along);
                    const float fall_back = (closing + sqrtf(closing * closing + 2.0f * braking * back)) / braking;
                    if (passing->along > open_car_length || fall_back < clear_time)
                        m_corridor_speed = max(0.0f, passing->speed - 5.0f);
                }
            }
        }
        else if (scan_obstacles && !tight_turn && leader && !leader->oncoming && !leader->crossing && m_pass_commit <= 0.0f
            && fabsf(m_pass_offset) < 0.5f && fabsf(m_line_error) < 1.0f && leader->speed < plan_speed - 3.0f
            // Give a standing grid time to launch. A growing gap is not
            // a passing opportunity even if our planned speed is higher.
            && leader->speed <= speed + 0.5f && (m_race_clock > 1.5f || speed > leader->speed + 3.0f)
            && (speed > 3.0f || (leader->speed < 1.0f && leader->along > open_car_length + 2.0f)))
        {
            // Decide before entering the slower car's braking envelope. Include
            // modest acceleration so a driver stuck at its speed can pull out.
            const float pace = min(plan_speed, speed + clamp(m_model.AccelLimit(speed) * 1.5f, 0.0f, 6.0f));
            const float closing = pace - max(0.0f, leader->speed);
            const float start_gap = clamp(max(3.0f * closing, (speed * speed - leader->speed * leader->speed) / (1.5f * braking)) + 12.0f, 28.0f, 220.0f);
            if (closing > 2.0f && leader->along < start_gap)
            {
                for (float side : { -1.0f, 1.0f })
                {
                    const float offset = clamp(leader->lateral + side * open_pass_spacing, minimum_offset, maximum_offset);
                    if (side * (offset - leader->lateral) < open_corridor + 0.4f || fabsf(offset) > open_pass_spacing + 2.0f
                        || !merge_clear(offset))
                        continue;

                    const float duration = shift_time(offset);
                    float clear_time = max(duration, (leader->along + open_car_length + 3.0f) / closing);
                    const Nearby* last = leader;
                    // Do not squeeze into a short gap between two cars.
                    // In a second same-direction lane, check whether we can
                    // safely stay out until both have been cleared instead.
                    if (-divider(here) >= open_corridor + edge_clearance)
                    {
                        const Nearby* next = nullptr;
                        for (const Nearby& car : nearby)
                        {
                            if (car.along > leader->along && overlaps(car, 0.0f) && (!next || car.along < next->along))
                                next = &car;
                        }
                        if (next && !next->oncoming && !next->crossing
                            && next->speed < pace - 2.0f && !overlaps(*next, offset, 0.3f)
                            && next->along + (next->speed - pace) * (clear_time + duration + 0.8f) < 12.0f + min(next->speed, 8.0f))
                        {
                            last = next;
                            clear_time = max(clear_time, (next->along + open_car_length + 3.0f) / (pace - next->speed));
                        }
                    }
                    const float pass_time = clear_time + duration + 0.8f;
                    const float travel = pass_time * pace;
                    if (travel > sight || time_to_oncoming(offset, pace) < pass_time || (!m_line->IsClosed() && travel > length - m_distance))
                        continue;

                    // Require enough width, visibility and cornering reserve to
                    // get all the way back, including across changes of road.
                    bool clear = true;
                    bool parallel_lane = offset < -open_corridor;
                    for (float ahead = 0.0f; ahead <= travel; ahead += 5.0f)
                    {
                        float fraction = 0.0f;
                        const auto& road = m_line->GetPoint(m_line->IndexAt(m_distance + ahead, fraction));
                        const float center = road.offset + offset;
                        // A second same-direction lane is no guarantee of a
                        // safe exit. Traffic can turn across us at a junction.
                        const bool borrowed = borrows_lane(road, offset);
                        parallel_lane &= !borrowed && -divider(road) >= open_corridor + edge_clearance;
                        const float usable = borrowed ? 0.55f : 0.72f;
                        if (offset < left_limit(road) || center > road.room_right - edge_clearance
                            || (borrowed && (last != leader || travel + traffic_pace * pass_time > sight))
                            || pace * pace * fabsf(road.peak_curvature) > usable * m_model.CorneringLimit(pace)
                            || SpeedAt(m_distance + ahead) < pace * 0.90f)
                        {
                            clear = false;
                            break;
                        }
                    }
                    for (const Nearby& car : nearby)
                    {
                        if (!clear || &car == leader || &car == last || car.oncoming)
                            continue;
                        const float end = car.along + (car.speed - pace) * pass_time;
                        const float rejoin = car.along + (car.speed - pace) * clear_time;
                        // An unbroken queue need not block a free lane going
                        // our way. Stay out until merge_clear finds a gap.
                        // A borrowed lane always requires an exit up front.
                        const bool queue = parallel_lane && !car.crossing && car.along > last->along
                            && car.speed >= -0.5f && car.speed < pace - 2.0f;
                        const float cushion = min(max(car.speed, 0.0f), 8.0f);
                        if ((overlaps(car, offset, 0.3f) && min(car.along, end) < 9.0f && max(car.along, end) > -9.0f)
                            || (!queue && overlaps(car, 0.0f) && min(rejoin, end) < 12.0f + cushion && max(rejoin, end) > -9.0f))
                            clear = false;
                    }
                    if (clear && ObstacleGap(offset, speed, travel) > min(travel, 180.0f))
                    {
                        m_pass_target = offset;
                        m_pass_commit = clear_time + 0.75f;
                        m_pass_car = last->car;
                        break;
                    }
                }
            }
        }

        const float bounded_target = clamp(m_pass_target, minimum_offset, maximum_offset);
        if (fabsf(bounded_target - m_pass_target) > 0.01f)
        {
            if (merge_clear(bounded_target))
                m_pass_target = bounded_target;
            else
            {
                for (float ahead = 2.0f; ahead <= max(speed, 5.0f) * 3.0f; ahead += 2.0f)
                {
                    float fraction = 0.0f;
                    const auto& point = m_line->GetPoint(m_line->IndexAt(m_distance + ahead, fraction));
                    const float center = point.offset + m_pass_offset;
                    if (m_pass_offset < left_limit(point) || center > point.room_right - edge_clearance)
                    {
                        m_corridor_speed = min(m_corridor_speed, sqrtf(2.0f * braking * max(ahead - speed * 0.3f - 3.0f, 0.0f)));
                        break;
                    }
                }
            }
        }

        float target = m_pass_target;
        // Stay in the adjacent same-direction lane while the optimized
        // line moves across the home lane. Keep the normal merge checks.
        if (target < -open_corridor && -divider(here) >= open_corridor + edge_clearance)
        {
            const float lane = clamp(-open_pass_spacing - here.offset, minimum_offset, maximum_offset);
            if (lane < target && merge_clear(lane))
                target = lane;
        }
        // An approaching driver drifting across the divider can require
        // extra room even when we are already in our own lane.
        // Keep room for the nose to swing out in a sharp turn.
        const float evade = maximum_offset - (tight_turn ? 0.6f : 0.0f);
        if (target == 0.0f && evade > 0.1f && time_to_oncoming(0.0f, speed) < 2.5f
            && merge_clear(evade, true) && ObstacleGap(evade, speed) > max(15.0f, speed * 1.5f))
        {
            target = evade;
            escaping = true;
        }

        // Keep longitudinal protection until there is enough time to clear
        // the actual swept corridor, even if the desired lane is already free.
        const float shift = shift_time(target - m_line_error);
        m_blocker = Blocker();
        for (const Nearby& car : nearby)
        {
            if (car.along <= 0.0f)
                continue;
            const float gap = max(0.0f, car.along - open_car_length);
            if (!overlaps(car, target))
            {
                const float nearest = clamp(car.lateral, min(m_line_error, target), max(m_line_error, target));
                if (!overlaps(car, nearest) || gap > max(speed - car.speed, 0.0f) * shift + 2.0f)
                    continue;
            }
            if (!m_blocker.found || gap < m_blocker.gap)
            {
                // A predicted crossing can be at our nose while the car
                // itself is still several metres away. Waiting for that
                // point to clear must not trigger stuck-car recovery.
                m_blocker = { true, gap, car.speed, car.car && !car.oncoming };
                if (m_blocker.can_queue && !car.crossing)
                    m_blocker.decel = LeadDeceleration(car.car, speed);
            }
        }

        const float lane_rate = (escaping || approach < return_time + 0.8f ? max(rate, 4.0f) : rate) * clamp(speed / 4.0f, 0.0f, 1.0f);
        const float desired_rate = clamp((target - m_pass_offset) * 2.4f * response, -lane_rate, lane_rate);
        if (escaping && m_pass_rate * desired_rate < 0.0f)
            m_pass_rate = 0.0f;
        m_pass_rate += clamp(desired_rate - m_pass_rate, -lateral_budget * delta_time, lateral_budget * delta_time);
        const float step = clamp(m_pass_rate * delta_time, -fabsf(target - m_pass_offset), fabsf(target - m_pass_offset));
        m_pass_offset += step;
        m_pass_rate = delta_time > 1e-4f ? step / delta_time : 0.0f;
        m_stats.passing       = m_pass_target != 0.0f || fabsf(m_pass_offset) > 0.2f;
        m_stats.defending     = false;
        m_stats.slipstreaming = false;
        m_stats.following     = m_blocker.found && m_blocker.gap < 60.0f;
    }

    void AiDriver::Tick(float delta_time)
    {
        Physics* physics = GetPhysics();
        Entity* vehicle  = m_car ? m_car->GetRootEntity() : nullptr;
        if (!physics || !vehicle || m_plan.empty() || delta_time <= 0.0f)
        {
            return;
        }

        m_recovery_retry_time = max(0.0f, m_recovery_retry_time - delta_time);
        m_light_sample_time  -= delta_time;
        if (m_light_sample_time <= 0.0f)
        {
            m_light_sample_time      = 0.5f;
            const float daylight_lux = World::GetDaylightIlluminance();
            const int dark           = daylight_lux < 1500.0f ? 1 : (daylight_lux > 2500.0f ? 0 : m_light_dark);
            if (dark != -1 && dark != m_light_dark)
            {
                m_light_dark = dark;
                m_car->SetHeadlights(dark ? CarHeadlights::Low : CarHeadlights::Off);
            }
        }
        m_line->KeepCollisionLoaded();
        m_car->SetExternallyControlled(true);

        float wheelbase = 2.65f, max_steer = 0.6f, linearity = 1.0f;
        m_car->GetSteeringGeometry(wheelbase, max_steer, linearity);

        const Vector3 position = vehicle->GetPosition();
        const Vector3 forward  = vehicle->GetForward();
        const Vector3 velocity = physics->GetLinearVelocity();
        const float speed      = velocity.Dot(forward);
        PhysicsWorld::SetCollisionInterest(this, position, 200.0f);

        const size_t previous_index = m_index;
        RacingLine::Projection projection = m_line->Project(position, m_index, false);
        if (fabsf(projection.line_error) > 30.0f)
        {
            projection = m_line->Project(position, m_index, true);
        }
        float moved = projection.distance - m_distance;
        if (m_line->IsClosed() && fabsf(moved) > m_line->GetLength() * 0.5f)
        {
            moved -= copysignf(m_line->GetLength(), moved);
        }
        m_stats.travelled             += moved;
        m_index                        = projection.index;
        m_distance                     = projection.distance;
        m_line_error                   = projection.line_error;
        m_center_offset                = projection.center_offset;
        const size_t count             = m_line->GetCount();
        const RacingLine::Point& here  = m_line->GetPoint(m_index);
        Plan& plan_here                = m_plan[m_index];

        const bool on_road = m_center_offset > -here.room_left + 0.6f && m_center_offset < here.room_right - 0.6f;
        m_model.Measure(physics, delta_time, speed, on_road);

        const Vector3 flat_forward = planar_direction(forward);
        const Vector3 flat_right   = Vector3::Up.Cross(flat_forward);
        m_yaw_rate                += (physics->GetAngularVelocity().y - m_yaw_rate) * min(1.0f, delta_time / 0.04f);
        const float body_slip      = speed > 3.0f ? atan2f(planar(velocity).Dot(flat_right), speed) : 0.0f;
        const float lateral_accel  = speed * m_yaw_rate;

        // Grid hold
        if (IsHolding())
        {
            m_car->SetThrottle(0.0f);
            m_car->SetBrake(0.0f);
            m_car->SetSteering(0.0f);
            m_car->SetHandbrake(1.0f);
            if (m_grid_waiting)
            {
                return;
            }
            m_hold_time -= delta_time;
            if (m_hold_time <= 0.0f)
            {
                m_stats.lap_time = 0.0f;
                m_race_clock     = 0.0f;
                BuildPlan();
                SP_LOG_INFO("ai_driver %s [%s]: launch, mass %.0f kg, grip %.2f g, roll %.2f g, ideal lap %.2f s",
                    m_name.c_str(), AiDifficultyDisplayName(m_settings.difficulty), m_model.mass,
                    m_model.grip_lateral / gravity, m_model.roll_limit / gravity, m_stats.ideal_lap);
            }
            return;
        }

        // End of open route
        const float to_finish = m_line->GetLength() - m_distance;
        if (!m_line->IsClosed() && !m_stats.finished && (to_finish < 1.0f || (to_finish < 8.0f && fabsf(speed) < 0.5f)))
        {
            m_stats.finished      = true;
            m_stats.last_lap_time = m_stats.lap_time;
            SP_LOG_INFO("ai_driver %s: route finished, %.0f m in %.1f s, %u resets", m_name.c_str(), m_stats.travelled, m_stats.lap_time, m_stats.resets);
        }
        if (m_stats.finished)
        {
            m_car->SetThrottle(0.0f);
            m_car->SetBrake(1.0f);
            m_car->SetSteering(0.0f);
            m_car->SetHandbrake(1.0f);
            m_stats.speed_kmh  = speed * 3.6f;
            m_stats.target_kmh = 0.0f;
            return;
        }
        m_stats.lap_time += delta_time;
        m_race_clock     += delta_time;

        // Traffic & racecraft planner
        const float plan_lookahead_speed = SpeedAt(m_distance + max(speed, 0.0f) * 0.25f);
        const bool live_traffic = m_line->HasTraffic();
        if (!live_traffic)
        {
            WatchTrafficRace(delta_time, speed, plan_lookahead_speed);
        }
        else
        {
            WatchTrafficOpenRoad(delta_time, speed, plan_lookahead_speed);
        }

        // Subtle organic humanization wave on lower tiers (zero on Senna)
        const float wander_offset = !m_stats.passing && !m_stats.following && m_profile.line_wander > 0.005f
            ? m_profile.line_wander * sinf(m_distance * 0.017f + static_cast<float>(m_seed % 97u) * 0.37f)
            : 0.0f;
        const float active_offset  = m_pass_offset + wander_offset;
        const float tracking_error = m_line_error - active_offset;
        m_stats.tracking_error     = tracking_error;
        m_stats.max_tracking_error = max(m_stats.max_tracking_error, fabsf(tracking_error));

        // Interpolate the road and line frames at the car. At junction
        // speeds a two-metre sample can represent over ten degrees of turn.
        Vector3 road_right = here.right;
        Vector3 line_right = here.line_right;
        Vector3 heading    = here.direction;
        if (live_traffic)
        {
            const auto& next = m_line->GetPoint(m_line->Wrap(static_cast<int64_t>(m_index) + 1));
            const float u    = clamp((m_distance - here.distance) / max(here.step, 1e-4f), 0.0f, 1.0f);
            road_right = planar_direction(Vector3::Lerp(here.right, next.right, u));
            line_right = planar_direction(Vector3::Lerp(here.line_right, next.line_right, u));
            heading    = line_right.Cross(Vector3::Up);
        }
        const float body_half_width = 0.5f * (m_model.width * fabsf(vehicle->GetRight().Dot(road_right)) + m_model.length * fabsf(forward.Dot(road_right)));
        const float clearance_left  = m_center_offset + here.room_left - body_half_width;
        const float clearance_right = here.room_right - m_center_offset - body_half_width;
        m_stats.road_clearance      = min(clearance_left, clearance_right);
        if (m_stats.road_clearance < 0.0f)
        {
            m_stats.offroad_time += delta_time;
        }

        // =========================================================================
        // Steering
        // =========================================================================
        float applied_steering  = m_steering;
        float deadzone          = 0.0f;
        float speed_steer_scale = 1.0f;
        car::Simulation* simulation = CarPhysics::Get(*physics).GetVehicleSimulation();
        if (simulation)
        {
            deadzone          = clamp(simulation->get_spec().steering_deadzone, 0.0f, 0.5f);
            applied_steering  = simulation->get_steering();
            const float ref   = max(simulation->get_spec().assists.steering_speed_reference, 1.0f);
            const float red   = simulation->get_spec().assists.steering_speed_reduction;
            speed_steer_scale = clamp(1.0f - red * clamp(speed * 3.6f / ref, 0.0f, 1.0f), 0.25f, 1.0f);
        }

        // Compensate physical steering rack speed (including speed-sensitive winding scale) + tire relaxation
        const float v_eff         = max(speed, 1.0f);
        const float eff_rack_rate = max(m_model.steering_rate * speed_steer_scale, 0.35f);
        const float rack_lead_s   = clamp(0.18f / eff_rack_rate + 0.07f + m_model.relaxation_length / max(speed, 6.0f), 0.14f, 0.42f);
        const float d_lead_near   = clamp(speed * rack_lead_s * 0.45f, 1.5f, 12.0f);
        const float d_lead_far    = clamp(speed * rack_lead_s, 3.0f, 26.0f);
        const float kappa_near    = m_line->CurvatureAt(m_distance + d_lead_near);
        const float kappa_far     = m_line->CurvatureAt(m_distance + d_lead_far);
        const float kappa_ff      = 0.45f * kappa_near + 0.55f * kappa_far;

        // Target path tangent tilts smoothly during active lane changes (m_pass_rate)
        const float lane_slope    = clamp(m_pass_rate / max(speed, 4.0f), -0.28f, 0.28f);
        const Vector3 path_dir    = planar_direction(heading + line_right * lane_slope);
        const Vector3 path_right  = Vector3::Up.Cross(path_dir);

        // Ease from chassis heading to velocity as the car pulls away.
        // Switching abruptly in a low-speed turn makes the rack oscillate.
        const float weight        = 0.65f * clamp((speed - 1.0f) / 4.0f, 0.0f, 1.0f);
        const Vector3 course      = planar_direction(planar(velocity) * weight + flat_forward * (v_eff * (1.0f - weight)));
        const float heading_error = wrap_angle(atan2f(course.Dot(path_right), course.Dot(path_dir)));

        // Project cross-track error through the steering response time.
        const float lateral_speed_now = planar(velocity).Dot(line_right);
        const float t_preview         = clamp(0.20f / eff_rack_rate + 0.14f, 0.20f, 0.44f);
        const float e_pred            = tracking_error + (lateral_speed_now - m_pass_rate) * t_preview;
        const float k_e               = (1.15f + 0.40f * m_profile.steer_precision) * (m_line->IsClosed() ? 1.0f : 0.80f);
        const float k_soft            = 5.5f;
        const float e_term            = clamp(-atan2f(k_e * e_pred, v_eff + k_soft), -0.30f, 0.30f);
        const float h_term            = clamp(-heading_error * (0.78f + 0.12f * m_profile.steer_precision), -0.45f, 0.45f);
        const float stanley_angle     = h_term + e_term;

        // Bicycle-model feedforward with learned speed-dependent understeer gradient
        const float max_curvature = m_model.CorneringLimit(speed) * 0.94f / max(speed * speed, 20.0f);
        const float ff_clamped    = clamp(kappa_ff, -max_curvature, max_curvature);
        const float front_room    = clamp((0.96f - m_model.front_use) / 0.12f, 0.0f, 1.0f);
        const float slip_gain     = 1.0f + min(m_model.understeer * speed * speed, 1.2f) * front_room;
        const float ff_angle      = atanf(wheelbase * ff_clamped * slip_gain);

        // Over-yaw damping only when yaw genuinely exceeds corner demand + Stanley margin (never fights apex pull-in)
        float yaw_angle = 0.0f;
        if (speed > 8.0f)
        {
            const float r_target   = speed * ff_clamped;
            const float r_error    = r_target - m_yaw_rate;
            const bool over_yawing = (m_yaw_rate * r_error < 0.0f) && (fabsf(m_yaw_rate) > fabsf(r_target) * 1.25f + 0.12f);
            if (over_yawing)
            {
                yaw_angle = clamp(r_error * 0.14f, -0.16f, 0.16f);
            }
        }

        // Clearance is measured across the road. The racing line can
        // cross it steeply enough that the two lateral speeds have opposite
        // signs. Allow for rack lag before steering away from a closing edge.
        const float road_lateral_speed = planar(velocity).Dot(road_right);
        const float relative_speed = lateral_speed_now - m_pass_rate;
        auto predicted_center = [&](const RacingLine::Point& road, float time)
        {
            const float remaining = m_pass_target - m_pass_offset;
            const float shift = clamp(m_pass_rate * time, min(remaining, 0.0f), max(remaining, 0.0f));
            return road.offset + m_line_error + shift + relative_speed * min(time, 0.65f);
        };
        float blend = 0.0f;
        const auto& upcoming = m_line->GetPoint(m_line->IndexAt(m_distance + v_eff * t_preview, blend));
        const float edge_travel = predicted_center(upcoming, t_preview) - m_center_offset;
        float edge_guard_angle = 0.0f;
        if (road_lateral_speed < 0.3f)
        {
            const float push = clamp((0.9f - clearance_left - edge_travel) / 0.9f, 0.0f, 1.2f);
            edge_guard_angle += push * 0.07f;
        }
        if (road_lateral_speed > -0.3f)
        {
            const float push = clamp((0.9f - clearance_right + edge_travel) / 0.9f, 0.0f, 1.2f);
            edge_guard_angle -= push * 0.07f;
        }

        // Follow the planned sweep across the road. Extrapolating road-relative
        // velocity through a bend mistakes a normal exit for a trip into the wall.
        // Project only motion relative to the line and the lane change.
        float edge_speed = m_settings.max_speed;
        if (speed > 6.0f && on_road)
        {
            const float limit = m_model.CorneringLimit(speed);
            float strongest = 0.0f;
            for (int sample = 1; sample <= 12; ++sample)
            {
                const float time = rack_lead_s + sample * 0.1f;
                float fraction = 0.0f;
                const auto& road = m_line->GetPoint(m_line->IndexAt(m_distance + speed * time, fraction));
                const float center = predicted_center(road, time);
                const float left = body_half_width + 0.35f - road.room_left - center;
                const float right = body_half_width + 0.35f - road.room_right + center;
                const float intrusion = max(left, right);
                if (intrusion <= 0.0f) continue;
                const float direction = left > right ? 1.0f : -1.0f;
                const float correction = 2.0f * intrusion / ((time - rack_lead_s) * (time - rack_lead_s));
                const float demand = correction + direction * road.curvature * speed * speed;
                if (demand > limit)
                    edge_speed = min(edge_speed, speed * sqrtf(limit / demand));
                if (correction > fabsf(strongest)) strongest = direction * correction;
            }
            if (edge_guard_angle == 0.0f && strongest != 0.0f)
            {
                const float correction = clamp(strongest, -limit, limit);
                edge_guard_angle += atanf(wheelbase * correction * slip_gain / (speed * speed));
            }
        }

        // Active oversteer catch & countersteer
        const float demand         = clamp(fabsf(here.curvature) * speed * speed / max(m_model.CorneringLimit(speed), 1.0f), 0.15f, 1.0f);
        const float slip_threshold = m_model.slip_normal * demand * 1.30f + 0.055f;
        const bool tail_out        = body_slip * m_yaw_rate < 0.0f && fabsf(body_slip) > slip_threshold;
        const float rear_limit     = tail_out ? clamp((fabsf(body_slip) - slip_threshold) / 0.10f, 0.0f, 1.0f) : 0.0f;
        const bool oversteer       = rear_limit > 0.05f;
        const bool spinning        = fabsf(body_slip) > 0.58f;

        float wheel_angle_cmd = ff_angle + stanley_angle + yaw_angle + edge_guard_angle;
        if (oversteer)
        {
            const float excess = body_slip - copysignf(slip_threshold, body_slip);
            wheel_angle_cmd   += (excess * 1.15f + body_slip * 0.20f) * rear_limit;
        }

        // Convert the requested road angle through the actual steering links.
        const float curved = simulation ? simulation->rack_from_road_angle(wheel_angle_cmd)
            : clamp(tanf(clamp(wheel_angle_cmd, -1.2f, 1.2f)) / max(tanf(max_steer), 0.1f), -1.0f, 1.0f);
        const float steer_cmd = copysignf(powf(fabsf(curved), 1.0f / max(linearity, 0.1f)), curved);

        // Feed crisp target directly to the physical steering rack
        const float steer_blend = oversteer ? 1.0f : min(1.0f, delta_time * (22.0f + 18.0f * m_profile.steer_precision));
        m_steering             += (steer_cmd - m_steering) * steer_blend;

        // =========================================================================
        // Longitudinal control
        // =========================================================================
        // The backward pass has already propagated every braking zone.
        // Track its slope over a short preview, avoiding a second braking
        // distance calculation against points inside the reaction distance.
        const float preview = max(speed, 0.0f) * m_profile.reaction_time;
        const float reference = SpeedAt(m_distance + preview);
        const float span = max(4.0f, speed * 0.18f);
        const float next_speed = SpeedAt(m_distance + preview + span);
        const float plan_decel = (reference * reference - next_speed * next_speed) / (2.0f * span);
        float target_speed = reference;

        // If executing a tight off-line maneuver or recovering tracking error, respect cornering physics
        const float effective_kappa = max(fabsf(here.peak_curvature), fabsf(kappa_ff));
        if (fabsf(tracking_error) > 0.8f || fabsf(m_pass_offset) > 1.5f)
        {
            const float tight_cap = sqrtf(max(m_model.CorneringLimit(speed) * m_profile.corner_grip_use, 1.0f) / max(effective_kappa, 1e-5f));
            target_speed          = min(target_speed, tight_cap * 1.04f);
        }
        target_speed = min(target_speed, m_corridor_speed);

        // Available braking capacity at this instant (friction circle + aero drag + grade)
        const float lat_use_now     = clamp(m_model.lateral_use, 0.0f, 0.96f);
        const float brake_ellipse   = sqrtf(max(1.0f - lat_use_now * lat_use_now, 0.16f));
        const float brake_use       = min(1.0f, m_profile.brake_use + m_attack_bonus);
        const float drag            = m_model.AeroDragDecel(speed);
        const float grade           = gravity * here.grade;
        const float brake_capacity  = max(m_model.BrakingLimit(speed) * brake_use * brake_ellipse + drag + grade, 1.5f);

        float needed_decel = 0.0f;
        float follow_speed = numeric_limits<float>::max();
        if (m_blocker.found)
        {
            const float other    = max(m_blocker.speed, 0.0f);
            const float incoming = max(-m_blocker.speed, 0.0f);
            const float closing  = max(speed - other, 0.0f);
            const float time_gap = (live_traffic ? 0.85f : m_profile.follow_headway_s) + 0.25f * m_model.LowGripFactor();
            const float buffer   = live_traffic ? 3.0f : 1.6f;
            const float gap      = max(m_blocker.gap - buffer, 0.0f);
            const float room     = gap - other * time_gap;
            const float decel    = brake_capacity * (live_traffic ? 0.72f : 0.85f);
            // Close a moving gap at a rate that can be shed before reaching
            // the desired headway. Include the distance an opposing car
            // covers during our stop, even when it has just been spotted.
            const float reach    = sqrtf(incoming * incoming + 2.0f * decel * max(room - closing * 0.25f, 0.0f)) - incoming;
            // Respond to a braking leader while there is still room to
            // match its deceleration, before a large closing speed develops.
            const float brake_lead = m_blocker.decel * clamp(0.85f - gap / max(speed, 1.0f), 0.0f, 0.40f);
            // In a braking zone the lead car is shedding speed too. Even
            // a small speed difference can consume the entire gap through
            // a long wet stop. Limit the approach over the shared ramp.
            const float braking = max(m_model.BrakingLimit(speed), 2.0f);
            const float load = clamp(max(plan_decel, m_blocker.decel) / braking, 0.0f, 1.0f);
            const float duration = clamp(0.65f * speed / braking * load, 1.1f, 6.0f);
            const float approach = room > 0.0f ? min(reach, room / duration) : room * 0.90f;
            follow_speed = max(0.0f, other + approach - brake_lead);
            needed_decel = (closing * closing + 2.0f * closing * incoming) / (2.0f * max(gap - (closing + incoming) * 0.22f, 0.25f));
        }

        if (m_obstacle_gap < 1000.0f)
        {
            const float distance = max(m_obstacle_gap - 3.0f - max(speed, 0.0f) * 0.3f, 0.0f);
            follow_speed = min(follow_speed, sqrtf(2.0f * brake_capacity * distance));
            needed_decel = max(needed_decel, speed * speed / (2.0f * max(distance, 0.5f)));
        }
        target_speed = min(target_speed, follow_speed);

        // Relieve the front tires before a widening line turns into an
        // emergency stop. Reserve lateral grip to correct the path.
        if (tracking_error * kappa_ff < 0.0f && fabsf(tracking_error) > 0.45f && m_model.lateral_use > 0.72f)
        {
            const float reserve = clamp((fabsf(tracking_error) - 0.45f) * 0.12f, 0.0f, 0.14f);
            target_speed = min(target_speed, reference * (1.0f - reserve));
        }

        // Track-edge excursion prevention: arrest outward drift before a wheel leaves asphalt
        const bool near_edge = m_stats.road_clearance < 0.35f ||
            min(clearance_left + edge_travel, clearance_right - edge_travel) < 0.35f;
        target_speed = min(target_speed, max(6.0f, edge_speed));
        if (near_edge)
        {
            const float minimum = live_traffic && fabsf(here.curvature) > 0.025f ? 3.5f : 6.0f;
            target_speed = min(target_speed, max(minimum, speed * 0.82f));
        }

        // Deceleration feed-forward on the braking ramp and speed feedback
        // near the apex. Keep full power up to the braking point when below
        // the envelope, even if a faster car would already be on the brakes.
        const float speed_error = target_speed - speed;
        const float feed = target_speed < reference
            ? clamp(plan_decel - 3.5f * (reference - target_speed), 0.0f, brake_capacity)
            : clamp(plan_decel, -4.0f, brake_capacity);
        float demand_decel = feed - 3.5f * speed_error;
        if (needed_decel > brake_capacity * 0.70f)
            demand_decel = max(demand_decel, needed_decel);
        const float coast = drag + grade;
        float brake = clamp((demand_decel - coast) / max(m_model.brake_decel, 2.0f), 0.0f, 1.0f);
        float throttle = 0.0f;
        if (follow_speed < 0.5f)
            brake = max(brake, 0.4f);

        // True trail braking: bleed brake smoothly as turn-in lateral load builds so fronts turn and rears stay planted
        if (brake > 0.05f)
        {
            if (lat_use_now > 0.40f && m_model.front_use > 0.92f)
            {
                const float ease = clamp((m_model.front_use - 0.92f) / 0.08f, 0.0f, 1.0f);
                brake           *= 1.0f - ease * (0.28f + 0.14f * m_profile.trail_brake_blend);
            }
            if (m_model.rear_use > 0.84f && fabsf(applied_steering) > 0.12f)
            {
                const float ease = clamp((m_model.rear_use - 0.84f) / 0.12f, 0.0f, 1.0f);
                brake           *= 1.0f - ease * 0.45f;
            }
            if (oversteer && !spinning)
            {
                brake *= 1.0f - rear_limit * 0.70f;
            }
        }

        // Panic braking with the front tires already saturated makes
        // understeer worse. Leave room for the turn unless a collision
        // requires an emergency stop.
        if (lat_use_now > 0.65f && !spinning)
            brake = min(brake, 1.2f * brake_capacity / max(m_model.brake_decel, 2.0f));
        if (needed_decel > brake_capacity * 0.90f)
            brake = max(brake, clamp(needed_decel / brake_capacity, 0.0f, 1.0f));

        if (brake < 0.04f)
        {
            brake = 0.0f;
            const float drive = max(m_model.AccelLimit(speed) + coast, 1.0f);
            throttle = clamp((coast + 1.1f - feed + 6.0f * speed_error) / drive, 0.0f, 1.0f);
            if (speed_error > 0.5f && feed <= 0.0f)
                throttle = 1.0f;
            // Respect cornering traction circle on power exits without starving straight-line drive
            if (lat_use_now > 0.82f)
            {
                const float exit_room = sqrtf(max(1.0f - lat_use_now * lat_use_now, 0.0f));
                throttle             *= clamp(0.45f + exit_room * 1.15f, 0.40f, 1.0f);
            }
        }

        // Running wide in a corner: lift cleanly (and add subtle corrective trail brake if needed)
        const bool drifting_out = fabsf(here.curvature) > 0.004f && fabsf(tracking_error) > 0.9f && tracking_error * lateral_speed_now > 0.0f;
        const float wide        = drifting_out ? clamp((fabsf(tracking_error) - 0.9f) * 0.45f + fabsf(lateral_speed_now) * 0.22f, 0.0f, 1.0f) : 0.0f;
        throttle               *= 1.0f - wide;
        if (drifting_out && lat_use_now < 0.92f)
        {
            brake = max(brake, clamp((fabsf(tracking_error) - 0.9f) * 0.22f, 0.0f, 0.75f));
        }

        // Oversteer & spin recovery
        if (spinning)
        {
            brake    = 1.0f;
            throttle = 0.0f;
        }
        else if (oversteer)
        {
            throttle *= 1.0f - rear_limit * 0.65f;
        }

        if (!on_road)
        {
            throttle *= 0.65f;
        }

        // Threshold braking monitor: protect against sustained four-wheel lock while allowing ABS to work at full force
        float slip_load = 0.0f, load_sum = 0.0f;
        for (uint32_t w = 0; w < wheel_count; w++)
        {
            const WheelIndex wheel = static_cast<WheelIndex>(w);
            if (CarPhysics::Get(*physics).IsWheelGrounded(wheel))
            {
                const float load  = CarPhysics::Get(*physics).GetWheelTireLoad(wheel);
                slip_load        += min(CarPhysics::Get(*physics).GetWheelSlipRatio(wheel), 0.0f) * load;
                load_sum         += load;
            }
        }
        const float wheel_lock = load_sum > 1.0f ? slip_load / load_sum : 0.0f;
        const float lock_slip  = max(m_model.peak_slip * 4.5f, 0.35f);
        if (brake > 0.0f && wheel_lock < -lock_slip)
        {
            m_brake_limit = max(min(m_brake_limit, brake) - delta_time * 2.5f, 0.60f);
        }
        else if (wheel_lock > -lock_slip * 0.85f)
        {
            m_brake_limit = min(m_brake_limit + delta_time * 3.0f, 1.0f);
        }
        brake = min(brake, wheel_lock < -0.78f ? 0.35f : m_brake_limit);

        // Crisp throttle application (scaled by difficulty commit) & instant lift
        const float throttle_up_rate = 10.0f + 24.0f * m_profile.throttle_commit;
        const float throttle_rate    = throttle > m_throttle ? throttle_up_rate : 40.0f;
        m_throttle                  += (throttle - m_throttle) * min(1.0f, delta_time * throttle_rate);
        m_brake                      = brake;

        // Apply pedals, steering, and DRS
        const float steering_input = fabsf(m_steering) > 1e-4f ? copysignf(deadzone + (1.0f - deadzone) * min(fabsf(m_steering), 1.0f), m_steering) : 0.0f;
        m_car->SetSteering(steering_input);
        m_car->SetThrottle(brake > 0.02f ? 0.0f : m_throttle);
        m_car->SetBrake(brake);
        m_car->SetHandbrake(0.0f);
        if (m_model.drs_available)
        {
            const bool deploy_drs = brake < 0.01f && m_throttle > 0.85f && speed > 32.0f && !here.in_corner && fabsf(here.curvature) < 0.0025f && here.straight_ahead > 55.0f;
            CarPhysics::Get(*physics).SetDrsActive(deploy_drs);
        }

        // =========================================================================
        // Update the car model and learn from each corner
        // =========================================================================
        // Understeer gradient learning
        if (speed > 15.0f && fabsf(steer_cmd - m_steering) < 0.04f && fabsf(m_steering - applied_steering) < 0.03f && !oversteer)
        {
            const float achieved  = fabsf(m_yaw_rate) / speed;
            const float rack = powf(fabsf(applied_steering), linearity);
            const float commanded = (simulation ? tanf(simulation->road_angle_from_rack(rack)) : tanf(max_steer) * rack) / wheelbase;
            if (commanded > 0.0005f && achieved > 0.0002f && fabsf(lateral_accel) > 1.0f && m_model.front_use < 0.94f)
            {
                const float measured = clamp((commanded / achieved - 1.0f) / (speed * speed), 0.0f, 0.004f);
                m_model.understeer  += (measured - m_model.understeer) * min(1.0f, delta_time * 0.5f);
            }
        }

        // Chassis balance & natural cornering slip angle learning
        const bool steady = brake < 0.05f && fabsf(tracking_error) < 1.0f && !oversteer;
        if (on_road && steady && speed > 12.0f && fabsf(here.curvature) > 0.003f && m_model.lateral_use > 0.55f && m_model.lateral_use < 0.96f)
        {
            const float total     = m_model.grip_lateral * car::lateral_speed_factor(speed) * (1.0f + m_model.aero * speed * speed);
            const float reach     = fabsf(lateral_accel) / m_model.lateral_use / max(total, 0.1f);
            m_model.balance      += (clamp(reach, 0.65f, 1.02f) - m_model.balance) * min(1.0f, delta_time * 0.35f);
            m_model.slip_normal  += (clamp(fabsf(body_slip) / m_model.lateral_use, 0.02f, 0.25f) - m_model.slip_normal) * min(1.0f, delta_time * 0.35f);
        }

        // Braking & acceleration telemetry learning
        const float raw_long_accel = (speed - m_previous_speed) / max(delta_time, 1e-4f);
        m_decel                   += (-raw_long_accel - m_decel) * min(1.0f, delta_time * 10.0f);
        m_accel                   += (raw_long_accel - m_accel) * min(1.0f, delta_time * 8.0f);
        m_full_brake_time          = brake >= 0.90f ? m_full_brake_time + delta_time : 0.0f;
        if (on_road && m_full_brake_time > 0.25f && speed > 14.0f && fabsf(here.curvature) < 0.003f && wheel_lock > -0.35f && fabsf(body_slip) < 0.06f)
        {
            const float possible      = m_model.grip_lateral * m_model.long_ratio * car::longitudinal_speed_factor(speed) * (1.0f + m_model.aero * speed * speed);
            const float tire_decel    = max(m_decel - m_model.AeroDragDecel(speed) - gravity * here.grade, 1.0f);
            const float measured      = clamp(tire_decel / max(possible, 0.1f), 0.35f, 1.15f);
            m_model.brake_efficiency += (measured - m_model.brake_efficiency) * min(1.0f, delta_time * (measured < m_model.brake_efficiency ? 1.0f : 0.4f));
        }
        m_previous_speed = speed;

        // Dynamic roll limit protection (refined downward immediately if a tall car leans hard)
        if (fabsf(vehicle->GetRight().y) > 0.17f && speed > 7.0f && fabsf(lateral_accel) > 3.0f)
        {
            m_model.roll_limit = min(m_model.roll_limit, fabsf(lateral_accel) * 0.88f);
            plan_here.trouble  = true;
        }

        // Rebuild velocity profile if the learned car model moved meaningfully
        m_rebuild_time += delta_time;
        if (m_rebuild_time > 0.5f)
        {
            m_rebuild_time = 0.0f;
            if (fabsf(m_model.Key() - m_plan_key) > m_plan_key * 0.015f)
            {
                BuildPlan();
            }
        }

        // Record sector utilization and trouble flags for lap-to-lap learning
        m_lap_error_max          = max(m_lap_error_max, fabsf(tracking_error));
        plan_here.max_use_seen   = max(plan_here.max_use_seen, max(m_model.front_use, m_model.rear_use));
        plan_here.max_error_seen = max(plan_here.max_error_seen, fabsf(tracking_error));
        const bool off_road      = m_stats.road_clearance < -0.15f;
        m_saturated_time         = m_model.front_use > 0.98f && drifting_out ? m_saturated_time + delta_time : 0.0f;
        if (fabsf(tracking_error) > 1.8f || (oversteer && rear_limit >= 0.95f) || m_saturated_time > 0.25f || off_road)
        {
            plan_here.trouble = true;
        }
        if (!m_excursion && fabsf(tracking_error) > 3.5f)
        {
            m_excursion = true;
            SP_LOG_WARNING("ai_driver %s: wide at %.0f m, err %.1f m, clr %.1f m, speed %.0f km/h, target %.0f km/h, brk %.2f, thr %.2f, use f %.2f r %.2f",
                m_name.c_str(), m_distance, tracking_error, m_stats.road_clearance, speed * 3.6f, target_speed * 3.6f, brake, m_throttle, m_model.front_use, m_model.rear_use);
        }
        else if (m_excursion && fabsf(tracking_error) < 1.2f)
        {
            m_excursion = false;
        }

        m_stats.speed_kmh      = speed * 3.6f;
        m_stats.target_kmh     = target_speed * 3.6f;
        m_stats.distance       = m_distance;
        m_stats.line_error     = m_line_error;
        m_stats.front_use      = m_model.front_use;
        m_stats.rear_use       = m_model.rear_use;
        m_stats.body_slip      = body_slip;
        m_stats.lateral_g      = fabsf(lateral_accel) / gravity;
        m_stats.longitudinal_g = m_accel / gravity;

        // Lap completion
        if (m_line->IsClosed() && previous_index > count * 3 / 4 && m_index < count / 4 && m_stats.lap_time > 10.0f)
        {
            CompleteLap();
        }

        // Recovery safety net (stuck, flipped, backwards, or far off-road)
        // Yielding at a junction is deliberate, including when the car
        // crossing our path is coming from the opposite direction.
        const bool yielding = live_traffic && follow_speed < 1.5f && m_obstacle_gap > 10.0f && m_blocker.gap > 0.0f;
        const bool queued = m_blocker.found && m_blocker.gap < 10.0f && (m_blocker.can_queue || yielding);
        m_stuck_time      = speed < 1.0f && !queued ? m_stuck_time + delta_time : 0.0f;
        m_upside_time     = vehicle->GetUp().y < 0.3f ? m_upside_time + delta_time : 0.0f;
        m_wrong_way_time  = flat_forward.Dot(m_line->DirectionAt(m_index)) < -0.2f ? m_wrong_way_time + delta_time : 0.0f;
        const bool lost   = m_center_offset < -here.room_left - 15.0f || m_center_offset > here.room_right + 15.0f;
        if (m_stuck_time > 3.0f || m_upside_time > 2.0f || m_wrong_way_time > 2.5f || lost)
        {
            if (m_recovery_retry_time > 0.0f)
            {
                m_car->SetThrottle(0.0f);
                m_car->SetBrake(1.0f);
                return;
            }
            size_t index = m_line->Wrap(static_cast<int64_t>(m_index) - 5);
            bool clear   = false;
            for (int attempt = 0; attempt < 30 && !clear; ++attempt)
            {
                index = m_line->Wrap(static_cast<int64_t>(m_index) - 5 - attempt * 5);
                clear = IsRecoveryClear(m_car, m_line->GetPoint(index).position);
            }
            if (!clear)
            {
                m_recovery_retry_time = 0.5f;
                m_car->SetThrottle(0.0f);
                m_car->SetBrake(1.0f);
                return;
            }
            SP_LOG_WARNING("ai_driver %s: recovering at %.0f m (stuck %.1f s, upside %.1f s, wrong way %.1f s, offset %.1f m)",
                m_name.c_str(), m_distance, m_stuck_time, m_upside_time, m_wrong_way_time, m_center_offset);
            if (m_settings.learning)
            {
                for (int64_t k = -50; k <= 10; k++)
                {
                    float& scale = m_plan[m_line->Wrap(static_cast<int64_t>(m_index) + k)].grip_scale;
                    scale        = max(scale * 0.90f, 0.65f);
                }
                BuildPlan();
            }
            plan_here.trouble = true;
            RecoverAt(index);
            return;
        }

        m_trace_time += delta_time;
        if (m_trace && m_trace_time >= 0.05f)
        {
            m_trace_time = 0.0f;
            fprintf(m_trace, "%.3f,%u,%.1f,%.2f,%.2f,%.2f,%.3f,%.5f,%.5f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.4f,%.2f,%.2f,%d,%.2f,%d,%.3f,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n",
                m_stats.lap_time, m_stats.lap, m_distance, speed, target_speed, plan_here.speed, tracking_error, here.curvature, kappa_ff, m_steering, m_throttle, brake,
                m_model.front_use, m_model.rear_use, m_model.lateral_use, body_slip, lateral_accel, m_accel, oversteer ? 1 : 0, wide, CarPhysics::Get(*physics).GetCurrentGear(),
                m_stats.road_clearance, near_edge ? 1 : 0, m_pass_offset, m_pass_target, m_pass_rate, lateral_speed_now, m_center_offset,
                brake_capacity, needed_decel, m_model.CorneringLimit(speed), min(follow_speed, m_settings.max_speed), applied_steering, road_lateral_speed);
        }

        m_log_time += delta_time;
        if (m_settings.verbose && m_log_time >= 1.0f)
        {
            m_log_time = 0.0f;
            SP_LOG_INFO("ai_driver %s [%s]: lap %u %.1f s, %.0f m, speed %.0f / %.0f km/h, err %.2f m, clr %.2f m, thr %.2f, brk %.2f, str %.2f, use f %.2f r %.2f, slip %.3f",
                m_name.c_str(), AiDifficultyDisplayName(m_settings.difficulty), m_stats.lap + 1, m_stats.lap_time, m_distance,
                m_stats.speed_kmh, m_stats.target_kmh, tracking_error, m_stats.road_clearance, m_throttle, brake, m_steering,
                m_model.front_use, m_model.rear_use, body_slip);
        }
    }

    void AiDriver::CompleteLap()
    {
        const size_t count = m_plan.size();
        size_t trouble     = 0;
        for (const Plan& plan : m_plan)
        {
            trouble += plan.trouble ? 1 : 0;
        }

        if (m_settings.learning)
        {
            vector<uint8_t> penalized(count, 0);
            for (size_t i = 0; i < count; i++)
            {
                if (m_plan[i].trouble)
                {
                    for (int64_t k = -35; k <= 8; k++)
                    {
                        penalized[m_line->Wrap(static_cast<int64_t>(i) + k)] = 1;
                    }
                }
            }
            for (size_t i = 0; i < count; i++)
            {
                float& scale = m_plan[i].grip_scale;
                if (penalized[i])
                {
                    scale = max(scale * 0.94f, 0.65f);
                }
                else if (m_plan[i].max_use_seen < 0.90f && m_plan[i].max_error_seen < 0.8f)
                {
                    // Clean sector with spare tire headroom: gradually push harder
                    scale = min(scale * 1.02f, 1.08f);
                }
                else
                {
                    scale = min(scale * 1.005f, 1.06f);
                }
            }

            vector<float> smoothed(count);
            for (size_t i = 0; i < count; i++)
            {
                float sum = 0.0f;
                for (int64_t k = -4; k <= 4; k++)
                {
                    sum += m_plan[m_line->Wrap(static_cast<int64_t>(i) + k)].grip_scale;
                }
                smoothed[i] = sum / 9.0f;
            }
            for (size_t i = 0; i < count; i++)
            {
                m_plan[i].grip_scale = smoothed[i];
            }
            BuildPlan();
        }
        for (Plan& plan : m_plan)
        {
            plan.trouble        = false;
            plan.max_use_seen   = 0.0f;
            plan.max_error_seen = 0.0f;
        }

        if (m_timing)
        {
            m_stats.lap++;
            m_stats.last_lap_time = m_stats.lap_time;
            if (m_stats.best_lap_time <= 0.0f || m_stats.lap_time < m_stats.best_lap_time)
            {
                m_stats.best_lap_time = m_stats.lap_time;
            }
            SP_LOG_INFO("ai_driver %s [%s]: lap %u %.3f s (best %.3f s), max err %.2f m, offroad %.2f s, overtakes %u, resets %u, ideal %.2f s",
                m_name.c_str(), AiDifficultyDisplayName(m_settings.difficulty), m_stats.lap, m_stats.last_lap_time, m_stats.best_lap_time,
                m_lap_error_max, m_stats.offroad_time, m_stats.overtakes, m_stats.resets, m_stats.ideal_lap);
        }
        else
        {
            SP_LOG_INFO("ai_driver %s: out lap done, timing from here", m_name.c_str());
        }
        m_timing         = true;
        m_stats.lap_time = 0.0f;
        m_lap_error_max  = 0.0f;
    }
}
