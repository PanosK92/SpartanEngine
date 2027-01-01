/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============
#include "pch.h"
#include "car_simulation.h"
#include "car_engine_mounts.h"
#include "../physics/physics_step.h"
#include <physx/PxPhysicsAPI.h>
#include <physx/extensions/PxGearJoint.h>
#include <physx/cooking/PxCooking.h>
#include "../../third_party/pugixml/pugixml.hpp"
#include <filesystem>
#include <memory>
#include <cfloat>
#include <cmath>
#ifdef SPARTAN_VALIDATION_CONTACT
#include "tire_comparison.h"
#endif
#ifdef _WIN32
#include <Windows.h>
#endif
//=======================

namespace car
{
    // Live vehicles advance once per PhysX tick. The validation rig can supply
    // longer ticks, so subdivide those uniformly for every vehicle solver.
    static int integration_steps(float dt)
    {
        if (dt <= spartan::physics_step::seconds) return 1;
        const float ticks = dt * spartan::physics_step::hz;
        // A rounded whole multiple of the tick must not trigger another step.
        return static_cast<int>(ceilf(ticks - 2.0f * FLT_EPSILON * ticks));
    }


    Simulation::~Simulation()
    { close_telemetry(); destroy(); }


    PxRigidDynamic* Simulation::get_body() const
    { return body; }


    const config& Simulation::get_config() const
    { return cfg; }


    config& Simulation::get_config()
    { return cfg; }


    const car_preset& Simulation::get_spec() const
    { return spec; }


    car_preset& Simulation::get_spec()
    { return spec; }


    const car_preset& Simulation::get_base_spec() const
    { return base_spec; }


    const active_upgrades& Simulation::get_upgrades() const
    { return upgrades; }


    active_upgrades& Simulation::get_upgrades()
    { return upgrades; }


    const wheel& Simulation::get_wheel_state(int i) const
    { return wheels[PxClamp(i, 0, wheel_count - 1)]; }


    wheel& Simulation::get_wheel_state(int i)
    { return wheels[PxClamp(i, 0, wheel_count - 1)]; }


    const multibody_state& Simulation::get_multibody_state() const
    { return multibody; }


    bool Simulation::get_log_to_file() const
    { return log_to_file; }


    void Simulation::set_log_to_file(bool enabled)
    {
        log_to_file = enabled;
        if (!enabled)
        {
            close_telemetry();
        }
    }


    bool Simulation::get_rev_limiter_active() const
    { return rev_limiter_active; }


    float Simulation::get_clutch() const
    { return clutch; }


    float Simulation::get_engine_rotation() const
    { return crank_cycle >= PxTwoPi ? crank_cycle - PxTwoPi : crank_cycle; }


    void Simulation::advance_visual_rotations(float dt)
    {
        auto advance = [dt](float& angle, float speed, float period = PxTwoPi)
        {
            if (std::isfinite(speed)) angle = fmodf(angle + speed * dt, period);
            if (!std::isfinite(angle)) angle = 0;
        };
        visual_rotations.combustion_cycle = crank_cycle;
        if (spec.turbo_enabled && spec.forced_induction != 0)
            advance(visual_rotations.supercharger, engine_rpm * PxTwoPi / 60.0f * spec.supercharger_drive_ratio);
        advance(visual_rotations.gearbox_input, gearbox_input_angular_velocity);
        for (int gear = 0; gear < max_gears; ++gear)
            if (gear < spec.gear_count && fabsf(spec.gear_ratios[gear]) > 0.001f)
                advance(visual_rotations.gearbox_gears[gear], gearbox_input_angular_velocity / spec.gear_ratios[gear]);
        const float driven_speed = get_average_driven_angular_velocity(false);
        // The output shafts are geared to the wheels even in neutral.
        // Integrate their own phases so selecting another pinion cannot
        // rescale the accumulated angle or jump at a wheel revolution.
        for (int g = 0; g < spec.gear_count; ++g)
        {
            advance(visual_rotations.gearbox_outputs[g], -driven_speed * spec.output_ratio(g));
            advance(visual_rotations.pinions[g], driven_speed * spec.pinion_ratio(g));
        }
        advance(visual_rotations.motor, driven_speed * spec.final_drive);
    }

    void Simulation::set_simulation_enabled(bool enabled)
    {
            if (simulation_enabled == enabled)
            {
                return;
            }
            previous_axle_dt = 0;
            auto set_body_queries_enabled = [this](bool query_enabled)
            {
                if (!body)
                {
                    return;
                }
                std::vector<PxShape*> shapes(body->getNbShapes());
                if (!shapes.empty())
                {
                    body->getShapes(shapes.data(), static_cast<PxU32>(shapes.size()));
                    for (PxShape* shape : shapes)
                    {
                        shape->setFlag(PxShapeFlag::eSCENE_QUERY_SHAPE, query_enabled);
                    }
                }
            };
            if (!enabled)
            {
                clear_force_accumulators();
                set_body_queries_enabled(false);
            }
            simulation_enabled = enabled;
            if (body)
            {
                body->setActorFlag(PxActorFlag::eDISABLE_SIMULATION, !enabled);
            }
            for (int i = 0; i < multibody.actor_count; i++)
            {
                if (multibody.actors[i])
                {
                    multibody.actors[i]->setActorFlag(PxActorFlag::eDISABLE_SIMULATION, !(enabled && mechanism_simulation_enabled));
                }
            }
            if (enabled)
            {
                set_body_queries_enabled(true);
            }
    }

    void Simulation::set_mechanism_simulation_enabled(bool enabled)
    {
            if (mechanism_simulation_enabled != enabled) previous_axle_dt = 0;
            mechanism_simulation_enabled = enabled;
            // Cheap traffic has no suspension constraints. Keeping full iterations on its
            // chassis makes its contact island pay the full closed-loop budget.
            // Restore that budget before enabling the physical suspension again.
            if (body)
            {
                body->setSolverIterationCounts(enabled ? suspension_position_iterations : 4,
                                               enabled ? suspension_velocity_iterations : 1);
            }
            for (int i = 0; i < multibody.actor_count; i++)
            {
                if (multibody.actors[i])
                {
                    multibody.actors[i]->setActorFlag(PxActorFlag::eDISABLE_SIMULATION, !(simulation_enabled && enabled));
                }
            }
    }

    bool Simulation::has_multibody() const
    {
            return multibody.initialized && multibody.actor_count > 0;
    }

    bool Simulation::ensure_multibody(PxPhysics* physics, PxScene* scene)
    {
            if (has_multibody())
            {
                return true;
            }
            return create_multibody(physics, scene, true);
    }


    void Simulation::set_assembly_pose(const PxTransform& pose)
    {
            if (!body || !pose.isValid())
            {
                return;
            }
            // at kilometre coordinates the read back pose and any delta composed from it carry rounding noise,
            // applied every editor frame that noise walks the mechanism off the chassis, so measure from the
            // last requested pose while the body still sits there and skip requests that did not change
            const PxTransform read_back = body->getGlobalPose();
            const bool at_anchor = assembly_anchor_valid &&
                (read_back.p - assembly_anchor.p).magnitudeSquared() < 1e-6f &&
                fabsf(read_back.q.dot(assembly_anchor.q)) > 1.0f - 1e-6f;
            const PxTransform current = at_anchor ? assembly_anchor : read_back;
            assembly_anchor = pose;
            assembly_anchor_valid = true;
            body->setGlobalPose(pose);
            if (can_apply_force(body))
            {
                body->setLinearVelocity(PxVec3(0));
                body->setAngularVelocity(PxVec3(0));
            }
            if (!current.isValid())
            {
                return;
            }
            if ((pose.p - current.p).magnitudeSquared() < 1e-10f && fabsf(pose.q.dot(current.q)) > 1.0f - 1e-7f)
            {
                return;
            }
            // The wheel speed discontinuity on teleport is not an external torque.
            previous_axle_dt = 0;
            const PxTransform delta = pose * current.getInverse();
            for (int i = 0; i < multibody.actor_count; i++)
            {
                if (PxRigidDynamic* actor = multibody.actors[i])
                {
                    actor->setGlobalPose(delta * actor->getGlobalPose());
                    if (can_apply_force(actor))
                    {
                        actor->setLinearVelocity(PxVec3(0));
                        actor->setAngularVelocity(PxVec3(0));
                    }
                }
            }
    }


    void Simulation::clear_force_accumulators()
    {
            // skip disabled or released actors, clearForce crashes once eDISABLE_SIMULATION is set
            if (can_apply_force(body))
            {
                body->clearForce();
                body->clearTorque();
            }
            for (int i = 0; i < multibody.actor_count; i++)
            {
                if (can_apply_force(multibody.actors[i]))
                {
                    multibody.actors[i]->clearForce();
                    multibody.actors[i]->clearTorque();
                }
            }
    }


    bool Simulation::is_finite_vec(const PxVec3& v)
    {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }


    bool Simulation::can_apply_force(PxRigidDynamic* body)
    {
            return body && body->getScene() && !body->getActorFlags().isSet(PxActorFlag::eDISABLE_SIMULATION) && !body->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC);
    }


    void Simulation::safe_add_force(PxRigidDynamic* body, const PxVec3& force, PxForceMode::Enum mode )
    {
            if (!can_apply_force(body))
            {
                return;
            }
            if (!is_finite_vec(force))
            {
                if (!suspension_recovery_latched)
                {
                    SP_LOG_WARNING("dropping non finite force (%.3f, %.3f, %.3f) before addForce", force.x, force.y, force.z);
                }
                return;
            }
            body->addForce(force, mode);
    }


    void Simulation::safe_add_torque(PxRigidDynamic* body, const PxVec3& torque, PxForceMode::Enum mode )
    {
            if (!can_apply_force(body))
            {
                return;
            }
            if (!is_finite_vec(torque))
            {
                if (!suspension_recovery_latched)
                {
                    SP_LOG_WARNING("dropping non finite torque (%.3f, %.3f, %.3f) before addTorque", torque.x, torque.y, torque.z);
                }
                return;
            }
            body->addTorque(torque, mode);
    }


    void Simulation::safe_add_force_at_pos(PxRigidDynamic* body, const PxVec3& force, const PxVec3& pos, PxForceMode::Enum mode )
    {
            if (!can_apply_force(body))
            {
                return;
            }
            if (!is_finite_vec(force))
            {
                if (!suspension_recovery_latched)
                {
                    SP_LOG_WARNING("dropping non finite force (%.3f, %.3f, %.3f) before addForceAtPos", force.x, force.y, force.z);
                }
                return;
            }
            if (!is_finite_vec(pos))
            {
                if (!suspension_recovery_latched)
                {
                    SP_LOG_WARNING("dropping non finite position (%.3f, %.3f, %.3f) before addForceAtPos", pos.x, pos.y, pos.z);
                }
                return;
            }
            PxRigidBodyExt::addForceAtPos(*body, force, pos, mode);
    }


    bool Simulation::is_in_reverse()
    { return current_gear == 0; }


    bool Simulation::is_brake_reverse_throttle()
    { return is_in_reverse() && !manual_shifting; }


    bool Simulation::is_in_neutral()
    { return current_gear == 1; }


    bool Simulation::is_in_forward_gear()
    { return current_gear >= 2; }


    bool Simulation::sanitize_float(float& v, float fallback )
    {
            if (!std::isfinite(v))
            {
                v = fallback;
                return true;
            }
            return false;
    }


    bool Simulation::sanitize_vec(PxVec3& v, const PxVec3& fallback )
    {
            bool fixed = false;
            if (!std::isfinite(v.x))
            {
                v.x = fallback.x;
                fixed = true;
            }
            if (!std::isfinite(v.y))
            {
                v.y = fallback.y;
                fixed = true;
            }
            if (!std::isfinite(v.z))
            {
                v.z = fallback.z;
                fixed = true;
            }
            return fixed;
    }


    bool Simulation::sanitize_wheel_state(int i)
    {
            if (i < 0 || i >= wheel_count)
            {
                return false;
            }
            wheel& w = wheels[i];
            bool fixed = false;
            fixed |= sanitize_float(w.compression);
            fixed |= sanitize_float(w.compression_velocity);
            fixed |= sanitize_float(w.angular_velocity);
            fixed |= sanitize_float(w.rotation);
            fixed |= sanitize_float(w.tread_phase);
            fixed |= sanitize_float(w.tire_load);
            fixed |= sanitize_float(w.slip_angle);
            fixed |= sanitize_float(w.slip_ratio);
            fixed |= sanitize_float(w.lateral_force);
            fixed |= sanitize_float(w.longitudinal_force);
            fixed |= sanitize_float(w.net_torque);
            fixed |= sanitize_vec(w.contact_point);
            fixed |= sanitize_vec(w.contact_normal, PxVec3(0, 1, 0));
            fixed |= sanitize_float(w.wear);
            for (float& wear : w.sector_wear) fixed |= sanitize_float(wear);
            fixed |= sanitize_float(w.brake_temp);
            fixed |= sanitize_float(w.thermal.surface[0]);
            fixed |= sanitize_float(w.thermal.surface[1]);
            fixed |= sanitize_float(w.thermal.surface[2]);
            fixed |= sanitize_float(w.thermal.core);
            for (float& t : w.thermal.belt) fixed |= sanitize_float(t);
            for (auto& sector : w.thermal.offset)
                for (float& t : sector) fixed |= sanitize_float(t);
            fixed |= sanitize_float(w.effective_radius);
            fixed |= sanitize_float(w.dynamic_camber);
            fixed |= sanitize_float(w.dynamic_toe);
            fixed |= sanitize_float(w.bump_steer);
            fixed |= sanitize_float(w.motion_ratio);
            fixed |= sanitize_float(w.drive_torque);
            return fixed;
    }


    bool Simulation::is_front(int i) const
    { return i == front_left || i == front_right; }


    bool Simulation::is_rear(int i)
    { return i == rear_left || i == rear_right; }


    bool Simulation::set_four_wheel_drive(bool engaged)
    {
        if (!spec.part_time_4wd || !body || body->getLinearVelocity().magnitudeSquared() > 0.25f)
            return false;
        for (const auto& w : wheels)
            if (fabsf(w.angular_velocity * w.effective_radius) > 0.5f) return false;

        four_wheel_drive = engaged;
        previous_axle_dt = 0;
        center_slip_rad_s = center_transfer_nm = 0;
        return true;
    }

    bool Simulation::is_driven(int i)
    {
            if (active_drivetrain() == 0)
            {
                return is_rear(i);
            }
            if (spec.drivetrain_type == 1)
            {
                return is_front(i);
            }
            return true;
    }


    float Simulation::lerp(float a, float b, float t)
    { return a + (b - a) * t; }


    float Simulation::exp_decay(float rate, float dt)
    { return 1.0f - expf(-rate * dt); }


    bool Simulation::is_valid_wheel(int i)
    { return i >= 0 && i < wheel_count; }


    void Simulation::clear_abs_state()
    {
            split_brake_time = 0;
            for (int i = 0; i < wheel_count; i++)
            {
                abs_active[i] = false;
                abs_pressure[i] = 1.0f;
                abs_lock_pressure[i] = 1.0f;
                abs_slip[i] = 0.0f;
                abs_releasing[i] = false;
            }
    }


    float Simulation::get_steering_speed_limit()
    {
            float speed_kmh = body ? body->getLinearVelocity().magnitude() * 3.6f : 0.0f;
            float speed_factor = PxClamp(speed_kmh / PxMax(spec.assists.steering_speed_reference, 1.0f), 0.0f, 1.0f);
            return 1.0f - spec.assists.steering_speed_reduction * speed_factor;
    }


    // Kinematic steering map at design ride. Tire forces still use the
    // live upright orientations, including compliance and bump steer.
    float Simulation::road_angle_from_rack(float fraction) const
    {
        constexpr int n = decltype(multibody)::rack_intervals;
        const auto& angles = multibody.rack_angles;
        if (!multibody.rack_joint) return atanf(fraction * tanf(spec.max_steer_angle));
        const float index = PxMin(fabsf(fraction), 1.0f) * n;
        const int i = PxMin(int(index), n - 1);
        return copysignf(angles[i] + (angles[i + 1] - angles[i]) * (index - i), fraction);
    }

    float Simulation::rack_from_road_angle(float angle) const
    {
        constexpr int n = decltype(multibody)::rack_intervals;
        const auto& angles = multibody.rack_angles;
        if (!multibody.rack_joint)
            return tanf(PxClamp(angle, -spec.max_steer_angle, spec.max_steer_angle)) / tanf(spec.max_steer_angle);
        const float a = fabsf(angle);
        for (int i = 1; i <= n; ++i)
        {
            if (a > angles[i]) continue;
            const float t = (a - angles[i - 1]) / (angles[i] - angles[i - 1]);
            return copysignf((i - 1 + t) / n, angle);
        }
        return copysignf(1.0f, angle);
    }

    void Simulation::update_steering(float dt)
    {
        steering_assist_active = false;
        const float raw = input_target.steering;
        if (input_target.direct_rack)
        {
            // A wheel already measures column position. Undo the gamepad
            // curve so the physical rack tracks that fraction of its travel.
            // Keep a device handover or a discontinuous axis sample from
            // teleporting a stiff joint drive across its mechanical travel.
            const float position = copysignf(powf(fabsf(input.steering), spec.steering_linearity), input.steering);
            // The wheel has already been turned by the driver. Only reject
            // discontinuities beyond NHTSA's measured peak handwheel speed
            // (DOT HS 809 875, Table 5.3). Stick slew is a separate control.
            constexpr float peak_degrees_per_second = 1819.0f;
            const float step = peak_degrees_per_second * dt / handwheel_lock_degrees;
            const float command = position + PxClamp(raw - position, -step, step);
            input.steering = copysignf(powf(fabsf(command), 1.0f / spec.steering_linearity), command);
            return;
        }
        if (parked)
        {
            const float step = spec.steering_rate * dt;
            input.steering += PxClamp(raw - input.steering, -step, step);
            return;
        }
        const float deadzone = PxClamp(spec.steering_deadzone, 0.0f, 0.95f);
        const float stick = copysignf(PxMax(fabsf(raw) - deadzone, 0.0f) / (1.0f - deadzone), raw);
        const float limit = get_steering_speed_limit();
        // Use the full stick travel even at speed. Clipping it left the outer half
        // of the stick unable to make fine corrections on a loaded front axle.
        float target = stick * limit;
        float rate = spec.steering_rate * (input.steering * (target - input.steering) < 0.0f ? 1.0f : limit);

        if (limit < 1.0f && input_target.handbrake <= spec.input_deadzone &&
            body && wheels[front_left].grounded && wheels[front_right].grounded)
        {
            // A position-controlled rack cannot unwind under caster like a loose
            // steering wheel. During oversteer allow the driver to reach the rolling
            // direction of the front axle and steer beyond it to arrest the yaw.
            const PxTransform pose = body->getGlobalPose();
            const PxVec3 front = (wheel_offsets[front_left] + wheel_offsets[front_right]) * 0.5f;
            const PxVec3 velocity = pose.q.rotateInv(actor_point_velocity(body, pose.transform(front)));
            const float yaw = pose.q.rotateInv(body->getAngularVelocity()).y;
            if (velocity.z > 2.0f)
            {
                const float heading = atan2f(velocity.x, velocity.z);
                // Heading of the velocity vector rotates at a_perp / speed.
                // Its difference from chassis yaw tells us whether body slip
                // is building or recovering, even in a steady, tight corner.
                const auto v = pose.q.rotateInv(body->getLinearVelocity());
                const float course_rate = (v.z * lateral_accel - v.x * longitudinal_accel)
                    / PxMax(v.z * v.z + v.x * v.x, 25.0f);
                const float side = copysignf(1.0f, yaw);
                const float lead = PxClamp((yaw - course_rate) * 0.16f, -0.09f, 0.09f);
                const float predicted = -side * PxMax(0.0f, side * (lead - heading));
                // A rear breakaway can precede visible slip at the steering
                // axle. Use the rear contact velocity to bring the rack back
                // toward the rolling direction before running out of lock.
                const float rear_heading = atan2f(velocity.x - cfg.wheelbase * yaw, velocity.z);
                const float rear_excess = PxMax(fabsf(rear_heading) - 0.12f, 0.0f);
                const float slide = PxClamp(PxMax(fabsf(heading) - 0.025f, rear_excess) / 0.12f, 0.0f, 1.0f);
                const float yaw_weight = PxClamp(fabsf(yaw) / 0.12f, 0.0f, 1.0f);
                // Fade through zero front slip. The rear axle can still be
                // sliding here, so a sign test would drop the correction in
                // one tick and then reapply it as the car oscillated.
                const float onset = PxClamp(0.5f - side * heading / 0.10f, 0.0f, 1.0f);
                const float engagement = onset * onset * (3.0f - 2.0f * onset) * slide * yaw_weight;
                // Limit the extra lock to a few degrees past the rolling direction.
                // Handing back full lock on a small slide causes a second snap
                // as the rear tires regain grip. Blend back toward the
                // driver's request as they steer into the turn. At full
                // stick the driver retains the entire speed-limited lock.
                const bool countering = stick * side < 0.0f;
                const float catch_angle = predicted + (countering ? stick * 0.08f : 0.0f);
                const float rack = rack_from_road_angle(catch_angle);
                const float aligned = copysignf(powf(fabsf(rack), 1.0f / spec.steering_linearity), rack);
                const float correction = countering ? copysignf(PxMax(fabsf(target), fabsf(aligned)), stick)
                                                    : lerp(aligned, target, fabsf(stick));
                // The speed limiter reserves part of the steering range for
                // self-alignment. Use that share for ordinary corrections.
                // When alignment needs more travel, use the requested lock
                // up to the selected aid level. Keep the full unwind rate.
                const float reserved = 1.0f - limit;
                const float strength = PxMin(reserved / 0.75f, 1.0f);
                const float alignment = PxClamp(fabsf(aligned), reserved, strength);
                target = lerp(target, correction, engagement * alignment);
                rate = lerp(rate, spec.steering_rate * 3.0f, engagement * strength);
            }
        }
        steering_assist_active = fabsf(target - stick) > 0.001f;
        input.steering += PxClamp(target - input.steering, -rate * dt, rate * dt);
    }


    static constexpr float brake_slip_floor = 0.01f;

    void Simulation::update_assist_controller(bool traction_requested, bool braking_requested, float dt)
    {
            assisted_actuators = assist_command();
            tc_active = false;
            const float tc = spec.tc_enabled ? spec.assists.traction_control_level : 0.0f;
            if (traction_requested && !burnout_active && tc > 0.0f)
            {
                float excess_slip = 0.0f;
                for (int i = 0; i < wheel_count; i++)
                {
                    if (is_driven(i) && wheels[i].grounded)
                    {
                        const float threshold = traction_slip_limit(i, &assisted_actuators.traction_force[i]);
                        // The speed sensor leads carcass relaxation. Near rest
                        // use the relaxed signal to avoid a singular slip ratio.
                        const auto& w = wheels[i];
                        const float rolling = PxClamp(fabsf(w.angular_velocity * w.effective_radius) / 3.0f, 0.0f, 1.0f);
                        const float slip = lerp(w.slip_ratio, w.wheel_speed_slip, rolling * tc);
                        excess_slip = PxMax(excess_slip, slip - threshold);
                    }
                }
                // A small intervention at level one still needs to catch
                // sustained wheelspin at road speed. Increase feedback
                // authority only well beyond the slip target, keeping light
                // settings permissive during low-speed manoeuvres.
                const float speed = body ? body->getLinearVelocity().magnitude() : 0.0f;
                const float runaway = PxClamp((excess_slip - 0.06f) * 5.0f, 0.0f, 1.0f)
                    * PxClamp((speed - 4.0f) / 5.0f, 0.0f, 1.0f);
                const float reduction_limit = spec.tc_power_reduction * lerp(tc, 1.0f, runaway);
                const float target_reduction = PxMin(excess_slip * lerp(4.0f, 20.0f, tc), reduction_limit);
                // cut fast, restore slowly, the reverse let the slip spike again the moment torque came back
                const float rate = spec.tc_response_rate * (target_reduction > tc_feedback ? 1.0f + tc : 1.0f - 0.5f * tc);
                tc_feedback = lerp(tc_feedback, target_reduction, exp_decay(rate, dt));
            }
            else
            {
                tc_feedback = 0.0f;
            }
            tc_reduction = tc_feedback;
            tc_active = tc_feedback > 0.001f;
            assisted_actuators.engine_torque_scale = 1.0f - tc_feedback;
            update_stability_controller(dt);

            if (!braking_requested || !get_abs_level())
            {
                clear_abs_state();
                return;
            }

            abs_phase += spec.abs_pulse_frequency * dt;
            abs_phase -= floorf(abs_phase);
            const float travel_sign = body && body->getGlobalPose().q.rotateInv(body->getLinearVelocity()).z < 0.0f ? -1.0f : 1.0f;
            // Each wheel has its own pressure modulator, as on a real unit. The old controller only cut
            // the torque to abs_release_rate for half of every pulse, so a pedal asking for more than
            // about 1.2 times the grip locked the wheel for the whole stop with the lamp lit.
            for (int i = 0; i < wheel_count; i++)
            {
                abs_active[i] = false;
                // the controller reads the wheel speed sensor, the relaxed slip the tire force uses trails it
                // by a relaxation length of travel and at low speed that lag turns the loop into a lock and release hammer
                const float slip = -travel_sign * wheels[i].wheel_speed_slip;
                const float previous_slip = abs_slip[i];
                abs_slip[i] = slip;
                if (!wheels[i].grounded)
                {
                    abs_pressure[i] = 1.0f;
                    abs_lock_pressure[i] = 1.0f;
                    abs_releasing[i] = false;
                    continue;
                }
                const float strength = spec.assists.abs_level;
                // At or below the minimum threshold every tire curve selects pressure rebuild.
                float over = 0.0f;
                if (slip > brake_slip_floor)
                {
                    const float load_factor = PxClamp(wheels[i].tire_load / PxMax(spec.load_reference, 1000.0f), 0.6f, 1.6f);
                    float threshold = spec.abs_slip_threshold * (1.0f - spec.abs_load_sensitivity * (load_factor - 1.0f));
                    // Low settings tolerate a short excursion past peak grip.
                    // Stronger settings keep more lateral capacity for steering.
                    const float lateral = PxClamp(fabsf(wheels[i].lateral_force) / PxMax(wheels[i].peak_force_lat, 1.0f), 0.0f, 1.0f);
                    const float reserve = 1.0f - 0.45f * strength * lateral * lateral;
                    threshold = PxMax(PxMin(threshold, get_peak_slip_ratio(i, true)) * lerp(1.2f, 0.8f, strength) * reserve, brake_slip_floor);
                    over = slip / threshold - 1.0f;
                }
                if (over > 0.0f)
                {
                    if (!abs_releasing[i])
                    {
                        abs_releasing[i] = true;
                        abs_lock_pressure[i] = abs_pressure[i];
                    }
                    // release one step per half pulse, faster the deeper the wheel is into the slide,
                    // and hold as soon as it is spinning back up
                    if (slip >= previous_slip)
                    {
                        const float release_factor = lerp(1.0f, spec.abs_release_rate, 0.5f + 0.5f * strength);
                        const float steps = 2.0f * spec.abs_pulse_frequency * dt * (1.0f + 4.0f * over);
                        abs_pressure[i] = PxMax(abs_pressure[i] * powf(release_factor, steps), 0.02f);
                    }
                }
                else
                {
                    abs_releasing[i] = false;
                    // build quickly to just under the pressure that broke the tire loose, then creep up to find the limit again
                    const float knee = 0.9f * abs_lock_pressure[i];
                    const float rate = spec.abs_pulse_frequency * (abs_pressure[i] < knee ? 2.0f : 0.1f);
                    abs_pressure[i] = PxMin(abs_pressure[i] + rate * dt, 1.0f);
                }
                abs_active[i] = abs_pressure[i] < 0.995f;
                assisted_actuators.brake_torque_scale[i] = abs_pressure[i];
            }

            // Split friction. Independent valves alone can make the high-grip
            // side pull the car around before the driver can countersteer.
            // Compare contact conditions at a common speed. Load sensitivity
            // during hard cornering should never trigger this by itself.
            const float speed = body ? body->getLinearVelocity().magnitude() : 0.0f;
            bool split = false;
            for (int left : {front_left, rear_left})
            {
                const int right = left + 1;
                const auto& a = wheels[left];
                const auto& b = wheels[right];
                if (!a.grounded || !b.grounded || PxMin(a.tire_load, b.tire_load) < 200 ||
                    (!abs_active[left] && !abs_active[right])) continue;
                const float ma = contact_grip(left, speed);
                const float mb = contact_grip(right, speed);
                if (PxMin(ma, mb) >= 0.92f * PxMax(ma, mb)) continue;
                split = true;
                const int high = ma > mb ? left : right;
                const int low = high == left ? right : left;
                // Select low at the rear. Delay the front pressure difference,
                // then build it up progressively to recover stopping power.
                const float allowance = is_front(left) ?
                    (0.015f + 0.075f * split_brake_time) * (1.2f - spec.assists.abs_level) : 0.0f;
                // With a tight differential similar wheel speeds can mask a
                // large force imbalance. Back off the high side when the car
                // turns toward it faster than the steering input requests.
                const float yaw = body->getGlobalPose().q.rotateInv(body->getAngularVelocity()).y;
                const float request = travel_sign * speed * tanf(road_angle_from_rack(get_rack_fraction())) / cfg.wheelbase;
                const float pull = (yaw - request) * travel_sign * (high == right ? 1.0f : -1.0f);
                const float relief = PxClamp(pull, 0.0f, 0.6f) * (1.0f + 3.0f * spec.assists.abs_level);
                auto& pressure = assisted_actuators.brake_torque_scale[high];
                pressure = PxMin(pressure, PxMax(abs_pressure[low] + allowance - relief, 0.0f));
                abs_active[high] = pressure < 0.995f;
            }
            split_brake_time = split ? split_brake_time + dt : 0;
    }


    float Simulation::traction_slip_limit(int i, float* force_limit)
    {
        // The brush reaches its peak at less slip on a low-mu
        // surface. An asphalt-only threshold spends the lateral
        // friction budget before TC intervenes on dirt.
        const float surface = wheels[i].surface_grip > 0 ? wheels[i].surface_grip : get_surface_friction(wheels[i].road_surface);
        const float configured_limit = spec.tc_slip_threshold * PxClamp(surface, 0.25f, 1.0f);
        // Gear selection also uses this helper, independently of driver aids.
        const float strength = spec.tc_enabled ? spec.assists.traction_control_level : 0.0f;
        const float target = strength > 0 ? configured_limit * lerp(1.8f, 0.5f, strength) : configured_limit;
        // The tire's maximum forward force is not a stability
        // target: reaching it can consume the lateral grip needed
        // to correct a small yaw disturbance. Peak tracking may
        // lower the driver's slip limit, never override it upward.
        if (!spec.tc_use_tire_peak && !force_limit) return target;
        const float peak = get_peak_slip_ratio(i, false, target, force_limit);
        // At the lowest settings allow some wheelspin past the force peak.
        return spec.tc_use_tire_peak ? lerp(target, peak, strength) : target;
    }

    // Both the controllers and the contact solver must use the same force law.
    static inline tire_force_result evaluate_brush_contact(const car_preset& preset, const brush_tire_params& brush,
        float slip, float angle, float camber, float load, float peak_long, float peak_lat, float camber_sign,
        float& saturation, float direction, float slide_long, float slide_lat, float shift,
        float kinetic_scale, float longitudinal_speed)
    {
#ifdef SPARTAN_VALIDATION_CONTACT
        return comparison_contact(preset, brush, slip, angle, camber, load, peak_long, peak_lat,
            camber_sign, saturation, direction, slide_long, slide_lat, shift, longitudinal_speed);
#else
        return evaluate_brush_model(preset, brush, slip, angle, camber, load, peak_long, peak_lat,
            camber_sign, saturation, direction, slide_long, slide_lat, shift, kinetic_scale);
#endif
    }

    float Simulation::contact_grip(int i, float speed)
    {
        const auto& w = wheels[i];
        const float surface = w.surface_grip > 0 ? w.surface_grip : get_surface_friction(w.road_surface);
        return surface * w.condition_grip * water_grip(spec, speed, w.pressure_bar, w.water_depth, w.wear_at(w.tread_phase));
    }

    float Simulation::get_peak_slip_ratio(int i, bool braking, float max_slip, float* force_limit)
    {
        const wheel& w = wheels[i];
        PxVec3 relative_velocity = tire_road_velocity(i);
        relative_velocity -= w.contact_normal * relative_velocity.dot(w.contact_normal);
        const float road_speed = relative_velocity.magnitude();
        const float peak = spec.tire_friction * load_sensitive_grip(w.tire_load) * contact_grip(i, road_speed)
            * (is_rear(i) ? spec.rear_grip_ratio : 1.0f);
        const float peak_long = peak * fabsf(spec.long_D) * longitudinal_speed_factor(road_speed);
        const float speed_scale = lateral_speed_factor(road_speed);
        const float peak_lat = peak * fabsf(spec.lat_D) * get_camber_grip_factor(w.dynamic_camber) * speed_scale;
        const auto brush = evaluate_brush_params(spec, cfg.wheel_radius_for(i), cfg.wheel_width_for(i), w.tire_load, w.condition_stiffness, w.pressure_bar);
        const float angle = PxClamp(w.slip_angle, -spec.max_slip_angle, spec.max_slip_angle);
        const float longitudinal_speed = road_speed * cosf(angle);
        // Search the production force law, not a second fitted tire model. The
        // first maximum retains adhesion instead of selecting the sliding plateau.
        float best_force = -1, best_slip = 0.01f;
        for (int n = 1; n <= 100; ++n)
        {
            // The stored denominator is max(road speed, tread speed). Equal
            // magnitudes under braking and drive do not give equal brush deflection.
            const float slip = (braking ? -1.0f : 1.0f) * PxMin(max_slip, 0.01f * n);
            const float slip_speed = longitudinal_speed * slip / PxMax(1.0f - PxMax(slip, 0.0f), 1e-5f);
            float saturation = 0;
            const auto force = spec.tire_model_type == static_cast<int>(tire_model::brush)
                ? evaluate_brush_contact(spec, brush, slip, angle, w.dynamic_camber, w.tire_load, peak_long, peak_lat,
                    (i == front_left || i == rear_left) ? -1.0f : 1.0f, saturation, 1, 0, 0, 0,
                    longitudinal_slide_factor(slip_speed, w.road_surface, w.water_depth), longitudinal_speed)
                : evaluate_magic_formula(spec, slip, angle, w.dynamic_camber, w.tire_load, peak_long, peak_lat,
                    w.condition_stiffness, (i == front_left || i == rear_left) ? -1.0f : 1.0f, 1.0f, speed_scale);
            const float magnitude = fabsf(force.longitudinal);
            if (magnitude > best_force) { best_force = magnitude; best_slip = fabsf(slip); }
            if (fabsf(slip) >= max_slip) break;
        }
        if (force_limit) *force_limit = best_force;
        return best_slip;
    }

    void Simulation::update_stability_controller(float dt)
    {
        // Allow the driver to rotate on the handbrake, then restore authority
        // gradually. A single yaw request serves both braking and acceleration.
        if (!body || !get_stability_level() || burnout_active || input.handbrake > spec.input_deadzone || parked)
        {
            stability_authority = stability_target_yaw = 0;
            return;
        }
        const auto pose = body->getGlobalPose();
        const auto velocity = pose.q.rotateInv(body->getLinearVelocity());
        float friction_load = 0;
        int contacts = 0;
        const float speed = velocity.magnitude();
        for (int i = 0; i < wheel_count; ++i)
        {
            const auto& w = wheels[i];
            if (!w.grounded || w.tire_load <= 0) continue;
            ++contacts;
            friction_load += w.tire_load * contact_grip(i, speed) * spec.tire_friction;
        }
        if (velocity.z <= 5.0f || pose.q.getBasisVector1().y < 0.5f || contacts < 3)
        {
            stability_authority = stability_target_yaw = 0;
            return;
        }

        const float strength = spec.assists.stability_level;
        const float yaw = pose.q.rotateInv(body->getAngularVelocity()).y;
        const float beta = atan2f(velocity.x, velocity.z);
        const float steer = road_angle_from_rack(get_rack_fraction());
        const float yaw_limit = friction_load / (cfg.mass * velocity.z);
        const float request = PxClamp(velocity.z * tanf(steer) / cfg.wheelbase, -yaw_limit, yaw_limit);
        // Allow for the finite response of the tires and chassis on turn-in.
        stability_target_yaw = lerp(stability_target_yaw, request, exp_decay(9.0f, dt));
        stability_authority = PxMin(stability_authority + dt * 3.0f, 1.0f);
        assisted_actuators.target_yaw_rate = stability_target_yaw;

        auto outside_band = [](float value, float width)
        {
            return copysignf(PxMax(fabsf(value) - width, 0.0f), value);
        };
        const float rate_error = outside_band(stability_target_yaw - yaw, lerp(0.24f, 0.055f, strength));
        const float slip_error = outside_band(beta, lerp(0.21f, 0.045f, strength));
        const bool tail_out = slip_error * yaw < 0;
        const bool understeer = !tail_out && rate_error * stability_target_yaw > 0 && yaw * stability_target_yaw >= 0;
        // A sliding rear axle takes priority over a request for more turn.
        float correction = tail_out ? 3.0f * slip_error : 0.0f;
        if (!tail_out || rate_error * slip_error > 0) correction += rate_error;
        if (fabsf(correction) < 0.01f) return;

        const float authority = strength * stability_authority;
        const float moment = spec.yaw_control_gain * assembled_yaw_inertia * correction * authority;
        // For +Z travel, a right-side brake (+X) produces positive yaw.
        // Reduce drive torque and use the outside front for oversteer,
        // or the inside rear to help a saturated front axle turn.
        const int i = understeer ? (moment < 0 ? rear_left : rear_right) : (moment < 0 ? front_left : front_right);
        const auto& w = wheels[i];
        if (moment == 0) return;
        const float cut = PxMin(fabsf(correction) * authority, 0.8f);
        assisted_actuators.engine_torque_scale *= 1.0f - cut;
        assisted_actuators.stability_active = input.throttle > spec.input_deadzone && cut > 0.001f;
        if (input.brake > 0.05f)
        {
            // Negative commands relieve existing pedal pressure. Never add
            // torque to a caliper already being released by the ABS valves.
            for (int j = 0; j < wheel_count; ++j)
            {
                const float arm = wheel_offsets[j].x - spec.center_of_mass_x;
                if (arm * moment < 0)
                    assisted_actuators.stability_brake_torque[j] = -0.5f * fabsf(moment) * cfg.wheel_radius_for(j) / PxMax(fabsf(arm), 0.1f);
            }
            return;
        }
        if (!w.grounded || w.tire_load < 200) return;
        const float radius = cfg.wheel_radius_for(i);
        const float lever = PxMax(fabsf(wheel_offsets[i].x - spec.center_of_mass_x), 0.1f);
        const float available = w.tire_load * contact_grip(i, speed) * spec.tire_friction * radius * 0.7f;
        const float bias = is_front(i) ? spec.brake_bias_front : 1.0f - spec.brake_bias_front;
        const float capacity = spec.brake_force * bias * 0.5f * radius * w.brake_efficiency;
        // A selective brake request has its own lock protection even when
        // the driver has disabled ABS on the service pedal.
        // At half the minimum braking slip or less the multiplier always clamps to one.
        const float release = w.wheel_speed_slip >= -0.5f * brake_slip_floor ? 1.0f
            : PxClamp(2.0f * (1.0f + w.wheel_speed_slip / PxMax(get_peak_slip_ratio(i, true), brake_slip_floor)), 0.0f, 1.0f);
        assisted_actuators.stability_brake_torque[i] = release * PxMin(fabsf(moment) * radius / lever, PxMin(available, capacity));
    }

    void Simulation::update_burnout(float forward_speed_ms)
    {
            // A front line lock only frees a driven axle on RWD.
            // Pinning both pedals is the line lock request, the front circuit takes all the pressure and
            // traction control steps aside so the driven wheels can actually break traction, the pedal
            // bar is high so a part pressed brake cannot ask for a hold it has no grip to deliver
            bool pedals_held = active_drivetrain() == 0 && input.throttle > 0.8f
                && input.brake > 0.8f
                && is_in_forward_gear()
                && !is_shifting;
            if (!pedals_held)
            {
                burnout_active = false;
                return;
            }

            // engage from a near stop only, then hold as it creeps so the rear brakes cannot cut back in
            float speed_kmh = fabsf(forward_speed_ms) * 3.6f;
            float release_speed_kmh = burnout_active ? 60.0f : 5.0f;
            burnout_active = speed_kmh < release_speed_kmh;
    }


    float Simulation::get_camber_grip_factor(float camber)
    {
        return PxClamp(1.0f - tuning::camber_grip_loss * camber * camber, 0.5f, 1.0f);
    }


    float Simulation::get_weight_distribution_front()
    {
            return front_mass_fraction(spec.center_of_mass_z, cfg.wheelbase);
    }


    float Simulation::load_sensitive_grip(float load)
    {
            if (load <= 0.0f)
            {
                return 0.0f;
            }
            return load * powf(load / PxMax(spec.load_reference, 1.0f), spec.load_sensitivity - 1.0f);
    }


    float Simulation::get_tire_temp_grip_factor(float temperature)
    {
            // A bounded response with half the maximum loss at one range.
            // The old fourth-power curve was almost flat at room temperature,
            // then recovered much of the grip in a narrow interval.
            const float norm = (temperature - spec.tire_optimal_temp) / PxMax(spec.tire_temp_range, 1.0f);
            const float penalty = (1.0f - 1.0f / (1.0f + norm * norm)) * spec.tire_grip_temp_factor;
            // a preset factor above one would otherwise drive grip to zero or negative
            return PxClamp(1.0f - penalty, 0.1f, 1.0f);
    }


    tire_condition_modifiers Simulation::get_tire_condition_modifiers(float surface_temperature, float core_temperature, float wear, float load, float pressure_bar)
    {
            tire_condition_modifiers modifiers;
            float temperature_range = PxMax(spec.tire_temp_range, 1.0f);
            float core_offset = PxClamp((core_temperature - spec.tire_optimal_temp) / temperature_range, -1.5f, 1.5f);
            float pressure_ratio = PxClamp(pressure_bar / PxMax(spec.tire_pressure_optimal, 0.1f), 0.6f, 1.4f);
            float pressure_error = pressure_ratio - 1.0f;
            float pressure_grip = PxClamp(1.0f - pressure_error * pressure_error * 0.45f, 0.75f, 1.0f);
            float pressure_stiffness = powf(pressure_ratio, 0.55f);
            // the shear modulus of tread rubber falls as it warms, so a cold tire is stiffer and sharper even
            // though it grips less, and an overheated one goes soft and lazy, grip keeps its own bell curve
            float temperature_stiffness = PxClamp(1.0f - core_offset * 0.22f, 0.70f, 1.33f);
            float wear_clamped = PxClamp(wear, 0.0f, 1.0f);
            modifiers.temperature_grip = get_tire_temp_grip_factor(surface_temperature);
            modifiers.wear_grip = PxClamp(1.0f - wear_clamped * spec.tire_grip_wear_loss, 0.20f, 1.0f);
            // worn tread blocks are shorter so they bend less for the same shear, a shaved tire is stiffer
            float wear_stiffness = 1.0f + wear_clamped * 0.18f;
            float tread_stiffness = temperature_stiffness * wear_stiffness;
            float load_ratio = PxClamp(load / PxMax(spec.load_reference, 1.0f), 0.1f, 3.0f);
            modifiers.peak_grip = PxClamp(modifiers.temperature_grip * pressure_grip * modifiers.wear_grip, 0.15f, 1.0f);
            modifiers.stiffness = PxClamp(tread_stiffness * pressure_stiffness, 0.55f, 1.50f);
            // the carcass has to lean sideways by force over its own stiffness before the tread sees the slip,
            // so the lag distance is cornering stiffness over carcass stiffness, it follows the same load curve
            // as the cornering stiffness, a stiffer tread lengthens it and a harder inflated carcass shortens it
            float load_relaxation = load_ratio * carcass_twist_factor(spec.tire_carcass_twist, load_ratio * sqrtf(load_ratio));
            modifiers.relaxation = PxClamp(load_relaxation * tread_stiffness / pressure_stiffness, 0.30f, 1.80f);
            return modifiers;
    }


    float Simulation::get_surface_friction(surface_type surface)
    {
            static constexpr float friction[] = {
                tuning::surface_friction_asphalt,
                tuning::surface_friction_concrete,
                tuning::surface_friction_wet_asphalt,
                tuning::surface_friction_gravel,
                tuning::surface_friction_grass,
                tuning::surface_friction_ice,
                tuning::surface_friction_dirt
            };
            return surface >= 0 && surface < surface_count ? friction[surface] * effects.surface_grip[surface] : 1.0f;
    }


    float Simulation::get_brake_efficiency(float temp)
    {
            // Material efficiency is calibrated against absolute disc temperature.
            float amb = spec.brake_ambient_temp;
            float opt = PxMax(spec.brake_optimal_temp, amb + 10.0f);
            float fade = PxMax(spec.brake_fade_temp, opt + 10.0f);
            if (temp >= fade)
            {
                return 0.6f;
            }
            if (temp < opt)
            {
                float t = PxClamp((temp - amb) / (opt - amb), 0.0f, 1.0f);
                return 0.80f + 0.20f * t;
            }
            float t = (temp - opt) / (fade - opt);
            return PxClamp(1.0f - 0.4f * t, 0.5f, 1.0f);
    }


    void Simulation::compute_aero_from_shape(const std::vector<PxVec3>& vertices)
    {
            if (vertices.size() < 4)
            {
                return;
            }

            PxVec3 min_pt(FLT_MAX, FLT_MAX, FLT_MAX);
            PxVec3 max_pt(-FLT_MAX, -FLT_MAX, -FLT_MAX);

            for (const PxVec3& v : vertices)
            {
                min_pt.x = PxMin(min_pt.x, v.x);
                min_pt.y = PxMin(min_pt.y, v.y);
                min_pt.z = PxMin(min_pt.z, v.z);
                max_pt.x = PxMax(max_pt.x, v.x);
                max_pt.y = PxMax(max_pt.y, v.y);
                max_pt.z = PxMax(max_pt.z, v.z);
            }

            float width  = max_pt.x - min_pt.x;
            float height = max_pt.y - min_pt.y;
            float length = max_pt.z - min_pt.z;

            float frontal_fill_factor = 0.82f;
            float computed_frontal_area = width * height * frontal_fill_factor;

            float side_fill_factor = 0.75f;
            float computed_side_area = length * height * side_fill_factor;

            float length_height_ratio = length / PxMax(height, 0.1f);
            float base_cd = 0.32f;
            float ratio_factor = PxClamp(2.5f / length_height_ratio, 0.8f, 1.3f);
            float computed_drag_coeff = base_cd * ratio_factor;

            // only fill fields the preset left at 0 (sentinel) - presets with hand-tuned
            // values must not be stomped on every chassis / preset change
            if (computed_frontal_area > 0.5f && computed_frontal_area < 10.0f && spec.frontal_area == 0.0f)
            {
                spec.frontal_area = computed_frontal_area;
                SP_LOG_INFO("aero: frontal area = %.2f m²", computed_frontal_area);
            }

            if (computed_side_area > 1.0f && computed_side_area < 20.0f && spec.side_area == 0.0f)
            {
                spec.side_area = computed_side_area;
                SP_LOG_INFO("aero: side area = %.2f m²", computed_side_area);
            }

            if (computed_drag_coeff > 0.2f && computed_drag_coeff < 0.6f && spec.drag_coeff == 0.0f)
            {
                spec.drag_coeff = computed_drag_coeff;
                SP_LOG_INFO("aero: drag coefficient = %.3f", computed_drag_coeff);
            }

            if (spec.aero_center_height == 0.0f)
            {
                float centroid_y = 0.0f, total_weight = 0.0f;
                for (const PxVec3& v : vertices)
                {
                    const float weight = PxSqr(v.y - min_pt.y);
                    centroid_y += v.y * weight;
                    total_weight += weight;
                }
                if (total_weight > 0.0f) spec.aero_center_height = centroid_y / total_weight - aero_road_y;
            }

            SP_LOG_INFO("aero: dimensions %.2f x %.2f x %.2f m (L x W x H)", length, width, height);
    }


    void Simulation::apply_aero_and_resistance()
    {
            PxTransform pose = body->getGlobalPose();
            PxVec3 vel = body->getLinearVelocity() - wind_velocity;
            float speed = vel.magnitude();

            // Front and rear lift coefficients describe axle loads by default.
            // A hull's overhang must not change their pitching moment.
            const float front_axle = (wheel_offsets[front_left].z + wheel_offsets[front_right].z) * 0.5f;
            const float rear_axle = (wheel_offsets[rear_left].z + wheel_offsets[rear_right].z) * 0.5f;
            const bool at_axles = spec.aero_center_front_z == 0 && spec.aero_center_rear_z == 0;
            const float center_y = spec.aero_center_height != 0 ? aero_road_y + spec.aero_center_height : 0.0f;
            const PxVec3 front_pos = pose.transform(PxVec3(0, center_y, at_axles ? front_axle : spec.aero_center_front_z));
            const PxVec3 rear_pos = pose.transform(PxVec3(0, center_y, at_axles ? rear_axle : spec.aero_center_rear_z));
            const PxVec3 center = (front_pos + rear_pos) * 0.5f;

            aero_debug.valid = false;
            aero_debug.position = center;
            aero_debug.velocity = vel;
            aero_debug.front_aero_pos = front_pos;
            aero_debug.rear_aero_pos = rear_pos;
            aero_debug.ride_height = cfg.suspension_height;
            aero_debug.ground_effect_factor = 1.0f;
            aero_debug.front_downforce_n = 0.0f;
            aero_debug.rear_downforce_n = 0.0f;
            aero_debug.yaw_angle = 0.0f;
            aero_debug.drag_force = PxVec3(0);
            aero_debug.front_downforce = PxVec3(0);
            aero_debug.rear_downforce = PxVec3(0);
            aero_debug.side_force = PxVec3(0);

            PxVec3 local_fwd   = pose.q.rotate(PxVec3(0, 0, 1));
            PxVec3 local_up    = pose.q.rotate(PxVec3(0, 1, 0));
            PxVec3 local_right = pose.q.rotate(PxVec3(1, 0, 0));

            float forward_speed = vel.dot(local_fwd);
            float lateral_speed = vel.dot(local_right);

            // Yaw is the azimuth of the relative wind. Ignore heave and fold
            // reverse travel into the same unsigned coefficient tables.
            const float planar_speed_sq = forward_speed * forward_speed + lateral_speed * lateral_speed;
            const float yaw_angle = planar_speed_sq > 1.0f ? atan2f(fabsf(lateral_speed), fabsf(forward_speed)) : 0.0f;

            // Measure the underfloor gap in metres at both axle stations.
            // Suspension compression includes preload and is not a ride height.
            PxQueryFilterData filter; filter.flags = PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC | PxQueryFlag::ePREFILTER;
            self_filter.ignore = body;
            auto floor_gap = [&](float z) {
                PxVec3 floor = pose.transform(PxVec3(0, spec.underfloor_y, z));
                PxRaycastBuffer hit;
                if (body->getScene()->raycast(floor + local_up * 0.5f, -local_up, 3.5f, hit, PxHitFlag::eDEFAULT, filter, &self_filter))
                    return PxMax(hit.block.distance - 0.5f, 0.0f);
                return 3.0f;
            };
            const float front_gap = floor_gap(front_axle), rear_gap = floor_gap(rear_axle);
            float ride_height = (front_gap + rear_gap) * 0.5f;
            float pitch_angle = atan2f(front_gap - rear_gap, cfg.wheelbase);
            float speed_scale = sample_curve(spec.aero_speed_x, spec.aero_speed_scale, spec.aero_speed_count, sqrtf(planar_speed_sq), 1);

            // With a side-area model, resolve resistance in body axes.
            // Projecting full drag onto the side as well would count it twice.
            const bool side_model = spec.yaw_aero_enabled && spec.side_area > 0 && spec.yaw_side_force_coeff > 0;
            // speed threshold avoids normalizing zero velocity
            PxVec3 drag_force_vec(0);
            if (speed > 0.5f)
            {
                float base_drag = 0.5f * air_density * spec.drag_coeff * spec.frontal_area * speed * speed;

                float yaw_drag_factor = 1.0f;
                if (spec.yaw_aero_enabled && yaw_angle > 0.01f)
                {
                    float yaw_factor = sinf(yaw_angle);
                    yaw_drag_factor = 1.0f + yaw_factor * (spec.yaw_drag_multiplier - 1.0f);
                }

                if (spec.yaw_aero_enabled) yaw_drag_factor = sample_curve(spec.aero_yaw_x, spec.aero_drag_scale, spec.aero_yaw_count, yaw_angle, yaw_drag_factor);
                drag_force_vec = -vel.getNormalized() * base_drag * yaw_drag_factor;
                if (side_model)
                    drag_force_vec -= local_right * drag_force_vec.dot(local_right);
                // drag acts at the centre of pressure, above the centre of mass, so it also pitches the car
                safe_add_force_at_pos(body, drag_force_vec, center);
            }

            // Two equal-area samples integrate the second moment of a
            // uniform side silhouette (L^2/12). Rotation gives each station
            // a different crossflow, even with zero sideslip at the centre.
            const PxVec3 side_center = pose.transform(PxVec3(0, center_y, 0.5f * (front_axle + rear_axle)));
            const PxVec3 arm = local_fwd * (cfg.length / sqrtf(12.0f));
            const PxVec3 mass_center = pose.transform(body->getCMassLocalPose().p);
            const PxVec3 angular = body->getAngularVelocity();
            for (int i = 0; i < 2; ++i)
            {
                const PxVec3 point = side_center + (i == 0 ? arm : -arm);
                aero_debug.side_pos[i] = point;
                aero_debug.side_load[i] = PxVec3(0);
                if (!side_model) continue;

                // q * half area * Cy * sin(yaw), excluding vertical flow.
                const PxVec3 flow = vel + angular.cross(point - mass_center);
                const float cross = flow.dot(local_right);
                const float planar = sqrtf(PxSqr(flow.dot(local_fwd)) + PxSqr(cross));
                const float force = 0.25f * air_density * spec.yaw_side_force_coeff * spec.side_area * cross * planar;
                aero_debug.side_load[i] = -local_right * force;
                safe_add_force_at_pos(body, aero_debug.side_load[i], point);
            }
            aero_debug.side_force = aero_debug.side_load[0] + aero_debug.side_load[1];
            aero_debug.side_yaw_nm = arm.cross(aero_debug.side_load[0] - aero_debug.side_load[1]).dot(local_up);

            PxVec3 front_downforce_vec(0);
            PxVec3 rear_downforce_vec(0);
            float ground_effect_factor = 1.0f;

            // The lift maps describe flow along the floor. Pure vertical
            // motion still produces drag, but cannot drive the underfloor.
            if (planar_speed_sq > 1.0f)
            {
                float dyn_pressure = 0.5f * air_density * planar_speed_sq;

                float front_cl = spec.lift_coeff_front;
                float rear_cl  = spec.lift_coeff_rear;

                // drs reduces rear downforce for higher straight-line speed
                if (spec.drs_enabled && drs_active)
                {
                    rear_cl *= spec.drs_rear_cl_factor;
                }

                if (spec.ground_effect_enabled)
                {
                    if (ride_height < spec.ground_effect_height_max)
                    {
                        float height_ratio = PxClamp((spec.ground_effect_height_max - ride_height) /
                                                     (spec.ground_effect_height_max - spec.ground_effect_height_ref), 0.0f, 1.0f);
                        ground_effect_factor = 1.0f + height_ratio * (spec.ground_effect_multiplier - 1.0f);
                    }
                }

                if (spec.pitch_aero_enabled)
                {
                    float pitch_shift = pitch_angle * spec.pitch_sensitivity;
                    front_cl *= (1.0f - pitch_shift);
                    rear_cl  *= (1.0f + pitch_shift);
                }

                float yaw_downforce_factor = 1.0f;
                if (spec.yaw_aero_enabled && yaw_angle > 0.1f)
                {
                    yaw_downforce_factor = PxMax(0.3f, 1.0f - sinf(yaw_angle) * 0.7f);
                }

                if (spec.aero_height_count > 0 && spec.ground_effect_enabled)
                    ground_effect_factor = sample_curve(spec.aero_height_x, spec.aero_height_scale, spec.aero_height_count, ride_height, 1);
                if (spec.aero_pitch_count > 0 && spec.pitch_aero_enabled)
                {
                    front_cl = spec.lift_coeff_front * sample_curve(spec.aero_pitch_x, spec.aero_front_scale, spec.aero_pitch_count, pitch_angle, 1);
                    rear_cl = spec.lift_coeff_rear * sample_curve(spec.aero_pitch_x, spec.aero_rear_scale, spec.aero_pitch_count, pitch_angle, 1);
                    if (spec.drs_enabled && drs_active) rear_cl *= spec.drs_rear_cl_factor;
                }
                if (spec.aero_yaw_count > 0 && spec.yaw_aero_enabled)
                    yaw_downforce_factor = sample_curve(spec.aero_yaw_x, spec.aero_yaw_scale, spec.aero_yaw_count, yaw_angle, 1);
                dyn_pressure *= speed_scale;
                float front_downforce = front_cl * dyn_pressure * spec.frontal_area * ground_effect_factor * yaw_downforce_factor;
                float rear_downforce  = rear_cl  * dyn_pressure * spec.frontal_area * ground_effect_factor * yaw_downforce_factor;

                // Resolve lift perpendicular to the relative wind. Chassis pitch
                // must not turn lift into extra thrust or drag.
                const PxVec3 lift_axis = vel.cross(local_up).cross(vel).getNormalized();
                front_downforce_vec = lift_axis * front_downforce;
                rear_downforce_vec  = lift_axis * rear_downforce;
                aero_debug.front_downforce_n = -front_downforce;
                aero_debug.rear_downforce_n = -rear_downforce;

                safe_add_force_at_pos(body, front_downforce_vec, front_pos);
                safe_add_force_at_pos(body, rear_downforce_vec, rear_pos);
            }

            // Rolling resistance is integrated with wheel spin in apply_tire_forces.
            // A tangential force at a no-slip contact does no work: its wheel
            // torque cancels its translational work and cannot model hysteresis.

            aero_debug.drag_force = drag_force_vec;
            aero_debug.front_downforce = front_downforce_vec;
            aero_debug.rear_downforce = rear_downforce_vec;
            aero_debug.ride_height = ride_height;
            aero_debug.yaw_angle = yaw_angle;
            aero_debug.ground_effect_factor = ground_effect_factor;
            aero_debug.valid = true;
    }


    PxU32 Simulation::multibody_collision_group()
    {
            // matching groups suppress contacts between parts of the same vehicle
            const PxU32 collision_group = static_cast<PxU32>(reinterpret_cast<uintptr_t>(body) >> 4);
            return collision_group != 0 ? collision_group : 1;
    }


    actor_motion_state Simulation::capture_actor_motion(PxRigidDynamic* actor)
    {
            actor_motion_state state;
            if (!actor || !body)
            {
                return state;
            }

            PxTransform chassis_pose = body->getGlobalPose();
            PxVec3 chassis_angular_velocity = body->getAngularVelocity();
            PxVec3 chassis_point_velocity = body->getLinearVelocity() + chassis_angular_velocity.cross(actor->getGlobalPose().transform(actor->getCMassLocalPose().p) - chassis_pose.transform(body->getCMassLocalPose().p));
            state.linear_velocity = chassis_pose.q.rotateInv(actor->getLinearVelocity() - chassis_point_velocity);
            state.angular_velocity = chassis_pose.q.rotateInv(actor->getAngularVelocity() - chassis_angular_velocity);
            state.valid = true;
            return state;
    }


    void Simulation::restore_actor_motion(PxRigidDynamic* actor, const actor_motion_state& state)
    {
            if (!actor || !body || !state.valid || !can_apply_force(actor)
                || actor->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC))
            {
                return;
            }

            PxTransform chassis_pose = body->getGlobalPose();
            PxVec3 chassis_angular_velocity = body->getAngularVelocity();
            PxVec3 chassis_point_velocity = body->getLinearVelocity()
                + chassis_angular_velocity.cross(actor->getGlobalPose().transform(actor->getCMassLocalPose().p) - chassis_pose.transform(body->getCMassLocalPose().p));
            actor->setLinearVelocity(
                chassis_point_velocity + chassis_pose.q.rotate(state.linear_velocity));
            actor->setAngularVelocity(
                chassis_angular_velocity + chassis_pose.q.rotate(state.angular_velocity));
            actor->wakeUp();
    }


    multibody_motion_state Simulation::capture_multibody_motion()
    {
            multibody_motion_state state;
            if (!multibody.initialized)
            {
                return state;
            }

            for (int i = 0; i < wheel_count; i++)
            {
                suspension_corner& corner = multibody.corners[i];
                corner_motion_state& corner_state = state.corners[i];
                corner_state.upright = capture_actor_motion(corner.upright);
                corner_state.wheel = capture_actor_motion(corner.wheel_body);
                corner_state.member_count = corner.member_count;
                for (int member_index = 0; member_index < corner.member_count; member_index++)
                {
                    corner_state.members[member_index] = capture_actor_motion(corner.members[member_index].actor);
                }
            }
            state.rack = capture_actor_motion(multibody.rack);
            state.engine_block = capture_actor_motion(multibody.engine_block);
            state.valid = true;
            return state;
    }


    void Simulation::restore_multibody_motion(const multibody_motion_state& state)
    {
            if (!state.valid || !multibody.initialized)
            {
                return;
            }

            for (int i = 0; i < wheel_count; i++)
            {
                suspension_corner& corner = multibody.corners[i];
                const corner_motion_state& corner_state = state.corners[i];
                restore_actor_motion(corner.upright, corner_state.upright);
                restore_actor_motion(corner.wheel_body, corner_state.wheel);
                int member_count = PxMin(corner.member_count, corner_state.member_count);
                for (int member_index = 0; member_index < member_count; member_index++)
                {
                    restore_actor_motion(corner.members[member_index].actor, corner_state.members[member_index]);
                }
            }
            restore_actor_motion(multibody.rack, state.rack);
            restore_actor_motion(multibody.engine_block, state.engine_block);
    }


    PxTransform Simulation::local_anchor(PxRigidActor* actor, const PxVec3& world_point)
    {
            return actor ? PxTransform(actor->getGlobalPose().transformInv(world_point)) : PxTransform(world_point);
    }


    void Simulation::register_multibody_actor(PxRigidDynamic* actor)
    {
            if (actor && multibody.actor_count < max_multibody_actors)
            {
                multibody.actors[multibody.actor_count++] = actor;
            }
    }


    void Simulation::register_multibody_joint(PxJoint* joint)
    {
            if (joint && multibody.joint_count < max_suspension_joints)
            {
                // Keep the entire assembly intact, including the steering and driveline.
                joint->setBreakForce(PX_MAX_F32, PX_MAX_F32);
                multibody.joints[multibody.joint_count++] = joint;
            }
    }


    void Simulation::configure_mechanism_shape(PxShape* shape)
    {
            if (!shape)
            {
                return;
            }

            // mechanism shapes carry inertia while custom suspension and tire forces handle contact
            shape->setFlag(PxShapeFlag::eSIMULATION_SHAPE, false);
            shape->setFlag(PxShapeFlag::eSCENE_QUERY_SHAPE, false);
            shape->setFlag(PxShapeFlag::eVISUALIZATION, true);
    }


    PxRigidDynamic* Simulation::create_mechanism_actor(const PxTransform& pose, const PxGeometry& geometry, float mass)
    {
            PxRigidDynamic* actor = multibody.physics->createRigidDynamic(pose);
            if (!actor)
            {
                return nullptr;
            }

            PxShape* shape = multibody.physics->createShape(geometry, *material, true);
            if (!shape)
            {
                actor->release();
                return nullptr;
            }

            configure_mechanism_shape(shape);
            actor->attachShape(*shape);
            shape->release();
            PxRigidBodyExt::setMassAndUpdateInertia(*actor, PxMax(mass, 0.1f));
            // Internal loss belongs to relative motion at bearings, bushings and
            // dampers. World-space damping also brakes a rigidly moving assembly
            // and silently adds wheel-spin loss on top of the tire model.
            actor->setLinearDamping(0.0f);
            actor->setAngularDamping(0.0f);
            actor->setSolverIterationCounts(suspension_position_iterations, suspension_velocity_iterations);
            multibody.scene->addActor(*actor);
            register_multibody_actor(actor);
            return actor;
    }


    PxRigidDynamic* Simulation::create_segment_actor(
        const PxVec3& world_start,
        const PxVec3& world_end,
        float radius,
        float mass)
    {
            PxVec3 delta = world_end - world_start;
            float length = delta.magnitude();
            if (length < 0.02f)
            {
                return nullptr;
            }
            PxVec3 direction = delta / length;
            PxVec3 cross = PxVec3(1.0f, 0.0f, 0.0f).cross(direction);
            float dot = PxVec3(1.0f, 0.0f, 0.0f).dot(direction);
            PxQuat rotation = dot < -0.9999f
                ? PxQuat(PxPi, PxVec3(0.0f, 1.0f, 0.0f))
                : PxQuat(cross.x, cross.y, cross.z, 1.0f + dot).getNormalized();
            PxCapsuleGeometry geometry(radius, PxMax(length * 0.5f - radius, 0.01f));
            PxRigidDynamic* actor = create_mechanism_actor(
                PxTransform((world_start + world_end) * 0.5f, rotation),
                geometry,
                mass);
            if (!actor)
            {
                return nullptr;
            }
            return actor;
    }


    PxSphericalJoint* Simulation::create_spherical_joint(PxRigidActor* actor_a, PxRigidActor* actor_b, const PxVec3& world_anchor)
    {
            PxSphericalJoint* joint = PxSphericalJointCreate(*multibody.physics, actor_a, local_anchor(actor_a, world_anchor), actor_b, local_anchor(actor_b, world_anchor));
            if (joint)
            {
                joint->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
                register_multibody_joint(joint);
            }
            return joint;
    }


    PxJoint* Simulation::create_bushing_joint(PxRigidActor* actor_a, PxRigidActor* actor_b, const PxVec3& world_anchor, const PxVec3& load_direction)
    {
            float radial = spec.bushing_stiffness_radial;
            float axial  = spec.bushing_stiffness_axial;
            float travel = spec.bushing_max_deflection;
            PxVec3 along = load_direction;
            if (!(radial > 0.0f) || !(axial > 0.0f) || !(travel > 0.0f) || !actor_a || !actor_b || along.normalize() < 1e-4f)
            {
                return create_spherical_joint(actor_a, actor_b, world_anchor);
            }
            travel = PxClamp(travel, 0.0002f, 0.02f);

            // x runs down the load path so the two rates land on the axes they belong to
            PxVec3 reference_axis = fabsf(along.y) < 0.9f ? PxVec3(0.0f, 1.0f, 0.0f) : PxVec3(1.0f, 0.0f, 0.0f);
            PxVec3 side           = along.cross(reference_axis);
            if (side.normalize() < 1e-4f)
            {
                return create_spherical_joint(actor_a, actor_b, world_anchor);
            }
            PxVec3 up = side.cross(along);
            PxQuat world_rotation = PxQuat(PxMat33(along, up, side)).getNormalized();
            PxTransform pose_a = actor_a->getGlobalPose();
            PxTransform pose_b = actor_b->getGlobalPose();
            PxTransform frame_a(pose_a.transformInv(world_anchor), (pose_a.q.getConjugate() * world_rotation).getNormalized());
            PxTransform frame_b(pose_b.transformInv(world_anchor), (pose_b.q.getConjugate() * world_rotation).getNormalized());

            PxD6Joint* joint = PxD6JointCreate(*multibody.physics, actor_a, frame_a, actor_b, frame_b);
            if (!joint)
            {
                return create_spherical_joint(actor_a, actor_b, world_anchor);
            }

            float damping = PxMax(spec.bushing_damping, 0.0f);
            joint->setMotion(PxD6Axis::eX, PxD6Motion::eLIMITED);
            joint->setMotion(PxD6Axis::eY, PxD6Motion::eLIMITED);
            joint->setMotion(PxD6Axis::eZ, PxD6Motion::eLIMITED);
            joint->setMotion(PxD6Axis::eTWIST, PxD6Motion::eFREE);
            joint->setMotion(PxD6Axis::eSWING1, PxD6Motion::eFREE);
            joint->setMotion(PxD6Axis::eSWING2, PxD6Motion::eFREE);
            // a hard stop one millimetre out sat inside pgs solver error, every snap against it flung the
            // unsprung mass and kicked the chassis sideways, so the stop is a soft progressive stage instead
            const float stop_travel = travel * 3.0f;
            PxJointLinearLimitPair stop(-stop_travel, stop_travel, PxSpring(radial * 10.0f, damping * 4.0f));
            joint->setLinearLimit(PxD6Axis::eX, stop);
            joint->setLinearLimit(PxD6Axis::eY, stop);
            joint->setLinearLimit(PxD6Axis::eZ, stop);
            joint->setDrive(PxD6Drive::eX, PxD6JointDrive(radial, damping, PX_MAX_F32, false));
            joint->setDrive(PxD6Drive::eY, PxD6JointDrive(axial, damping, PX_MAX_F32, false));
            joint->setDrive(PxD6Drive::eZ, PxD6JointDrive(axial, damping, PX_MAX_F32, false));
            joint->setDrivePosition(PxTransform(PxIdentity));
            joint->setDriveVelocity(PxVec3(0.0f), PxVec3(0.0f));
            joint->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
            register_multibody_joint(joint);
            return joint;
    }


    PxRigidDynamic* Simulation::create_link(const PxVec3& world_start, const PxVec3& world_end, float mass, PxRigidDynamic* start_actor , PxJoint** out_anchor_joint , bool* out_anchor_is_bushing )
    {
            PxVec3 delta = world_end - world_start;
            float length = delta.magnitude();
            if (length < 0.02f)
            {
                return nullptr;
            }

            PxVec3 direction = delta / length;
            PxVec3 cross = PxVec3(1.0f, 0.0f, 0.0f).cross(direction);
            float dot = PxVec3(1.0f, 0.0f, 0.0f).dot(direction);
            PxQuat rotation = dot < -0.9999f ? PxQuat(PxPi, PxVec3(0.0f, 1.0f, 0.0f)) : PxQuat(cross.x, cross.y, cross.z, 1.0f + dot).getNormalized();
            float radius = 0.018f;
            PxCapsuleGeometry geometry(radius, PxMax(length * 0.5f - radius, 0.01f));
            PxRigidDynamic* actor = create_mechanism_actor(PxTransform((world_start + world_end) * 0.5f, rotation), geometry, mass);
            if (actor)
            {
                PxRigidActor* anchor_actor = start_actor ? static_cast<PxRigidActor*>(start_actor) : static_cast<PxRigidActor*>(body);
                // only the chassis end is a bush, a rod end onto the rack or another member is a bearing
                bool inboard = anchor_actor == static_cast<PxRigidActor*>(body);
                PxJoint* anchor_joint = inboard
                    ? create_bushing_joint(anchor_actor, actor, world_start, direction)
                    : static_cast<PxJoint*>(create_spherical_joint(anchor_actor, actor, world_start));
                if (!anchor_joint)
                {
                    multibody.actors[--multibody.actor_count] = nullptr;
                    actor->release();
                    return nullptr;
                }
                if (out_anchor_joint)
                {
                    *out_anchor_joint = anchor_joint;
                }
                if (out_anchor_is_bushing)
                {
                    // the fallback path hands back a spherical joint, so ask the joint and not the intent
                    *out_anchor_is_bushing = inboard && anchor_joint->is<PxD6Joint>() != nullptr;
                }
            }
            return actor;
    }


    bool Simulation::connect_link_to_upright(PxRigidDynamic* link, PxRigidDynamic* upright, const PxVec3& world_anchor)
    {
            if (!link || !upright)
            {
                return false;
            }
            return create_spherical_joint(link, upright, world_anchor) != nullptr;
    }


    bool Simulation::add_link_member(suspension_corner& corner, const PxVec3& world_start, const PxVec3& world_end, float mass, PxRigidDynamic* start_actor )
    {
            if (corner.member_count >= max_suspension_members)
            {
                return false;
            }

            PxJoint* anchor_joint = nullptr;
            bool anchor_is_bushing = false;
            PxRigidDynamic* link = create_link(world_start, world_end, mass, start_actor, &anchor_joint, &anchor_is_bushing);
            if (!link)
            {
                return false;
            }

            if (!connect_link_to_upright(link, corner.upright, world_end))
            {
                return false;
            }
            suspension_member& member = corner.members[corner.member_count++];
            member.actor = link;
            member.local_start = link->getGlobalPose().transformInv(world_start);
            member.local_end = link->getGlobalPose().transformInv(world_end);
            member.pivot_joint = anchor_joint;
            member.pivot_is_bushing = anchor_is_bushing;
            return true;
    }


    bool Simulation::add_wishbone(suspension_corner& corner, const PxVec3& inner_front, const PxVec3& inner_rear, const PxVec3& outer, float mass)
    {
            if (corner.member_count > max_suspension_members - 2)
            {
                return false;
            }

            PxVec3 center = (inner_front + inner_rear + outer) / 3.0f;
            // Dimension the mass proxy in chassis coordinates, then rotate it
            // with the car. World X/Z changed both inertia and shape on rebuild.
            const PxQuat chassis_rotation = body->getGlobalPose().q;
            const PxVec3 lateral_span = chassis_rotation.rotateInv(outer - inner_front);
            const PxVec3 pivot_span = chassis_rotation.rotateInv(inner_front - inner_rear);
            PxVec3 extents = PxVec3(PxMax(fabsf(lateral_span.x) * 0.5f, 0.03f), 0.018f, PxMax(fabsf(pivot_span.z) * 0.5f, 0.03f));
            PxRigidDynamic* arm = create_mechanism_actor(PxTransform(center, chassis_rotation), PxBoxGeometry(extents), mass);
            if (!arm)
            {
                return false;
            }

            // both inner pivots are bushed and the load path through each is the line out to the ball
            // joint, the outer joint itself stays a bearing because that is what it is
            PxJoint* front_bush = create_bushing_joint(body, arm, inner_front, outer - inner_front);
            PxJoint* rear_bush = create_bushing_joint(body, arm, inner_rear, outer - inner_rear);
            if (!front_bush || !rear_bush || !create_spherical_joint(arm, corner.upright, outer))
            {
                return false;
            }
            suspension_member& front_member = corner.members[corner.member_count++];
            front_member.actor = arm;
            front_member.local_start = arm->getGlobalPose().transformInv(inner_front);
            front_member.local_end = arm->getGlobalPose().transformInv(outer);
            front_member.pivot_joint = front_bush;
            front_member.pivot_is_bushing = front_bush->is<PxD6Joint>() != nullptr;
            suspension_member& rear_member = corner.members[corner.member_count++];
            rear_member.actor = arm;
            rear_member.local_start = arm->getGlobalPose().transformInv(inner_rear);
            rear_member.local_end = arm->getGlobalPose().transformInv(outer);
            rear_member.pivot_joint = rear_bush;
            rear_member.pivot_is_bushing = rear_bush->is<PxD6Joint>() != nullptr;
            return true;
    }


    bool Simulation::add_macpherson_strut(suspension_corner& corner, const PxVec3& top, const PxVec3& bottom, float mass)
    {
            if (corner.member_count >= max_suspension_members)
            {
                return false;
            }

            PxJoint* anchor_joint = nullptr;
            bool anchor_is_bushing = false;
            PxRigidDynamic* strut = create_link(top, bottom, mass, nullptr, &anchor_joint, &anchor_is_bushing);
            if (!strut)
            {
                return false;
            }

            PxTransform strut_pose = strut->getGlobalPose();
            PxTransform upright_pose = corner.upright->getGlobalPose();
            PxTransform strut_frame(strut_pose.transformInv(bottom), PxQuat(PxIdentity));
            PxTransform upright_frame(upright_pose.transformInv(bottom), upright_pose.q.getConjugate() * strut_pose.q);
            PxD6Joint* slider = PxD6JointCreate(*multibody.physics, strut, strut_frame, corner.upright, upright_frame);
            if (!slider)
            {
                return false;
            }

            slider->setMotion(PxD6Axis::eX, PxD6Motion::eLIMITED);
            slider->setMotion(PxD6Axis::eY, PxD6Motion::eLOCKED);
            slider->setMotion(PxD6Axis::eZ, PxD6Motion::eLOCKED);
            slider->setMotion(PxD6Axis::eTWIST, PxD6Motion::eFREE);
            slider->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLOCKED);
            slider->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLOCKED);
            slider->setLinearLimit(PxD6Axis::eX, PxJointLinearLimitPair(multibody.physics->getTolerancesScale(), -cfg.suspension_travel, cfg.suspension_travel));
            register_multibody_joint(slider);

            suspension_member& member = corner.members[corner.member_count++];
            member.actor = strut;
            member.local_start = strut_pose.transformInv(top);
            member.local_end = strut_pose.transformInv(bottom);
            member.pivot_joint = anchor_joint;
            member.pivot_is_bushing = anchor_is_bushing;
            return true;
    }


    bool Simulation::add_steering_stop(suspension_corner& corner, PxRigidDynamic* upright, const PxTransform& chassis_pose, const PxVec3& wheel_world, float angle_limit)
    {
            PxQuat axis_frame(PxPi * 0.5f, PxVec3(0.0f, 0.0f, 1.0f));
            PxQuat world_frame_rotation = chassis_pose.q * axis_frame;
            PxTransform chassis_frame(chassis_pose.transformInv(wheel_world), axis_frame);
            PxTransform upright_pose = upright->getGlobalPose();
            PxTransform upright_frame(upright_pose.transformInv(wheel_world), upright_pose.q.getConjugate() * world_frame_rotation);
            PxD6Joint* stop = PxD6JointCreate(*multibody.physics, body, chassis_frame, upright, upright_frame);
            if (!stop)
            {
                return false;
            }

            // A long-travel linkage can fold past its pivots and still satisfy
            // every link length. Joint X points up, so the radial stop only
            // bounds horizontal hub motion and leaves bump and droop free.
            const float hub_excursion = fabsf(chassis_frame.p.x) * 0.25f;
            stop->setMotion(PxD6Axis::eX, PxD6Motion::eFREE);
            stop->setMotion(PxD6Axis::eY, PxD6Motion::eLIMITED);
            stop->setMotion(PxD6Axis::eZ, PxD6Motion::eLIMITED);
            stop->setDistanceLimit(PxJointLinearLimit(hub_excursion));

            // Limit upright tilt independently of steering about chassis up.
            constexpr float max_tilt = PxPi / 9.0f; // 20 degrees from the design pose
            stop->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLIMITED);
            stop->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLIMITED);
            stop->setSwingLimit(PxJointLimitCone(max_tilt, max_tilt));
            stop->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLIMITED);
            stop->setTwistLimit(PxJointAngularLimitPair(-angle_limit, angle_limit));
            register_multibody_joint(stop);
            corner.steering_stop = stop;
            corner.steering_limit = angle_limit;
            return true;
    }


    PxVec3 Simulation::hardpoint_world(const PxTransform& chassis_pose, const PxVec3& local_point) const
    {
            return chassis_pose.transform(local_point);
    }


    float Simulation::mechanism_actor_mass()
    {
            auto link_count = [](suspension_mechanism mechanism)
            {
                if (mechanism == suspension_mechanism::multi_link)
                {
                    return 4;
                }
                return 2;
            };

            int suspension_links = link_count(spec.front_geometry.mechanism) * 2 + link_count(spec.rear_geometry.mechanism) * 2 + 4; // one toe or steering link per wheel
            float mass = (cfg.wheel_mass + spec.upright_mass) * static_cast<float>(wheel_count)
                + spec.suspension_link_mass * static_cast<float>(suspension_links)
                + spec.steering_rack_mass;
            if (spec.front_arb_stiffness > 0.0f)
            {
                mass += spec.arb_mass;
            }
            if (spec.rear_arb_stiffness > 0.0f)
            {
                mass += spec.arb_mass;
            }
            mass += spec.coilover_mass * static_cast<float>(wheel_count);
            bool drives_front = spec.drivetrain_type == 1 || spec.drivetrain_type == 2;
            bool drives_rear = spec.drivetrain_type == 0 || spec.drivetrain_type == 2;
            int driven_wheels = (drives_front ? 2 : 0) + (drives_rear ? 2 : 0);
            int driven_axles = (drives_front ? 1 : 0) + (drives_rear ? 1 : 0);
            mass += spec.halfshaft_mass * static_cast<float>(driven_wheels);
            mass += spec.driveshaft_mass * static_cast<float>(PxMax(driven_axles, 1));
            mass += spec.differential_mass * static_cast<float>(driven_axles);
            // gearbox and axle flanges carry driveline inertia, token mass for the actors
            mass += 4.0f;
            return mass;
    }


    float Simulation::design_corner_mass(int i)
    {
            const float front = get_weight_distribution_front();
            return cfg.mass * 0.5f * (is_front(i) ? front : 1.0f - front);
    }


    float Simulation::supported_corner_mass(int i)
    {
            // Static reactions from the modelled mass centres, assuming vertical
            // hub translation. A two-ended rod has its centre at half span,
            // a triangular wishbone at one third. The strut guide stays on
            // the chassis side of the slider. Every corner has a toe/tie rod.
            const auto mechanism = (is_front(i) ? spec.front_geometry : spec.rear_geometry).mechanism;
            const float arms = mechanism == suspension_mechanism::multi_link ? 4.0f * 0.5f :
                               mechanism == suspension_mechanism::double_wishbone ? 2.0f / 3.0f : 1.0f / 3.0f;
            const float links = (arms + 0.5f) * spec.suspension_link_mass;
            const float shaft = (spec.part_time_4wd || is_driven(i)) ? 0.5f * PxMax(spec.halfshaft_mass, 0.5f) : 0.0f;
            const float rod = PxMax(spec.coilover_mass * 0.45f, 0.4f);
            return PxMax(design_corner_mass(i) - cfg.wheel_mass - spec.upright_mass - links - shaft - rod, 1.0f);
    }


    float Simulation::design_ride_height(int i, float pressure)
    {
            return loaded_axle_height(spec, cfg.wheel_radius_for(i), wheel_offsets[i].y, design_corner_mass(i), pressure);
    }


    Simulation::ride_pose Simulation::design_ride_pose()
    {
            auto height = [&](int i)
            {
                return design_ride_height(i, hot_tire_pressure(spec, i, wheels[i].thermal.core, wheels[i].damage, ambient_pressure / 100000.0f));
            };
            return ride_pose::from_axles(height(front_left), height(rear_left), cfg.wheelbase);
    }


    float Simulation::chassis_mass()
    {
            return PxMax(cfg.mass - mechanism_actor_mass(), 100.0f);
    }


    bool Simulation::has_authored_inertia() const
    {
            return spec.inertia_xx > 0.0f && spec.inertia_yy > 0.0f && spec.inertia_zz > 0.0f;
    }


    void Simulation::apply_chassis_mass_properties(float mass, const PxVec3& com_local)
    {
            if (!body)
            {
                return;
            }

            float safe_mass = PxMax(mass, 0.1f);
            PxVec3 safe_com = com_local;
            if (has_authored_inertia())
            {
                body->setMass(safe_mass);
                body->setCMassLocalPose(PxTransform(safe_com));
                PxMat33 tensor(PxVec3(spec.inertia_xx, spec.inertia_xy, spec.inertia_xz), PxVec3(spec.inertia_xy, spec.inertia_yy, spec.inertia_yz), PxVec3(spec.inertia_xz, spec.inertia_yz, spec.inertia_zz));
                PxVec3 principal; PxQuat axes;
                if (physical_inertia(tensor, principal, axes))
                {
                    body->setCMassLocalPose(PxTransform(safe_com, axes));
                    body->setMassSpaceInertiaTensor(principal);
                }
                else PxRigidBodyExt::setMassAndUpdateInertia(*body, safe_mass, &safe_com);
            }
            else
            {
                PxRigidBodyExt::setMassAndUpdateInertia(*body, safe_mass, &safe_com);
            }
    }


    void Simulation::update_assembled_center_of_mass()
    {
            if (!body)
            {
                return;
            }

            float mechanism_mass = 0.0f;
            PxTransform chassis_pose = body->getGlobalPose();
            PxVec3 mechanism_moment = PxVec3(0.0f);
            for (int i = 0; i < multibody.actor_count; i++)
            {
                PxRigidDynamic* actor = multibody.actors[i];
                if (!actor)
                {
                    continue;
                }
                float actor_mass = actor->getMass();
                PxVec3 actor_center = actor->getGlobalPose().transform(actor->getCMassLocalPose().p);
                mechanism_mass += actor_mass;
                mechanism_moment += chassis_pose.transformInv(actor_center) * actor_mass;
            }

            // Optional/short shafts and mass floors make the pre-build estimate
            // differ from the actors actually created. Reconcile the curb mass.
            float body_mass = PxMax(cfg.mass - mechanism_mass, 100.0f);
            float total_mass = body_mass + mechanism_mass;
            PxVec3 target_local(spec.center_of_mass_x, spec.center_of_mass_y, spec.center_of_mass_z);
            PxVec3 chassis_center_local = (target_local * total_mass - mechanism_moment) / PxMax(body_mass, 1.0f);
            apply_chassis_mass_properties(body_mass, chassis_center_local);
            if (!has_authored_inertia() || spec.inertia_is_assembled)
            {
                // The regression includes wheels and suspension. Remove their actual
                // contributions in the design pose before assigning the sprung body.
                const PxMat33 desired = !has_authored_inertia()
                    ? PxMat33::createDiagonal(estimate_vehicle_inertia(total_mass, cfg.length, cfg.width, cfg.height))
                    : PxMat33(PxVec3(spec.inertia_xx, spec.inertia_xy, spec.inertia_xz),
                        PxVec3(spec.inertia_xy, spec.inertia_yy, spec.inertia_yz), PxVec3(spec.inertia_xz, spec.inertia_yz, spec.inertia_zz));
                PxMat33 remaining = desired - parallel_axis(body_mass, chassis_center_local - target_local);
                for (int i = 0; i < multibody.actor_count; ++i)
                    if (multibody.actors[i]) remaining -= actor_inertia_about(*multibody.actors[i], chassis_pose, target_local);
                PxVec3 principal; PxQuat axes;
                if (physical_inertia(remaining, principal, axes))
                {
                    body->setCMassLocalPose(PxTransform(chassis_center_local, axes));
                    body->setMassSpaceInertiaTensor(principal);
                }
                else
                {
                    SP_LOG_ERROR("Assembled inertia is incompatible with mechanism mass distribution; deriving chassis inertia from shape");
                    PxRigidBodyExt::setMassAndUpdateInertia(*body, body_mass, &chassis_center_local);
                }
            }
            // Both brake controllers need the whole car, including legacy
            // presets that only specify a sprung-body tensor.
            assembled_yaw_inertia = get_assembled_inertia().column1.y;
    }


    bool Simulation::export_chassis_hulls(const std::string& path, const std::string& car_id) const
    {
        if (!body || car_id.empty() || car_id.find_first_of(",\r\n\"") != std::string::npos) return false;
        std::vector<PxShape*> shapes(body->getNbShapes());
        body->getShapes(shapes.data(), static_cast<PxU32>(shapes.size()));
        PxU32 vertices = 0;
        for (auto* shape : shapes)
        {
            if (shape->getGeometry().getType() != PxGeometryType::eCONVEXMESH) return false;
            vertices += static_cast<const PxConvexMeshGeometry&>(shape->getGeometry()).convexMesh->getNbVertices();
        }
        if (!vertices) return false;

        FILE* output = nullptr;
        fopen_s(&output, path.c_str(), "w");
        if (!output) return false;
        fprintf(output, "hull,x,y,z,vertices,car\n");
        for (size_t index = 0; index < shapes.size(); ++index)
        {
            auto* shape = shapes[index];
            const auto& convex = static_cast<const PxConvexMeshGeometry&>(shape->getGeometry());
            for (PxU32 i = 0; i < convex.convexMesh->getNbVertices(); ++i)
            {
                PxVec3 point = shape->getLocalPose().transform(convex.scale.transform(convex.convexMesh->getVertices()[i]));
                fprintf(output, "%zu,%.9g,%.9g,%.9g,%u,%s\n", index, point.x, point.y, point.z, vertices, car_id.c_str());
            }
        }
        const bool success = !ferror(output);
        return fclose(output) == 0 && success;
    }


    PxMat33 Simulation::get_assembled_inertia() const
    {
        if (!body) return PxMat33(PxZero);
        PxTransform frame = body->getGlobalPose();
        PxVec3 origin(spec.center_of_mass_x, spec.center_of_mass_y, spec.center_of_mass_z);
        PxMat33 tensor = actor_inertia_about(*body, frame, origin);
        for (int i = 0; i < multibody.actor_count; ++i)
            if (multibody.actors[i]) tensor += actor_inertia_about(*multibody.actors[i], frame, origin);
        return tensor;
    }


    bool Simulation::create_suspension_corner(int wheel_index, const suspension_geometry& geometry)
    {
            suspension_corner& corner = multibody.corners[wheel_index];
            PxTransform chassis_pose = body->getGlobalPose();
            PxVec3 wheel_local = wheel_offsets[wheel_index];
            PxVec3 wheel_world = hardpoint_world(chassis_pose, wheel_local);
            float side = wheel_local.x < 0.0f ? -1.0f : 1.0f;
            const suspension_pickups pickups = resolve_pickups(geometry, wheel_local, cfg.wheel_radius_for(wheel_index), is_front(wheel_index), cfg.wheelbase);
            // authored hardpoints are used as written, so say when they steer the wheel through its travel
            float bump_steer = 0.0f;
            if (geometry.explicit_hardpoints && side < 0.0f && bump_steer_gradient(pickups, wheel_local, bump_steer) && fabsf(bump_steer) > 0.17f)
            {
                SP_LOG_WARNING("%s suspension hardpoints toe the wheel %.2f deg per cm of bump, move the toe link inner pivot until it tracks the arms", is_front(wheel_index) ? "front" : "rear", bump_steer * 0.573f);
            }
            float camber = is_front(wheel_index) ? spec.front_camber : spec.rear_camber;
            float toe = is_front(wheel_index) ? spec.front_toe : spec.rear_toe;
            // negative camber must lean the wheel top inboard and positive toe must point the leading
            // edge inboard, the unnegated rotation produced the mirror of both on each side
            PxQuat alignment = PxQuat(-side * toe, PxVec3(0.0f, 1.0f, 0.0f)) * PxQuat(-side * camber, PxVec3(0.0f, 0.0f, 1.0f));
            PxTransform wheel_pose(wheel_world, chassis_pose.q * alignment);

            // the upright spans its two ball joints, a token box gave it far less inertia than the casting
            // it stands in for and left the solver fighting long levers on a body that barely resisted them
            float upright_half_x = PxMax(PxMax(geometry.upper_upright_inset, geometry.lower_upright_inset) * 0.5f, 0.04f);
            float upright_half_y = PxMax((geometry.upper_upright_y - geometry.lower_upright_y) * 0.5f, 0.10f);
            corner.upright = create_mechanism_actor(wheel_pose, PxBoxGeometry(upright_half_x, upright_half_y, 0.06f), spec.upright_mass);
            corner.wheel_body = create_mechanism_actor(wheel_pose, PxSphereGeometry(cfg.wheel_radius_for(wheel_index) * wheel_inertia_shape_radius_scale), cfg.wheel_mass);
            if (!corner.upright || !corner.wheel_body)
            {
                return false;
            }
            float wheel_inertia = PxMax(wheel_moi[wheel_index], 0.1f);
            corner.wheel_body->setMassSpaceInertiaTensor(PxVec3(wheel_inertia, wheel_inertia * 0.65f, wheel_inertia * 0.65f));
            // the physx default angular limit prevents high gear upshifts
            corner.wheel_body->setMaxAngularVelocity(500.0f);
            // without this physx integrates angular velocity as if the inertia were a sphere, so steering or
            // cambering a spinning wheel returns no precession torque into the upright and the rack
            corner.wheel_body->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_GYROSCOPIC_FORCES, true);
            // Sweep the rim guard for impacts. Speculative CCD extrapolates
            // each rotating facet along its tangent and can hit a flat road
            // through an intact tire at high rpm, unloading the suspension.
            corner.wheel_body->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_CCD, true);
            // guard recovery is capped so deep contacts cannot launch the chassis
            corner.wheel_body->setMaxDepenetrationVelocity(2.0f);
            PxVec3 rim_points[32];
            for (int j = 0; j < 32; ++j)
            {
                float angle = PxTwoPi * static_cast<float>(j % 16) / 16;
                float radius = spec.tire_rim_radius > 0.0f ? spec.tire_rim_radius + 0.01f : cfg.wheel_radius_for(wheel_index) * 0.78f;
                rim_points[j] = PxVec3((j < 16 ? -1.0f : 1.0f) * cfg.wheel_width_for(wheel_index) * 0.46f, radius * cosf(angle), radius * sinf(angle));
            }
            PxConvexMeshDesc rim_desc;
            rim_desc.points.count = 32; rim_desc.points.stride = sizeof(PxVec3); rim_desc.points.data = rim_points;
            rim_desc.flags = PxConvexFlag::eCOMPUTE_CONVEX;
            PxCookingParams cooking(multibody.physics->getTolerancesScale());
            PxConvexMesh* rim_mesh = PxCreateConvexMesh(cooking, rim_desc, multibody.physics->getPhysicsInsertionCallback());
            if (!rim_mesh) return false;
            PxShape* rim = multibody.physics->createShape(PxConvexMeshGeometry(rim_mesh), *material, true);
            rim_mesh->release();
            if (!rim) return false;
            rim->setFlag(PxShapeFlag::eSCENE_QUERY_SHAPE, false);
            rim->setSimulationFilterData(PxFilterData(0, 0, 2, multibody_collision_group()));
            rim->setContactOffset(0.005f);
            rim->userData = &rim_give[wheel_index];
            corner.wheel_body->attachShape(*rim); rim->release();
            if (!attach_brake_shapes(wheel_index)) return false;

            corner.wheel_joint = PxRevoluteJointCreate(*multibody.physics, corner.upright, PxTransform(PxIdentity), corner.wheel_body, PxTransform(PxIdentity));
            if (!corner.wheel_joint)
            {
                return false;
            }
            corner.wheel_joint->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
            corner.wheel_joint->setConstraintFlag(PxConstraintFlag::eDRIVE_LIMITS_ARE_FORCES, true);
            register_multibody_joint(corner.wheel_joint);
            // The rear toe link still controls bump steer inside the safety stops.
            constexpr float rear_toe_limit = PxPi / 12.0f; // 15 degrees
            const float steering_limit = is_front(wheel_index) ? PxClamp(fabsf(spec.max_steer_angle), 0.1f, 1.2f) : rear_toe_limit;
            if (!add_steering_stop(corner, corner.upright, chassis_pose, wheel_world, steering_limit))
            {
                return false;
            }

            if (geometry.mechanism == suspension_mechanism::multi_link)
            {
                for (int i = 0; i < 4; ++i)
                    if (!add_link_member(corner, hardpoint_world(chassis_pose, pickups.inner[i]), hardpoint_world(chassis_pose, pickups.outer[i]), spec.suspension_link_mass)) return false;
            }
            else
            {
                if (!add_wishbone(corner, hardpoint_world(chassis_pose, pickups.inner[2]), hardpoint_world(chassis_pose, pickups.inner[3]), hardpoint_world(chassis_pose, pickups.outer[2]), spec.suspension_link_mass)) return false;
                if (geometry.mechanism == suspension_mechanism::double_wishbone &&
                    !add_wishbone(corner, hardpoint_world(chassis_pose, pickups.inner[0]), hardpoint_world(chassis_pose, pickups.inner[1]), hardpoint_world(chassis_pose, pickups.outer[0]), spec.suspension_link_mass)) return false;
            }
            // The fifth link determines rear toe through travel; a yaw lock
            // would suppress both bump steer and compliant steer.
            if (!is_front(wheel_index) && !add_link_member(corner, hardpoint_world(chassis_pose, pickups.toe_inner), hardpoint_world(chassis_pose, pickups.toe_outer), spec.suspension_link_mass)) return false;
            PxVec3 shock_top_local = pickups.shock_top;
            PxVec3 shock_bottom_local = pickups.shock_bottom;
            PxVec3 shock_top_world = hardpoint_world(chassis_pose, shock_top_local);
            PxVec3 shock_bottom_world = hardpoint_world(chassis_pose, shock_bottom_local);
            if (geometry.mechanism == suspension_mechanism::macpherson && !add_macpherson_strut(corner, shock_top_world, shock_bottom_world, spec.suspension_link_mass))
            {
                return false;
            }
            if (geometry.mechanism == suspension_mechanism::macpherson)
            {
                // The upright of a strut is its damper tube, and the strut link is the rod sliding in it.
                // The shape shows where it is. Mass and inertia of the upright already include it.
                const PxVec3 axis = shock_bottom_world - shock_top_world;
                const float tube_length = axis.magnitude() * damper_overlap;
                PxShape* tube = multibody.physics->createShape(PxCapsuleGeometry(damper_tube_radius, PxMax(tube_length * 0.5f - damper_tube_radius, 0.01f)), *material, true);
                if (!tube) return false;
                configure_mechanism_shape(tube);
                const PxVec3 direction = axis.getNormalized();
                const PxTransform tube_pose(shock_bottom_world - direction * (tube_length * 0.5f), PxShortestRotation(PxVec3(1.0f, 0.0f, 0.0f), direction));
                tube->setLocalPose(corner.upright->getGlobalPose().transformInv(tube_pose));
                const bool attached = corner.upright->attachShape(*tube);
                tube->release();
                if (!attached) return false;
            }
            corner.chassis_shock_anchor = shock_top_local;
            corner.upright_shock_anchor = corner.upright->getGlobalPose().transformInv(shock_bottom_world);
            const float static_load = supported_corner_mass(wheel_index) * 9.81f;
            // Include lateral hub motion and upright rotation even when the
            // damper is the upper locating member of a MacPherson strut.
            const float motion_ratio = suspension_motion_ratio(pickups, wheel_local);
            if (!std::isfinite(motion_ratio) || motion_ratio < 0.1f || motion_ratio > 3.0f) return false;
            corner.design_motion_ratio = motion_ratio;
            // Stops and packers are tuned at a damper that stands straight on the lower ball joint. Where the damper
            // stands beside the drive shaft they get the leverage back, so the wheel feels the authored rates.
            corner.stop_scale = 1.0f;
            if (!geometry.explicit_hardpoints && geometry.mechanism != suspension_mechanism::macpherson)
            {
                suspension_pickups upright_damper = pickups;
                upright_damper.shock_top = wheel_local + PxVec3(-side * geometry.strut_top_inset, geometry.strut_top_y, 0.0f);
                upright_damper.shock_bottom = wheel_local + PxVec3(0.0f, geometry.lower_upright_y, 0.0f);
                const float ratio = suspension_motion_ratio(upright_damper, wheel_local) / motion_ratio;
                corner.stop_scale = std::isfinite(ratio) ? PxClamp(ratio * ratio, 0.5f, 2.0f) : 1.0f;
            }
            wheels[wheel_index].motion_ratio = motion_ratio;
            corner.shock_stiffness = spring_stiffness[wheel_index] / (motion_ratio * motion_ratio);
            corner.shock_damping = spring_damping[wheel_index] / (motion_ratio * motion_ratio);
            // Virtual work: Fwheel = Fshock * ds/dz. Preload supports the
            // requested wheel load at the authored design position.
            corner.shock_design_length = (shock_top_world - shock_bottom_world).magnitude();
            corner.shock_rest_length = corner.shock_design_length + static_load / (motion_ratio * PxMax(corner.shock_stiffness, 1.0f));
            corner.shock_length = corner.shock_design_length;

            corner.travel_joint = nullptr;
            // coilover prismatic already limits shock travel, a second distance joint on the
            // same anchors fights physx and can dump chassis velocity in one frame
            if (geometry.mechanism != suspension_mechanism::macpherson)
            {
                if (!create_coilover(wheel_index))
                {
                    return false;
                }
            }
            if (geometry.mechanism != suspension_mechanism::macpherson
                && !has_physical_coilover(wheel_index))
            {
                corner.travel_joint = PxDistanceJointCreate(
                    *multibody.physics,
                    body,
                    local_anchor(body, shock_top_world),
                    corner.upright,
                    local_anchor(corner.upright, shock_bottom_world));
                if (!corner.travel_joint)
                {
                    return false;
                }
                corner.travel_joint->setMinDistance(
                    PxMax(corner.shock_design_length - (cfg.suspension_travel * corner.design_motion_ratio), 0.05f));
                corner.travel_joint->setMaxDistance(
                    corner.shock_rest_length + (cfg.suspension_travel * corner.design_motion_ratio) * 0.15f);
                corner.travel_joint->setDistanceJointFlag(
                    PxDistanceJointFlag::eMIN_DISTANCE_ENABLED, true);
                corner.travel_joint->setDistanceJointFlag(
                    PxDistanceJointFlag::eMAX_DISTANCE_ENABLED, true);
                register_multibody_joint(corner.travel_joint);
            }

            return attach_spring_shape(wheel_index, geometry.mechanism == suspension_mechanism::macpherson);
    }


    bool Simulation::attach_brake_shapes(int wheel_index)
    {
            // The disc turns with the wheel, the caliper is held by the upright. Both only mark the place of the
            // part: their mass is in the wheel and the upright, and the brake torque acts between those two bodies.
            suspension_corner& corner = multibody.corners[wheel_index];
            const bool front = is_front(wheel_index);
            const float side = wheel_offsets[wheel_index].x < 0.0f ? -1.0f : 1.0f;
            const float radius = spec.disc_radius(front, cfg.wheel_radius_for(wheel_index));
            const float authored = front ? spec.front_disc_thickness : spec.rear_disc_thickness;
            const float half_thickness = 0.5f * (authored > 0.0f ? authored : brake_disc_thickness);
            const PxVec3 center(-side * brake_disc_offset, 0.0f, 0.0f);

            PxVec3 points[48];
            for (int j = 0; j < 48; ++j)
            {
                const float angle = PxTwoPi * static_cast<float>(j % 24) / 24.0f;
                points[j] = PxVec3(j < 24 ? -half_thickness : half_thickness, radius * cosf(angle), radius * sinf(angle));
            }
            PxConvexMeshDesc desc;
            desc.points.count = 48;
            desc.points.stride = sizeof(PxVec3);
            desc.points.data = points;
            desc.flags = PxConvexFlag::eCOMPUTE_CONVEX;
            PxCookingParams cooking(multibody.physics->getTolerancesScale());
            PxConvexMesh* mesh = PxCreateConvexMesh(cooking, desc, multibody.physics->getPhysicsInsertionCallback());
            if (!mesh)
            {
                return false;
            }
            auto attach = [&](PxRigidDynamic* actor, const PxGeometry& geometry, const PxVec3& position) -> bool
            {
                PxShape* shape = multibody.physics->createShape(geometry, *material, true);
                if (!shape)
                {
                    return false;
                }
                configure_mechanism_shape(shape);
                shape->setLocalPose(PxTransform(position));
                const bool attached = actor->attachShape(*shape);
                shape->release();
                return attached;
            };
            const bool disc = attach(corner.wheel_body, PxConvexMeshGeometry(mesh), center);
            mesh->release();
            // front calipers trail the axle, rear ones lead it
            const PxVec3 half_extents(0.072f, radius * 0.54f, radius * 0.40f);
            const PxVec3 caliper = center + PxVec3(-side * 0.014f, 0.0f, (front ? -1.0f : 1.0f) * radius * 0.76f);
            return disc && attach(corner.upright, PxBoxGeometry(half_extents), caliper);
    }


    bool Simulation::attach_spring_shape(int wheel_index, bool strut)
    {
            suspension_corner& corner = multibody.corners[wheel_index];
            // the strut link is the last member added so far, it is the rod of its damper
            PxRigidDynamic* rod = strut ? (corner.member_count > 0 ? corner.members[corner.member_count - 1].actor : nullptr) : corner.coilover_unit.rod;
            if (!rod)
            {
                return true;
            }
            const PxVec3 top = body->getGlobalPose().transform(corner.chassis_shock_anchor);
            const PxVec3 bottom = body->getGlobalPose().transformInv(corner.upright->getGlobalPose().transform(corner.upright_shock_anchor));
            const float height = corner.chassis_shock_anchor.y - bottom.y;
            const float seat = spring_seat_gap + height * (strut ? spring_seat_share_strut : spring_seat_share);
            corner.spring_design_length = seat - spring_top_gap;
            corner.spring_start = rod->getGlobalPose().transformInv(top) + PxVec3(spring_top_gap, 0.0f, 0.0f);
            corner.spring_shape = multibody.physics->createShape(PxBoxGeometry(0.05f, spring_radius, spring_radius), *material, true);
            if (!corner.spring_shape)
            {
                return false;
            }
            configure_mechanism_shape(corner.spring_shape);
            update_spring_shape(corner);
            const bool attached = rod->attachShape(*corner.spring_shape);
            corner.spring_shape->release(); // the body keeps it
            return attached;
    }


    void Simulation::update_spring_shape(suspension_corner& corner)
    {
            if (!corner.spring_shape)
            {
                return;
            }
            // x of the rod runs down the damper, the seat moves up it with compression
            const float length = PxMax(corner.spring_design_length + corner.shock_length - corner.shock_design_length, 0.02f);
            corner.spring_shape->setGeometry(PxBoxGeometry(length * 0.5f, spring_radius, spring_radius));
            corner.spring_shape->setLocalPose(PxTransform(corner.spring_start + PxVec3(length * 0.5f, 0.0f, 0.0f)));
    }


    bool Simulation::create_coilover(int wheel_index)
    {
            if (!is_valid_wheel(wheel_index))
            {
                return false;
            }

            suspension_corner& corner = multibody.corners[wheel_index];
            if (!corner.upright || !body)
            {
                return false;
            }

            PxTransform chassis_pose = body->getGlobalPose();
            PxVec3 top = chassis_pose.transform(corner.chassis_shock_anchor);
            PxVec3 bottom = corner.upright->getGlobalPose().transform(corner.upright_shock_anchor);
            PxVec3 delta = bottom - top;
            float length = delta.magnitude();
            if (length < 0.08f)
            {
                return false;
            }
            PxVec3 direction = delta / length;

            PxVec3 cross = PxVec3(1.0f, 0.0f, 0.0f).cross(direction);
            float dot = PxVec3(1.0f, 0.0f, 0.0f).dot(direction);
            PxQuat shock_rotation = dot < -0.9999f
                ? PxQuat(PxPi, PxVec3(0.0f, 1.0f, 0.0f))
                : PxQuat(cross.x, cross.y, cross.z, 1.0f + dot).getNormalized();

            // The rod hangs from the top mount and dips into the tube, which stands on the upright. The upper half
            // keeps the larger share of the mass, because it also carries the mount and the seat of the spring.
            const float half_length = length * damper_overlap;
            const float upper_mass = PxMax(spec.coilover_mass * 0.55f, 0.5f);
            const float lower_mass = PxMax(spec.coilover_mass * 0.45f, 0.4f);

            auto make_segment = [&](const PxVec3& a, const PxVec3& b, float radius, float mass) -> PxRigidDynamic*
            {
                float segment_length = (b - a).magnitude();
                PxCapsuleGeometry geometry(radius, PxMax(segment_length * 0.5f - radius, 0.01f));
                return create_mechanism_actor(PxTransform((a + b) * 0.5f, shock_rotation), geometry, mass);
            };

            coilover& unit = corner.coilover_unit;
            unit.rod = make_segment(top, top + direction * half_length, damper_rod_radius, upper_mass);
            unit.tube = make_segment(bottom - direction * half_length, bottom, damper_tube_radius, lower_mass);
            if (!unit.rod || !unit.tube)
            {
                return false;
            }

            if (!create_spherical_joint(body, unit.rod, top)
                || !create_spherical_joint(corner.upright, unit.tube, bottom))
            {
                return false;
            }

            // prismatic telescope between rod and tube, x runs down the shock, frames share the midpoint
            PxVec3 joint_world = top + direction * (length * 0.5f);
            PxTransform rod_frame(
                unit.rod->getGlobalPose().transformInv(joint_world),
                (unit.rod->getGlobalPose().q.getConjugate() * shock_rotation).getNormalized());
            PxTransform tube_frame(
                unit.tube->getGlobalPose().transformInv(joint_world),
                (unit.tube->getGlobalPose().q.getConjugate() * shock_rotation).getNormalized());
            unit.spring_joint = PxD6JointCreate(
                *multibody.physics,
                unit.rod,
                rod_frame,
                unit.tube,
                tube_frame);
            if (!unit.spring_joint)
            {
                return false;
            }

            float rest_length = corner.shock_rest_length;
            corner.coilover_unit.rest_length = rest_length;
            // bump is measured from ride height, droop still ends just past the spring's free length
            float min_x = (corner.shock_design_length - (cfg.suspension_travel * corner.design_motion_ratio)) - length;
            float max_x = (rest_length + (cfg.suspension_travel * corner.design_motion_ratio) * 0.15f) - length;
            // slide on x only, lock swing so tube and rod stay coaxial like a real damper
            // twist stays free so the rod can spin in the tube, same as halfshaft plunge
            corner.coilover_unit.spring_joint->setMotion(PxD6Axis::eX, PxD6Motion::eLIMITED);
            corner.coilover_unit.spring_joint->setMotion(PxD6Axis::eY, PxD6Motion::eLOCKED);
            corner.coilover_unit.spring_joint->setMotion(PxD6Axis::eZ, PxD6Motion::eLOCKED);
            corner.coilover_unit.spring_joint->setMotion(PxD6Axis::eTWIST, PxD6Motion::eFREE);
            corner.coilover_unit.spring_joint->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLOCKED);
            corner.coilover_unit.spring_joint->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLOCKED);
            corner.coilover_unit.spring_joint->setLinearLimit(
                PxD6Axis::eX,
                PxJointLinearLimitPair(multibody.physics->getTolerancesScale(), min_x, max_x));
            corner.coilover_unit.spring_joint->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
            register_multibody_joint(corner.coilover_unit.spring_joint);
            return true;
    }


    bool Simulation::has_physical_coilover(int wheel_index) const
    {
            if (wheel_index < 0 || wheel_index >= wheel_count)
            {
                return false;
            }
            const suspension_corner& corner = multibody.corners[wheel_index];
            return corner.coilover_unit.spring_joint != nullptr
                && corner.coilover_unit.tube != nullptr
                && corner.coilover_unit.rod != nullptr;
    }


    bool Simulation::create_locked_differential(int left, int right)
    {
            suspension_corner& left_corner = multibody.corners[left];
            suspension_corner& right_corner = multibody.corners[right];
            PxGearJoint* differential = PxGearJointCreate(*multibody.physics, left_corner.wheel_body, PxTransform(PxIdentity), right_corner.wheel_body, PxTransform(PxIdentity));
            if (!differential || !differential->setHinges(left_corner.wheel_joint, right_corner.wheel_joint))
            {
                if (differential)
                {
                    differential->release();
                }
                return false;
            }

            // The gear constraint sums the two angular rates. Both hinges
            // point along local +X, so a spool needs equal signs of rotation.
            differential->setGearRatio(-1.0f);
            register_multibody_joint(differential);
            return true;
    }


    bool Simulation::create_steering_rack()
    {
            PxTransform chassis_pose = body->getGlobalPose();
            const suspension_geometry& geometry = spec.front_geometry;
            const PxVec3& wheel_local = wheel_offsets[front_left];
            // The tie rod pivots come from the same resolved pickups as the arms. The rack sits where
            // the tie rod tracks the arms through travel, which is how bump steer is shimmed out.
            const suspension_pickups rack_pickups = resolve_pickups(geometry, wheel_local, cfg.wheel_radius_for(front_left), true, cfg.wheelbase);
            const float rack_half_length = fabsf(rack_pickups.toe_inner.x);
            const float rack_y = rack_pickups.toe_inner.y;
            const float front_z = rack_pickups.toe_inner.z;
            // Generated steering specifies the mean axle angle. Find the
            // rack stroke and corresponding inner upright stop together.
            // Explicit assemblies keep their authored individual twist limit
            // and the original nominal rack stroke as an upper bound.
            const float steering_arm = PxMax(fabsf(rack_pickups.toe_outer.z - wheel_local.z), 0.05f);
            float upper = geometry.explicit_hardpoints ? PxClamp(tanf(spec.max_steer_angle) * steering_arm, 0.03f, 0.20f) : 0.20f;
            float lower = 0, stop = 0;
            const auto heading = [](const PxTransform& pose) {
                const auto axle = pose.q.getBasisVector0();
                return atan2f(-axle.z, axle.x);
            };
            for (int i = 0; i < 21; ++i)
            {
                const float offset = i == 0 ? upper : (lower + upper) * 0.5f;
                PxTransform a(PxIdentity), b(PxIdentity);
                if (!solve_suspension_pose(rack_pickups, wheel_local, 0, a, offset) ||
                    !solve_suspension_pose(rack_pickups, wheel_local, 0, b, -offset))
                {
                    upper = offset;
                    continue;
                }
                // D6 twist about chassis Y excludes neutral camber and toe.
                const float mean = 0.5f * fabsf(heading(a) - heading(b));
                const float twist = 2.0f * PxMax(fabsf(atan2f(a.q.y, a.q.w)), fabsf(atan2f(b.q.y, b.q.w)));
                if (geometry.explicit_hardpoints ? twist > spec.max_steer_angle : (mean > spec.max_steer_angle || twist > 1.2f))
                {
                    upper = offset;
                    continue;
                }
                lower = offset;
                stop = twist;
                if (i == 0) break;
            }
            if (lower < 1e-5f || stop <= 0) return false;
            multibody.rack_travel = lower;
            if (!geometry.explicit_hardpoints)
            {
                for (int wheel_index : { front_left, front_right })
                {
                    auto& corner = multibody.corners[wheel_index];
                    corner.steering_limit = stop;
                    corner.steering_stop->setTwistLimit(PxJointAngularLimitPair(-stop, stop));
                }
            }
            // The two corners are mirrored. Solve the left linkage for both
            // directions of rack travel to get the inner and outer wheel angles.
            // A leading tie rod reverses rack motion relative to a trailing one.
            constexpr int intervals = decltype(multibody)::rack_intervals;
            for (int i = 1; i <= intervals; ++i)
            {
                const float offset = multibody.rack_travel * i / intervals;
                PxTransform plus(PxIdentity), minus(PxIdentity);
                if (!solve_suspension_pose(rack_pickups, wheel_local, 0, plus, offset) ||
                    !solve_suspension_pose(rack_pickups, wheel_local, 0, minus, -offset)) return false;
                const float mean = 0.5f * (heading(plus) - heading(minus));
                if (i == 1) multibody.rack_direction = copysignf(1.0f, mean);
                const float angle = mean * multibody.rack_direction;
                if (!(angle > multibody.rack_angles[i - 1]))
                {
                    SP_LOG_ERROR("Steering linkage reverses before full rack travel");
                    return false;
                }
                multibody.rack_angles[i] = angle;
            }
            PxVec3 rack_world = hardpoint_world(chassis_pose, PxVec3(0.0f, rack_y, front_z));
            multibody.rack = create_mechanism_actor(PxTransform(rack_world, chassis_pose.q), PxBoxGeometry(rack_half_length, 0.025f, 0.025f), spec.steering_rack_mass);
            if (!multibody.rack)
            {
                return false;
            }

            multibody.rack_joint = PxD6JointCreate(*multibody.physics, body, local_anchor(body, rack_world), multibody.rack, PxTransform(PxIdentity));
            if (!multibody.rack_joint)
            {
                return false;
            }
            multibody.rack_joint->setMotion(PxD6Axis::eX, PxD6Motion::eLIMITED);
            multibody.rack_joint->setMotion(PxD6Axis::eY, PxD6Motion::eLOCKED);
            multibody.rack_joint->setMotion(PxD6Axis::eZ, PxD6Motion::eLOCKED);
            multibody.rack_joint->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLOCKED);
            multibody.rack_joint->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLOCKED);
            multibody.rack_joint->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLOCKED);
            auto& column = multibody.column;
            column.configure(spec, multibody.rack_travel / handwheel_lock_rad);
            multibody.rack_joint->setLinearLimit(PxD6Axis::eX, column.limits(0));
            const float rack_mass = PxMax(spec.steering_rack_mass, 0.5f);
            const float rack_hold_stiffness = column.stiffness;
            // The rack also turns both upright/wheel assemblies through the tie rods.
            // Damping only its own mass leaves that reflected inertia underdamped:
            // landing forces can ring the rack and steer the car with zero input.
            float effective_rack_mass = rack_mass;
            for (int i : { front_left, front_right })
            {
                const auto& corner = multibody.corners[i];
                const float arm = steering_arm;
                effective_rack_mass += (corner.wheel_body->getMassSpaceInertiaTensor().y
                    + corner.upright->getMassSpaceInertiaTensor().y) / (arm * arm);
            }
            const float rack_hold_damping = 2.0f * sqrtf(rack_hold_stiffness * effective_rack_mass);
            PxD6JointDrive drive(rack_hold_stiffness, rack_hold_damping, PX_MAX_F32, false);
            drive.flags |= PxD6JointDriveFlag::eOUTPUT_FORCE;
            multibody.rack_joint->setDrive(PxD6Drive::eX, drive);
            column_twist = rack_displacement = rack_reaction = rack_filtered = steering_rack = 0.0f;
            register_multibody_joint(multibody.rack_joint);

            // X is the only limited axis. The distance limit is the
            // fixed housing stop, independent of the moving bar limits.
            multibody.rack_joint->setDistanceLimit(PxJointLinearLimit(multibody.rack_travel * 1.15f));

            for (int wheel_index : { front_left, front_right })
            {
                suspension_corner& corner = multibody.corners[wheel_index];
                float side = wheel_index == front_left ? -1.0f : 1.0f;
                PxVec3 rack_end_world = hardpoint_world(chassis_pose, PxVec3(side * rack_half_length, rack_y, front_z));
                PxVec3 upright_anchor_world = hardpoint_world(chassis_pose, resolve_pickups(geometry, wheel_offsets[wheel_index], cfg.wheel_radius_for(wheel_index), true, cfg.wheelbase).toe_outer);
                if (!add_link_member(corner, rack_end_world, upright_anchor_world, spec.suspension_link_mass, multibody.rack))
                {
                    return false;
                }
            }
            return true;
    }


    float anti_roll_bar::twist() const
    {
        return torsion_joint ? torsion_joint->getTwistAngle() : 0.0f;
    }

    float anti_roll_bar::torque() const
    {
        if (!torsion_joint) return 0.0f;
        PxVec3 force, moment;
        torsion_joint->getConstraint()->getForce(force, moment);
        const PxTransform frame = left_half->getGlobalPose() * torsion_joint->getLocalPose(PxJointActorIndex::eACTOR0);
        return moment.dot(frame.q.getBasisVector0());
    }

    PxVec3 anti_roll_bar::reaction(PxSphericalJoint* lower)
    {
        if (!lower) return PxVec3(0.0f);
        PxVec3 force, moment;
        lower->getConstraint()->getForce(force, moment);
        return force;
    }

    bool Simulation::create_anti_roll_bar(anti_roll_bar& arb, int left, int right, float stiffness)
    {
            if (stiffness <= 0.0f)
            {
                return true;
            }

            suspension_corner& left_corner = multibody.corners[left];
            suspension_corner& right_corner = multibody.corners[right];
            if (!left_corner.upright || !right_corner.upright)
            {
                return false;
            }

            PxTransform chassis_pose = body->getGlobalPose();
            // The lower arm is built first for wishbones/struts and after the upper
            // pair for multi-link suspensions. Mount on the leg facing the bar.
            const auto& geometry = is_front(left) ? spec.front_geometry : spec.rear_geometry;
            const int lower = geometry.mechanism == suspension_mechanism::multi_link ? 2 : 0;
            auto lower_leg = [&](const suspension_corner& corner) -> const suspension_member&
            {
                const auto& a = corner.members[lower];
                const auto& b = corner.members[lower + 1];
                const float za = chassis_pose.transformInv(a.actor->getGlobalPose().transform(a.local_start)).z;
                const float zb = chassis_pose.transformInv(b.actor->getGlobalPose().transform(b.local_start)).z;
                return (is_front(left) ? za < zb : za > zb) ? a : b;
            };
            const auto& left_leg = lower_leg(left_corner);
            const auto& right_leg = lower_leg(right_corner);
            // Infer the outboard-most pickup with room for the sidewall and link.
            // Keep it inboard of the steered tire even at full lock.
            const float sweep = is_front(left) ? cfg.wheel_radius_for(left) * sinf(left_corner.steering_limit) : 0.0f;
            const float clearance = 0.5f * cfg.wheel_width_for(left) + 0.04f + sweep;
            const float half_track = 0.5f * (is_front(left) ? cfg.track_front : cfg.track_rear);
            auto pickup_ratio = [&](const suspension_member& leg)
            {
                const PxTransform pose = chassis_pose.transformInv(leg.actor->getGlobalPose());
                const float inner = fabsf(pose.transform(leg.local_start).x);
                const float outer = fabsf(pose.transform(leg.local_end).x);
                return PxClamp((half_track - clearance - inner) / PxMax(outer - inner, 0.01f), 0.35f, 0.8f);
            };
            arb.pickup_ratio = PxMin(pickup_ratio(left_leg), pickup_ratio(right_leg));
            auto pickup = [&](const suspension_member& leg)
            {
                return leg.actor->getGlobalPose().transform(leg.local_start + (leg.local_end - leg.local_start) * arb.pickup_ratio);
            };
            const PxVec3 left_bottom = pickup(left_leg);
            const PxVec3 right_bottom = pickup(right_leg);
            const PxVec3 l = chassis_pose.transformInv(left_bottom);
            const PxVec3 r = chassis_pose.transformInv(right_bottom);
            arb.arm_length = PxMax(0.16f, 1.25f * cfg.suspension_travel * arb.pickup_ratio);
            const float arm_z = is_front(left) ? arb.arm_length : -arb.arm_length;
            // The bar lies low, just above the arms, where it passes under the shafts and clear of the dampers.
            // Its rate comes from the lever and the pickup alone, so the height does not change the handling.
            const float bar_y = PxMax(l.y, r.y) + arb.drop_length;
            const float bar_z = 0.5f * (l.z + r.z) - arm_z;

            PxVec3 left_inboard_world = hardpoint_world(chassis_pose, PxVec3(-arb.bearing_offset, bar_y, bar_z));
            PxVec3 right_inboard_world = hardpoint_world(chassis_pose, PxVec3(arb.bearing_offset, bar_y, bar_z));
            PxVec3 left_arm_world = hardpoint_world(
                chassis_pose, PxVec3(l.x, bar_y, bar_z + arm_z));
            PxVec3 right_arm_world = hardpoint_world(
                chassis_pose, PxVec3(r.x, bar_y, bar_z + arm_z));
            PxVec3 center_world = hardpoint_world(chassis_pose, PxVec3(0.0f, bar_y, bar_z));

            auto make_half = [&](const PxVec3& inboard_world, const PxVec3& arm_world, float mass) -> PxRigidDynamic*
            {
                // A rigid L-shaped half, with both segments contributing to inertia.
                const PxVec3 lever = chassis_pose.q.rotate(PxVec3(0, 0, arm_z));
                const PxVec3 elbow = arm_world - lever;
                constexpr float radius = 0.016f;
                PxRigidDynamic* half = create_segment_actor(inboard_world, elbow, radius, mass);
                if (!half)
                {
                    return nullptr;
                }
                PxShape* arm = multibody.physics->createShape(PxCapsuleGeometry(radius, arb.arm_length * 0.5f - radius), *material, true);
                if (!arm) return nullptr;
                configure_mechanism_shape(arm);
                const PxTransform pose(arm_world - lever * 0.5f, chassis_pose.q * PxQuat(PxHalfPi, PxVec3(0, 1, 0)));
                arm->setLocalPose(half->getGlobalPose().transformInv(pose));
                const bool attached = half->attachShape(*arm);
                arm->release();
                if (!attached || !PxRigidBodyExt::setMassAndUpdateInertia(*half, mass)) return nullptr;

                // revolute about chassis lateral so each half follows wheel travel
                PxQuat bar_rotation = chassis_pose.q;
                PxTransform body_frame(
                    body->getGlobalPose().transformInv(inboard_world),
                    (body->getGlobalPose().q.getConjugate() * bar_rotation).getNormalized());
                PxTransform half_frame(
                    half->getGlobalPose().transformInv(inboard_world),
                    (half->getGlobalPose().q.getConjugate() * bar_rotation).getNormalized());
                PxRevoluteJoint* bearing = PxRevoluteJointCreate(
                    *multibody.physics,
                    body,
                    body_frame,
                    half,
                    half_frame);
                if (!bearing)
                {
                    return nullptr;
                }
                bearing->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
                register_multibody_joint(bearing);
                return half;
            };

            float half_mass = PxMax(spec.arb_mass * 0.45f, 0.5f);
            float drop_mass = PxMax(spec.arb_mass * 0.05f, 0.2f);
            arb.left_half = make_half(left_inboard_world, left_arm_world, half_mass);
            arb.right_half = make_half(right_inboard_world, right_arm_world, half_mass);
            if (!arb.left_half || !arb.right_half)
            {
                return false;
            }

            PxQuat bar_rotation = chassis_pose.q;
            PxTransform left_torsion_frame(
                arb.left_half->getGlobalPose().transformInv(center_world),
                (arb.left_half->getGlobalPose().q.getConjugate() * bar_rotation).getNormalized());
            PxTransform right_torsion_frame(
                arb.right_half->getGlobalPose().transformInv(center_world),
                (arb.right_half->getGlobalPose().q.getConjugate() * bar_rotation).getNormalized());
            arb.torsion_joint = PxD6JointCreate(
                *multibody.physics,
                arb.left_half,
                left_torsion_frame,
                arb.right_half,
                right_torsion_frame);
            if (!arb.torsion_joint)
            {
                return false;
            }
            // The bearings already locate both halves. Couple only their relative twist.
            for (auto axis : {PxD6Axis::eX, PxD6Axis::eY, PxD6Axis::eZ, PxD6Axis::eTWIST, PxD6Axis::eSWING1, PxD6Axis::eSWING2})
                arb.torsion_joint->setMotion(axis, PxD6Motion::eFREE);
            arb.torsion_joint->setConstraintFlag(PxConstraintFlag::eDRIVE_LIMITS_ARE_FORCES, true);
            register_multibody_joint(arb.torsion_joint);

            arb.left_drop = create_link(left_arm_world, left_bottom, drop_mass, arb.left_half);
            arb.right_drop = create_link(right_arm_world, right_bottom, drop_mass, arb.right_half);
            if (!arb.left_drop || !arb.right_drop)
            {
                return false;
            }
            // The lower member is actor zero for joint force reporting.
            arb.left_lower = create_spherical_joint(left_leg.actor, arb.left_drop, left_bottom);
            arb.right_lower = create_spherical_joint(right_leg.actor, arb.right_drop, right_bottom);
            return arb.left_lower && arb.right_lower;
    }


    bool Simulation::create_anti_roll_bars()
    {
            return create_anti_roll_bar(multibody.front_arb, front_left, front_right, spec.front_arb_stiffness)
                && create_anti_roll_bar(multibody.rear_arb, rear_left, rear_right, spec.rear_arb_stiffness);
    }


    float Simulation::gearbox_output_z(float front_z, float rear_z) const
    {
            const bool drives_front = spec.drivetrain_type == 1 || spec.drivetrain_type == 2;
            const bool drives_rear = spec.drivetrain_type == 0 || spec.drivetrain_type == 2;
            const auto& packaging = spec.packaging;
            const bool transverse = packaging.authored && fabsf(packaging.gearbox.axis[0]) > 0.5f;
            const float gearbox_center = packaging.gearbox.position[2];
            // a gearbox well ahead of the rear axle reaches it through a propshaft
            if (packaging.authored && !transverse && !drives_front && gearbox_center - rear_z > 0.5f)
            {
                return gearbox_center + packaging.gearbox.axis[2] * packaging.gearbox.size[2] * 0.5f;
            }
            // a transverse power unit holds the differential of its own axle, also when it drives the other one too
            float output = spec.center_of_mass_z;
            if (drives_front && (!drives_rear || (transverse && gearbox_center > 0.0f)))
            {
                output = front_z;
            }
            else if (!drives_front)
            {
                output = rear_z;
            }
            // clear of the casing it belongs to
            for (const float axle : { front_z, rear_z })
            {
                if (fabsf(output - axle) < 0.08f)
                {
                    return axle + (axle >= 0.0f ? -1.0f : 1.0f) * transaxle_output_offset;
                }
            }
            return output;
    }


    bool Simulation::create_driveline_shafts()
    {
            driveline_assembly& driveline = multibody.driveline;
            PxTransform chassis_pose = body->getGlobalPose();
            bool drives_front = spec.drivetrain_type == 1 || spec.drivetrain_type == 2;
            bool drives_rear = spec.drivetrain_type == 0 || spec.drivetrain_type == 2;
            // hub height, shafts hang under the floor beside the axles
            float axle_y = (wheel_offsets[front_left].y + wheel_offsets[rear_left].y) * 0.5f;
            float front_z = (wheel_offsets[front_left].z + wheel_offsets[front_right].z) * 0.5f;
            float rear_z = (wheel_offsets[rear_left].z + wheel_offsets[rear_right].z) * 0.5f;
            const float gearbox_z = gearbox_output_z(front_z, rear_z);
            float gearbox_y = axle_y;

            auto add_axle = [&](bool front) -> bool
            {
                int left = front ? front_left : rear_left;
                int right = front ? front_right : rear_right;
                float axle_z = (wheel_offsets[left].z + wheel_offsets[right].z) * 0.5f;
                PxVec3 diff_local(0.0f, axle_y, axle_z);
                PxVec3 diff_world = hardpoint_world(chassis_pose, diff_local);
                if (driveline.differential_count >= 2)
                {
                    return false;
                }
                PxRigidDynamic* differential = create_mechanism_actor(
                    PxTransform(diff_world, chassis_pose.q),
                    PxSphereGeometry(0.08f),
                    PxMax(spec.differential_mass, 1.0f));
                if (!differential)
                {
                    return false;
                }
                PxD6Joint* mount = PxD6JointCreate(
                    *multibody.physics,
                    body,
                    local_anchor(body, diff_world),
                    differential,
                    PxTransform(PxIdentity));
                if (!mount)
                {
                    return false;
                }
                mount->setMotion(PxD6Axis::eX, PxD6Motion::eLOCKED);
                mount->setMotion(PxD6Axis::eY, PxD6Motion::eLOCKED);
                mount->setMotion(PxD6Axis::eZ, PxD6Motion::eLOCKED);
                mount->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLOCKED);
                mount->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLOCKED);
                mount->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLOCKED);
                register_multibody_joint(mount);
                driveline.differential[driveline.differential_count++] = differential;

                for (int wheel_index : { left, right })
                {
                    suspension_corner& corner = multibody.corners[wheel_index];
                    if (!corner.wheel_body)
                    {
                        return false;
                    }
                    // plunging cv shaft, dynamic, length free so suspension can travel
                    const float side = wheel_offsets[wheel_index].x < 0.0f ? -1.0f : 1.0f;
                    const PxTransform wheel_pose = corner.wheel_body->getGlobalPose();
                    const PxVec3 axle = wheel_pose.q.rotate(PxVec3(side, 0.0f, 0.0f));
                    const PxVec3 inner_pivot = diff_world + chassis_pose.q.rotate(PxVec3(side * halfshaft_inner_pivot, 0.0f, 0.0f));
                    const PxVec3 outer_pivot = wheel_pose.p - axle * halfshaft_outer_pivot;
                    PxVec3 delta = outer_pivot - inner_pivot;
                    float length = delta.magnitude();
                    if (length < 0.08f)
                    {
                        return false;
                    }
                    PxVec3 direction = delta / length;
                    PxVec3 cross = PxVec3(1.0f, 0.0f, 0.0f).cross(direction);
                    float dot = PxVec3(1.0f, 0.0f, 0.0f).dot(direction);
                    PxQuat shaft_rotation = dot < -0.9999f
                        ? PxQuat(PxPi, PxVec3(0.0f, 1.0f, 0.0f))
                        : PxQuat(cross.x, cross.y, cross.z, 1.0f + dot).getNormalized();

                    float shaft_mass = PxMax(spec.halfshaft_mass, 0.5f);
                    float inner_length = length * 0.55f;
                    float outer_length = length * 0.55f;
                    PxRigidDynamic* inner = create_segment_actor(
                        inner_pivot,
                        inner_pivot + direction * inner_length,
                        0.018f,
                        shaft_mass * 0.5f);
                    PxRigidDynamic* outer = create_segment_actor(
                        outer_pivot - direction * outer_length,
                        outer_pivot,
                        0.018f,
                        shaft_mass * 0.5f);
                    if (!inner || !outer)
                    {
                        return false;
                    }
                    // The shaft turns with the wheel. The default limit of 100 rad/s would brake it from 110 km/h.
                    for (PxRigidDynamic* half : { inner, outer })
                    {
                        half->setMaxAngularVelocity(500.0f);
                        half->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_GYROSCOPIC_FORCES, true);
                    }
                    if (!create_spherical_joint(differential, inner, inner_pivot))
                    {
                        return false;
                    }
                    // Constant velocity joint: free to bend, locked in twist, so wheel and shaft share one rotation.
                    const PxQuat hub_rotation = (PxShortestRotation(direction, axle) * shaft_rotation).getNormalized();
                    PxD6Joint* constant_velocity = PxD6JointCreate(
                        *multibody.physics,
                        outer,
                        PxTransform(outer->getGlobalPose().transformInv(outer_pivot), (outer->getGlobalPose().q.getConjugate() * shaft_rotation).getNormalized()),
                        corner.wheel_body,
                        PxTransform(wheel_pose.transformInv(outer_pivot), (wheel_pose.q.getConjugate() * hub_rotation).getNormalized()));
                    if (!constant_velocity)
                    {
                        return false;
                    }
                    constant_velocity->setMotion(PxD6Axis::eSWING1, PxD6Motion::eFREE);
                    constant_velocity->setMotion(PxD6Axis::eSWING2, PxD6Motion::eFREE);
                    constant_velocity->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
                    register_multibody_joint(constant_velocity);

                    PxVec3 joint_world = inner_pivot + direction * (length * 0.5f);
                    PxTransform inner_frame(
                        inner->getGlobalPose().transformInv(joint_world),
                        (inner->getGlobalPose().q.getConjugate() * shaft_rotation).getNormalized());
                    PxTransform outer_frame(
                        outer->getGlobalPose().transformInv(joint_world),
                        (outer->getGlobalPose().q.getConjugate() * shaft_rotation).getNormalized());
                    PxD6Joint* plunge = PxD6JointCreate(
                        *multibody.physics,
                        inner,
                        inner_frame,
                        outer,
                        outer_frame);
                    if (!plunge)
                    {
                        return false;
                    }
                    float plunge_travel = cfg.suspension_travel + 0.15f;
                    plunge->setMotion(PxD6Axis::eX, PxD6Motion::eLIMITED);
                    plunge->setMotion(PxD6Axis::eY, PxD6Motion::eLOCKED);
                    plunge->setMotion(PxD6Axis::eZ, PxD6Motion::eLOCKED);
                    // splined, the inner half turns with the outer one
                    plunge->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLOCKED);
                    plunge->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLOCKED);
                    plunge->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLOCKED);
                    plunge->setLinearLimit(
                        PxD6Axis::eX,
                        PxJointLinearLimitPair(
                            multibody.physics->getTolerancesScale(),
                            -plunge_travel,
                            plunge_travel));
                    plunge->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
                    register_multibody_joint(plunge);
                    driveline.inner_halfshaft[wheel_index] = inner;
                    driveline.halfshaft[wheel_index] = outer;
                }

                PxVec3 gearbox_world = hardpoint_world(chassis_pose, PxVec3(0.0f, gearbox_y, gearbox_z));
                // skip the short transaxle flange gap, only span real longitudinal runs
                if ((diff_world - gearbox_world).magnitude() > 0.25f && driveline.propshaft_count < 2)
                {
                    PxRigidDynamic* prop = create_link(
                        gearbox_world,
                        diff_world,
                        PxMax(spec.driveshaft_mass, 0.5f));
                    if (!prop)
                    {
                        return false;
                    }
                    if (!create_spherical_joint(prop, differential, diff_world))
                    {
                        return false;
                    }
                    prop->setMaxAngularVelocity(1000.0f);
                    prop->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_GYROSCOPIC_FORCES, true);
                    driveline.propshaft_wheel[driveline.propshaft_count] = left;
                    driveline.propshaft[driveline.propshaft_count++] = prop;
                }
                return true;
            };

            if (drives_front && !add_axle(true))
            {
                return false;
            }
            if (drives_rear && !add_axle(false))
            {
                return false;
            }
            return true;
    }


    bool Simulation::create_driveline()
    {
            driveline_assembly& driveline = multibody.driveline;
            if (!create_driveline_shafts())
            {
                return false;
            }

            PxTransform chassis_pose = body->getGlobalPose();
            // joint twist is about x, so rotate frames so x runs down the propshaft (chassis z)
            PxQuat shaft_rotation = (chassis_pose.q * PxQuat(PxPi * 0.5f, PxVec3(0.0f, 1.0f, 0.0f))).getNormalized();
            bool drives_rear = spec.drivetrain_type == 0 || spec.drivetrain_type == 2;
            bool drives_front = spec.drivetrain_type == 1 || spec.drivetrain_type == 2;
            float axle_y = (wheel_offsets[front_left].y + wheel_offsets[rear_left].y) * 0.5f;
            float front_z = (wheel_offsets[front_left].z + wheel_offsets[front_right].z) * 0.5f;
            float rear_z = (wheel_offsets[rear_left].z + wheel_offsets[rear_right].z) * 0.5f;
            const float gearbox_z = gearbox_output_z(front_z, rear_z);
            float axle_z = drives_rear ? rear_z : front_z;
            // the input is the pinion flange on the side of the gearbox
            axle_z += (gearbox_z >= axle_z ? 1.0f : -1.0f) * pinion_flange_offset;
            PxVec3 gearbox_local(0.0f, axle_y, gearbox_z);
            PxVec3 axle_local(0.0f, axle_y, axle_z);
            PxVec3 gearbox_world = hardpoint_world(chassis_pose, gearbox_local);
            PxVec3 axle_world = hardpoint_world(chassis_pose, axle_local);

            driveline.gearbox_output = create_mechanism_actor(
                PxTransform(gearbox_world, shaft_rotation),
                PxCapsuleGeometry(0.06f, 0.04f),
                2.0f);
            driveline.axle_input = create_mechanism_actor(
                PxTransform(axle_world, shaft_rotation),
                PxCapsuleGeometry(0.05f, 0.03f),
                2.0f);
            if (!driveline.gearbox_output || !driveline.axle_input)
            {
                return false;
            }

            float driveline_inertia = PxMax(spec.driveline_inertia, 0.001f);
            // Principal moments must satisfy Ix <= Iy + Iz. A ring is the
            // minimum transverse inertia consistent with the assigned spin inertia.
            driveline.gearbox_output->setMassSpaceInertiaTensor(PxVec3(driveline_inertia, driveline_inertia * 0.5f, driveline_inertia * 0.5f));
            driveline.axle_input->setMassSpaceInertiaTensor(PxVec3(0.02f, 0.01f, 0.01f));
            driveline.gearbox_output->setMaxAngularVelocity(1000.0f);
            driveline.axle_input->setMaxAngularVelocity(1000.0f);

            auto make_bearing = [&](PxRigidDynamic* shaft, const PxVec3& world_pos) -> bool
            {
                PxTransform world_frame(world_pos, shaft_rotation);
                PxTransform body_frame(
                    body->getGlobalPose().transformInv(world_pos),
                    (body->getGlobalPose().q.getConjugate() * shaft_rotation).getNormalized());
                PxTransform shaft_frame(
                    shaft->getGlobalPose().transformInv(world_pos),
                    (shaft->getGlobalPose().q.getConjugate() * shaft_rotation).getNormalized());
                PxFixedJoint* bearing = PxFixedJointCreate(
                    *multibody.physics,
                    body,
                    body_frame,
                    shaft,
                    shaft_frame);
                if (!bearing)
                {
                    return false;
                }
                bearing->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
                register_multibody_joint(bearing);
                return true;
            };

            // the output is a housing, the pinion flange turns with its shaft
            PxRevoluteJoint* flange_bearing = PxRevoluteJointCreate(
                *multibody.physics,
                body,
                PxTransform(chassis_pose.transformInv(axle_world), (chassis_pose.q.getConjugate() * shaft_rotation).getNormalized()),
                driveline.axle_input,
                PxTransform(PxIdentity));
            if (!make_bearing(driveline.gearbox_output, gearbox_world) || !flange_bearing)
            {
                return false;
            }
            flange_bearing->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
            register_multibody_joint(flange_bearing);
            driveline.axle_input_wheel = drives_rear ? rear_left : front_left;

            PxTransform gearbox_joint_frame(
                driveline.gearbox_output->getGlobalPose().transformInv(gearbox_world),
                (driveline.gearbox_output->getGlobalPose().q.getConjugate() * shaft_rotation).getNormalized());
            PxTransform axle_joint_frame(
                driveline.axle_input->getGlobalPose().transformInv(axle_world),
                (driveline.axle_input->getGlobalPose().q.getConjugate() * shaft_rotation).getNormalized());
            driveline.torsion_joint = PxD6JointCreate(
                *multibody.physics,
                driveline.gearbox_output,
                gearbox_joint_frame,
                driveline.axle_input,
                axle_joint_frame);
            if (!driveline.torsion_joint)
            {
                return false;
            }
            // bearings hold position, twist drive is the physical driveshaft spring
            driveline.torsion_joint->setMotion(PxD6Axis::eX, PxD6Motion::eFREE);
            driveline.torsion_joint->setMotion(PxD6Axis::eY, PxD6Motion::eFREE);
            driveline.torsion_joint->setMotion(PxD6Axis::eZ, PxD6Motion::eFREE);
            driveline.torsion_joint->setMotion(PxD6Axis::eTWIST, PxD6Motion::eFREE);
            driveline.torsion_joint->setMotion(PxD6Axis::eSWING1, PxD6Motion::eFREE);
            driveline.torsion_joint->setMotion(PxD6Axis::eSWING2, PxD6Motion::eFREE);
            // flanges carry inertia, twist compliance stays in the powertrain step
            driveline.torsion_joint->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
            register_multibody_joint(driveline.torsion_joint);
            driveline.initialized = true;
            return true;
    }


    bool Simulation::has_physical_driveline() const
    {
            return multibody.driveline.initialized
                && multibody.driveline.torsion_joint
                && multibody.driveline.gearbox_output
                && multibody.driveline.axle_input;
    }


    float Simulation::read_driveline_twist() const
    {
            if (!has_physical_driveline())
            {
                return driveshaft_twist;
            }
            PxQuat relative = multibody.driveline.torsion_joint->getRelativeTransform().q;
            // twist about joint x, small angle extract
            float twist = 2.0f * atanf(relative.x / PxMax(relative.w, 1e-6f));
            if (!std::isfinite(twist))
            {
                return 0.0f;
            }
            return twist;
    }


    float Simulation::read_driveline_gearbox_speed() const
    {
            if (!has_physical_driveline() || !body)
            {
                return gearbox_input_angular_velocity;
            }
            PxVec3 axis = multibody.driveline.gearbox_output->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f));
            // spin is relative to the chassis, the writers set chassis angular velocity plus axis spin
            // so reading the absolute value back fed the chassis roll rate into the gearbox every substep
            PxVec3 spin = multibody.driveline.gearbox_output->getAngularVelocity() - body->getAngularVelocity();
            return spin.dot(axis);
    }


    void Simulation::sync_driveline_axle_speed(float axle_speed)
    {
            if (!has_physical_driveline())
            {
                return;
            }
            PxVec3 axis = multibody.driveline.axle_input->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f));
            PxVec3 chassis_angular = body->getAngularVelocity();
            multibody.driveline.axle_input->setAngularVelocity(chassis_angular + axis * axle_speed);
    }


    float Simulation::pinion_speed(int left)
    {
            const float speed = 0.5f * (wheels[left].angular_velocity + wheels[left + 1].angular_velocity) * spec.pinion_ratio(current_gear);
            return std::isfinite(speed) ? speed : 0.0f;
    }


    void Simulation::turn_propshafts()
    {
            // The final drive is part of the powertrain step and not a joint, so the shaft is given the speed of its
            // pinion. Only the spin about its own axis is set. Its bearings and the chassis feel nothing of it.
            const PxVec3 forward = body->getGlobalPose().q.rotate(PxVec3(0.0f, 0.0f, 1.0f));
            const driveline_assembly& driveline = multibody.driveline;
            for (int i = 0; i <= driveline.propshaft_count; i++)
            {
                const bool flange = i == driveline.propshaft_count;
                PxRigidDynamic* prop = flange ? driveline.axle_input : driveline.propshaft[i];
                if (!prop || !can_apply_force(prop))
                {
                    continue;
                }
                PxVec3 axis = prop->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f));
                axis *= axis.dot(forward) < 0.0f ? -1.0f : 1.0f;
                const float spin = (prop->getAngularVelocity() - body->getAngularVelocity()).dot(axis);
                prop->setAngularVelocity(prop->getAngularVelocity() + axis * (pinion_speed(flange ? driveline.axle_input_wheel : driveline.propshaft_wheel[i]) - spin));
            }
    }


    void Simulation::turn_shaft_poses(float dt)
    {
            // On the stand the bodies are not simulated. Turn the shafts with the wheels, or their
            // locked joints would unwind the difference when the car is driven again.
            auto turn = [](PxRigidDynamic* actor, float angle)
            {
                if (actor)
                {
                    PxTransform pose = actor->getGlobalPose();
                    pose.q = (pose.q * PxQuat(angle, PxVec3(1.0f, 0.0f, 0.0f))).getNormalized();
                    actor->setGlobalPose(pose);
                }
            };
            driveline_assembly& driveline = multibody.driveline;
            for (int i = 0; i < wheel_count; i++)
            {
                // both halves have x pointing outward, the wheels have it to the right
                const float angle = wheels[i].angular_velocity * dt * (wheel_offsets[i].x < 0.0f ? -1.0f : 1.0f);
                turn(driveline.inner_halfshaft[i], angle);
                turn(driveline.halfshaft[i], angle);
            }
            const PxVec3 forward = body->getGlobalPose().q.rotate(PxVec3(0.0f, 0.0f, 1.0f));
            for (int i = 0; i <= driveline.propshaft_count; i++)
            {
                const bool flange = i == driveline.propshaft_count;
                if (PxRigidDynamic* prop = flange ? driveline.axle_input : driveline.propshaft[i])
                {
                    const float way = prop->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f)).dot(forward) < 0.0f ? -1.0f : 1.0f;
                    turn(prop, pinion_speed(flange ? driveline.axle_input_wheel : driveline.propshaft_wheel[i]) * dt * way);
                }
            }
    }


    void Simulation::set_driveline_torsion_enabled(bool enabled)
    {
            if (!has_physical_driveline() || enabled)
            {
                return;
            }
            // open clutch or neutral, align flanges so stored twist cannot shove the axle
            multibody.driveline.gearbox_output->setGlobalPose(
                PxTransform(
                    multibody.driveline.gearbox_output->getGlobalPose().p,
                    multibody.driveline.axle_input->getGlobalPose().q));
            driveshaft_twist = 0.0f;
    }


    void Simulation::destroy_multibody()
    {
            for (int i = multibody.joint_count - 1; i >= 0; i--)
            {
                if (multibody.joints[i])
                {
                    multibody.joints[i]->release();
                }
            }
            for (int i = multibody.actor_count - 1; i >= 0; i--)
            {
                if (multibody.actors[i])
                {
                    multibody.actors[i]->release();
                }
            }
            multibody = multibody_state();
    }


    bool Simulation::create_multibody(PxPhysics* physics, PxScene* scene, bool destroy_existing )
    {
            if (!body || !physics || !scene || !material)
            {
                return false;
            }

            if (destroy_existing)
            {
                destroy_multibody();
            }
            multibody.physics = physics;
            multibody.scene = scene;
            body->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, !mechanism_simulation_enabled);
            body->setSolverIterationCounts(mechanism_simulation_enabled ? suspension_position_iterations : 4,
                                           mechanism_simulation_enabled ? suspension_velocity_iterations : 1);

            for (int i = 0; i < wheel_count; i++)
            {
                const suspension_geometry& geometry = is_front(i) ? spec.front_geometry : spec.rear_geometry;
                if (!create_suspension_corner(i, geometry))
                {
                    SP_LOG_WARNING("suspension corner %d could not be built, wheel offset (%.3f, %.3f, %.3f)", i, wheel_offsets[i].x, wheel_offsets[i].y, wheel_offsets[i].z);
                    destroy_multibody();
                    return false;
                }
            }
            if (spec.diff_type == 1 || spec.rear_spool)
            {
                const bool lock_front = spec.diff_type == 1 && spec.drivetrain_type != 0;
                const bool lock_rear = spec.drivetrain_type != 1;
                if ((lock_front && !create_locked_differential(front_left, front_right)) || (lock_rear && !create_locked_differential(rear_left, rear_right)))
                {
                    destroy_multibody();
                    return false;
                }
            }
            if (!create_steering_rack())
            {
                SP_LOG_WARNING("steering rack could not be built");
                destroy_multibody();
                return false;
            }
            if (!create_anti_roll_bars())
            {
                SP_LOG_WARNING("anti roll bars could not be built");
                destroy_multibody();
                return false;
            }
            if (!create_driveline())
            {
                SP_LOG_WARNING("driveline could not be built");
                destroy_multibody();
                return false;
            }
            if (!create_engine_mounts())
            {
                SP_LOG_WARNING("engine mounts could not be built");
                destroy_multibody();
                return false;
            }

            update_assembled_center_of_mass();
            multibody.initialized = true;
            set_mechanism_simulation_enabled(mechanism_simulation_enabled);
            return true;
    }


    void Simulation::shift_origin(const PxVec3& shift)
    {
        scene_origin += shift;
        previous_position -= shift;
        assembly_anchor.p -= shift;
        aero_debug.position -= shift;
        aero_debug.front_aero_pos -= shift;
        aero_debug.rear_aero_pos -= shift;
        for (auto& position : aero_debug.side_pos) position -= shift;
        for (int i = 0; i < wheel_count; ++i)
        {
            auto& w = wheels[i];
            w.contact_point -= shift;
            w.hub_position -= shift;
            w.force_debug.tire_point -= shift;
            w.force_debug.rolling_point -= shift;
            for (auto& row : w.contacts) row.point -= shift;
            debug_suspension_top[i] -= shift;
            debug_suspension_bottom[i] -= shift;
            debug_sweep[i].origin -= shift;
            debug_sweep[i].hit_point -= shift;
            for (int row = 0; row < debug_sweep[i].row_count; ++row) debug_sweep[i].row_point[row] -= shift;
        }
    }

    bool Simulation::rebuild_multibody(bool preserve_motion )
    {
            PxPhysics* physics = multibody.physics;
            PxScene* scene = multibody.scene;
            multibody_motion_state motion = preserve_motion ? capture_multibody_motion() : multibody_motion_state();
            bool was_sleeping = preserve_motion && vehicle_sleeping;
            if (!physics || !scene)
            {
                return false;
            }
            multibody_state previous = multibody;
            multibody = multibody_state();
            if (!create_multibody(physics, scene, false))
            {
                multibody = previous;
                return false;
            }
            multibody_state replacement = multibody;
            multibody = previous;
            destroy_multibody();
            multibody = replacement;
            restore_multibody_motion(motion);
            previous_axle_dt = 0;
            if (was_sleeping && simulation_enabled && mechanism_simulation_enabled)
            {
                sleep_vehicle_assembly();
            }
            return true;
    }


    PxVec3 Simulation::actor_point_velocity(const PxRigidBody* actor, const PxVec3& world_point)
    {
            // PhysX linear velocity belongs to the mass frame, which need not
            // coincide with the actor origin (especially on the chassis).
            PxVec3 center = actor->getGlobalPose().transform(actor->getCMassLocalPose().p);
            return actor->getLinearVelocity() + actor->getAngularVelocity().cross(world_point - center);
    }


    PxVec3 Simulation::ground_point_velocity(const wheel& wheel_state)
    {
            PxVec3 velocity(0); float load = 0;
            for (int i = 0; i < wheel_state.row_count; ++i)
            {
                const auto& row = wheel_state.contacts[i];
                if (row.load <= 0) continue;
                if (const auto* ground = row.actor ? row.actor->is<PxRigidDynamic>() : nullptr)
                    velocity += actor_point_velocity(ground, row.point) * row.load;
                load += row.load;
            }
            return load > 0 ? velocity / load : PxVec3(0);

    }


    PxVec3 Simulation::tire_road_velocity(int i, PxVec3* force_point)
    {
        // Weight velocity by the same shares used to distribute tangential
        // force. On mixed moving surfaces this preserves the contact work.
        const wheel& w = wheels[i];
        PxVec3 point(0), ground_velocity(0);
        float total = 0;
        for (int r = 0; r < w.row_count; ++r)
        {
            const auto& row = w.contacts[r];
            const float weight = row.load * row.friction_scale;
            if (weight <= 0) continue;
            point += row.point * weight;
            if (const auto* ground = row.actor ? row.actor->is<PxRigidDynamic>() : nullptr)
                ground_velocity += actor_point_velocity(ground, row.point) * weight;
            total += weight;
        }
        point = total > 0 ? point / total : w.contact_point;
        ground_velocity = total > 0 ? ground_velocity / total : ground_point_velocity(w);
        if (force_point) *force_point = point;
        const auto* actor = multibody.corners[i].wheel_body;
        if (!actor) return actor_point_velocity(body, point) - ground_velocity;
        const auto pose = actor->getGlobalPose();
        const PxVec3 axis = pose.q.rotate(PxVec3(1, 0, 0));
        const PxVec3 arm = point - pose.transform(actor->getCMassLocalPose().p);
        // The revolute bearing leaves the spin axis free but constrains both
        // tilt rates to the upright. Reading tilt from the fast spinning body
        // leaks a step of axle precession into the measured contact velocity.
        const auto* upright = multibody.corners[i].upright;
        const PxVec3 angular = upright ? upright->getAngularVelocity() : actor->getAngularVelocity();
        return tire_carrier_velocity(actor->getLinearVelocity(), angular, axis, arm) - ground_velocity;
    }


    void Simulation::refresh_wheel_actor_state()
    {
            PxVec3 fallback_axis = body ? body->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f)) : PxVec3(1.0f, 0.0f, 0.0f);
            for (int i = 0; i < wheel_count; i++)
            {
                PxRigidDynamic* wheel_actor = multibody.corners[i].wheel_body;
                PxVec3 wheel_axis = wheel_actor ? wheel_actor->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f)) : fallback_axis;
                wheels[i].angular_velocity = wheel_actor ? wheel_actor->getAngularVelocity().dot(wheel_axis) : 0.0f;
                wheels[i].hub_position = wheel_actor ? wheel_actor->getGlobalPose().p : PxVec3(0.0f);
                wheels[i].hub_linear_velocity = wheel_actor ? wheel_actor->getLinearVelocity() : PxVec3(0.0f);
                wheels[i].hub_angular_velocity = wheel_actor ? wheel_actor->getAngularVelocity() : PxVec3(0.0f);
            }
    }


    void Simulation::wake_vehicle_assembly()
    {
            if (body)
            {
                body->wakeUp();
            }
            for (int i = 0; i < multibody.actor_count; i++)
            {
                if (multibody.actors[i])
                {
                    multibody.actors[i]->wakeUp();
                }
            }
            vehicle_sleep_timer = 0.0f;
            vehicle_sleeping = false;
    }


    bool Simulation::vehicle_assembly_is_settled()
    {
            if (!body || body->getLinearVelocity().magnitudeSquared() > 0.0025f || body->getAngularVelocity().magnitudeSquared() > 0.0025f)
            {
                return false;
            }
            for (int i = 0; i < wheel_count; i++)
            {
                if (!wheels[i].grounded || fabsf(wheels[i].angular_velocity) > 0.1f)
                {
                    return false;
                }
            }
            for (int i = 0; i < multibody.actor_count; i++)
            {
                PxRigidDynamic* actor = multibody.actors[i];
                if (actor && (actor->getLinearVelocity().magnitudeSquared() > 0.01f || actor->getAngularVelocity().magnitudeSquared() > 0.0625f))
                {
                    return false;
                }
            }
            return true;
    }


    void Simulation::sleep_vehicle_assembly()
    {
            previous_axle_dt = 0;
            // hard zero first, puttosleep alone leaves residual crawl from contacts
            if (body)
            {
                body->setLinearVelocity(PxVec3(0.0f));
                body->setAngularVelocity(PxVec3(0.0f));
                body->clearForce(PxForceMode::eFORCE);
                body->clearTorque(PxForceMode::eFORCE);
                body->putToSleep();
            }
            for (int i = 0; i < multibody.actor_count; i++)
            {
                PxRigidDynamic* actor = multibody.actors[i];
                if (!actor || actor->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC))
                {
                    continue;
                }
                actor->setLinearVelocity(PxVec3(0.0f));
                actor->setAngularVelocity(PxVec3(0.0f));
                actor->clearForce(PxForceMode::eFORCE);
                actor->clearTorque(PxForceMode::eFORCE);
                actor->putToSleep();
            }
            for (int i = 0; i < wheel_count; i++)
            {
                wheels[i].angular_velocity = 0.0f;
                wheels[i].net_torque = 0.0f;
                wheels[i].drive_torque = 0.0f;
                wheels[i].brake_torque = 0.0f;
                wheels[i].force_debug = wheel_force_debug();
                wheels[i].turn_moment = wheels[i].brush_moment = wheels[i].trail_direction = 0.0f;
            }
            driveshaft_twist = 0.0f;
            center_slip_rad_s = center_transfer_nm = 0;
            axle_drive_torque = 0.0f;
            prev_velocity = PxVec3(0.0f);
            longitudinal_accel = 0.0f;
            lateral_accel = 0.0f;
            vehicle_sleep_timer = 0.0f;
            rack_filtered = rack_reaction = 0.0f;
            sleep_wind_velocity = wind_velocity;
            vehicle_sleeping = true;
            sleep_probe_step = 0;
            sleep_support_static = false;
    }


    float Simulation::compute_damper_force(float velocity, float base_damping)
    {
            // negative velocity is bump and the knee blends low and high speed damping
            bool bump = velocity < 0.0f;
            float low_speed_ratio = bump ? spec.damping_bump_ratio : spec.damping_rebound_ratio;
            float high_speed_ratio = bump ? spec.damping_bump_high_speed_ratio : spec.damping_rebound_high_speed_ratio;
            float low_speed_damping = base_damping * low_speed_ratio;
            float high_speed_damping = base_damping * high_speed_ratio;
            float speed = fabsf(velocity);
            float knee_velocity = PxMax(spec.damper_knee_velocity, 0.01f);
            float force = high_speed_damping * speed + (low_speed_damping - high_speed_damping) * knee_velocity * (1.0f - expf(-speed / knee_velocity));
            return copysignf(force, velocity);
    }


    void Simulation::update_multibody(float delta_time)
    {
            if (!multibody.initialized || delta_time <= 0.0f)
            {
                return;
            }

            if (multibody.rack_joint)
            {
                // undo the drive mapping below on the measured travel, so the column reads in the same units as the input
                rack_displacement = multibody.rack_joint->getRelativeTransform().p.x;
                const float rack_curved = PxClamp(get_rack_fraction(), -1.15f, 1.15f);
                steering_rack = copysignf(powf(fabsf(rack_curved), 1.0f / PxMax(spec.steering_linearity, 0.1f)), rack_curved);

                // Sample the completed solve here. The render thread only
                // reads the cached force, never a running PhysX constraint.
                PxVec3 force, torque;
                multibody.rack_joint->getConstraint()->getForce(force, torque);
                const PxTransform frame = body->getGlobalPose() * multibody.rack_joint->getLocalPose(PxJointActorIndex::eACTOR0);
                rack_reaction = force.dot(frame.q.getBasisVector0());
                // Filter before downsampling to render-rate haptics.
                rack_filtered = lerp(rack_filtered, rack_reaction, exp_decay(PxTwoPi * 12.0f, delta_time));

                float curved_input = copysignf(powf(fabsf(PxClamp(input.steering, -1.0f, 1.0f)), spec.steering_linearity), input.steering);
                const float rack_target = multibody.rack_direction * curved_input * multibody.rack_travel;
                // Use the completed step for feedback and deflection. Let
                // the constraint solver engage the overload stop within the
                // next step, including crossings that reverse direction.
                const float previous = multibody.rack_joint->getDrivePosition().p.x;
                column_twist = multibody.rack_direction * (previous - rack_displacement) / multibody.column.pinion_radius;
                if (previous != rack_target)
                {
                    multibody.rack_joint->setLinearLimit(PxD6Axis::eX, multibody.column.limits(rack_target));
                    multibody.rack_joint->setDrivePosition(PxTransform(PxVec3(rack_target, 0.0f, 0.0f)));
                }
            }

            float axle_moment[2] = {}; // Nm about the car's long axis, from the shocks
            for (int i = 0; i < wheel_count; i++)
            {
                suspension_corner& corner = multibody.corners[i];
                // the frame twists between the axles and carries the shock mounts with it
                const float mount_angle = frame_twist.angle * (is_front(i) ? 0.5f : -0.5f);
                const float mount_rate = frame_twist.rate * (is_front(i) ? 0.5f : -0.5f);
                const PxVec3 mount_arm(-corner.chassis_shock_anchor.y, corner.chassis_shock_anchor.x, 0.0f);
                PxVec3 top = body->getGlobalPose().transform(corner.chassis_shock_anchor + mount_arm * mount_angle);
                PxVec3 bottom = corner.upright->getGlobalPose().transform(corner.upright_shock_anchor);
                PxVec3 delta = top - bottom;
                float length = PxMax(delta.magnitude(), 0.001f);
                PxVec3 direction = delta / length;
                PxVec3 top_velocity = actor_point_velocity(body, top) + body->getGlobalPose().q.rotate(mount_arm * mount_rate);
                PxVec3 bottom_velocity = actor_point_velocity(corner.upright, bottom);
                float relative_speed = PxClamp((top_velocity - bottom_velocity).dot(direction), -spec.max_damper_velocity, spec.max_damper_velocity);
                // Measure wheel travel at the hub in the moving chassis frame.
                // Pure body pitch or roll must not change the reported ratio.
                const PxVec3 hub = corner.upright->getGlobalPose().p;
                const PxVec3 hub_velocity = actor_point_velocity(corner.upright, hub) - actor_point_velocity(body, hub);
                const float wheel_vertical_speed = hub_velocity.dot(body->getGlobalPose().q.rotate(PxVec3(0, 1, 0)));
                if (fabsf(wheel_vertical_speed) > 0.1f)
                {
                    float target_motion_ratio = PxClamp(fabsf(relative_speed / wheel_vertical_speed), 0.25f, 2.0f);
                    wheels[i].motion_ratio = lerp(wheels[i].motion_ratio, target_motion_ratio, exp_decay(20.0f, delta_time));
                }
                // Keep overtravel for bump stops and packers. Clamping at nominal
                // travel made packer_threshold > 1 unreachable.
                float compression = PxMax(corner.shock_rest_length - length, 0.0f);
                // the spring works from its free length, but travel is used from ride height
                float travel_compression = corner.shock_design_length - length;
                const float axle_damping = relative_speed < 0.0f
                    ? (is_front(i) ? spec.front_bump_scale : spec.rear_bump_scale)
                    : (is_front(i) ? spec.front_rebound_scale : spec.rear_rebound_scale);
                float damper = compute_damper_force(relative_speed, corner.shock_damping) * axle_damping;
                float bump_extra = 0.0f;
                float packer_force = 0.0f;
                float shock_travel = cfg.suspension_travel * corner.design_motion_ratio;
                float bump_start = shock_travel * spec.bump_stop_threshold;
                if (travel_compression > bump_start)
                {
                    float bump_travel = PxMax(shock_travel - bump_start, 0.001f);
                    float bump_compression = travel_compression - bump_start;
                    float bump_progress = PxClamp(bump_compression / bump_travel, 0.0f, 1.0f);
                    bump_extra += bump_compression * spec.bump_stop_stiffness * corner.stop_scale * (1.0f + spec.bump_stop_progression * bump_progress * bump_progress);
                }
                float packer_start = shock_travel * spec.packer_threshold;
                if (travel_compression > packer_start)
                {
                    packer_force = (travel_compression - packer_start) * spec.packer_stiffness * corner.stop_scale;
                    bump_extra += packer_force;
                }

                const float chassis_stiffness = 0.88f + 0.12f * condition.chassis_quality;
                float force_magnitude = PxMax(corner.shock_stiffness * chassis_stiffness * compression, 0.0f) - damper + bump_extra;
                corner.forces.applied = true;
                corner.forces.elastic = PxMax(corner.shock_stiffness * chassis_stiffness * compression, 0.0f);
                corner.forces.damper = -damper;
                corner.forces.bump_stop = bump_extra - packer_force;
                corner.forces.packer = packer_force;
                corner.forces.unclamped = force_magnitude;
                force_magnitude = PxClamp(force_magnitude, -spec.max_susp_force, spec.max_susp_force);
                PxVec3 force = direction * force_magnitude;
                corner.forces.shock_on_chassis = force;
                PxRigidBodyExt::addForceAtPos(*body, force, top, PxForceMode::eFORCE);
                const PxVec3 local_force = body->getGlobalPose().q.rotateInv(force);
                axle_moment[is_front(i) ? 0 : 1] += corner.chassis_shock_anchor.x * local_force.y - corner.chassis_shock_anchor.y * local_force.x;
                PxRigidBodyExt::addForceAtPos(*corner.upright, -force, bottom, PxForceMode::eFORCE);

                corner.shock_velocity = (length - corner.shock_length) / delta_time;
                corner.shock_length = length;
                update_spring_shape(corner);
                wheels[i].shock_length = corner.shock_length;
                wheels[i].shock_rest_length = corner.shock_rest_length;
                wheels[i].shock_velocity = corner.shock_velocity;
                wheels[i].compression = PxClamp(travel_compression / PxMax(shock_travel, 0.01f), -1.0f, 1.5f);
                wheels[i].compression_velocity = -corner.shock_velocity / PxMax(shock_travel, 0.01f);
                spring_force[i] = force_magnitude;
            }

            // The bars push their own end of the car too. Wheel rate times the travel difference is the
            // force at each wheel, half a track away on either side.
            const auto bar_moment = [&](int left, int right, float rate, float track)
            {
                const auto rise = [&](int i) { return (multibody.corners[i].shock_design_length - multibody.corners[i].shock_length) / PxMax(multibody.corners[i].design_motion_ratio, 0.1f); };
                const float side = wheel_offsets[left].x < 0.0f ? -1.0f : 1.0f;
                return side * rate * (rise(left) - rise(right)) * track * 0.5f;
            };
            axle_moment[0] += bar_moment(front_left, front_right, spec.front_arb_stiffness, fabsf(wheel_offsets[front_left].x - wheel_offsets[front_right].x));
            axle_moment[1] += bar_moment(rear_left, rear_right, spec.rear_arb_stiffness, fabsf(wheel_offsets[rear_left].x - wheel_offsets[rear_right].x));
            frame_twist.advance(axle_moment[0], axle_moment[1], spec.chassis_torsional_stiffness, body->getMassSpaceInertiaTensor().z, delta_time);

            // At design height the link travels pickup_ratio times wheel travel.
            // Virtual work converts wheel rate to torsion rate via (arm / ratio)^2.
            auto tune_bar = [&](anti_roll_bar& bar, float rate)
            {
                if (!bar.torsion_joint) return;
                rate = PxMax(0.0f, rate * (0.8f + 0.2f * condition.chassis_quality));
                const float lever = bar.arm_length / bar.pickup_ratio;
                const float r2 = lever * lever;
                const float damping = 0.8f * sqrtf(rate * PxMax(cfg.mass * 0.05f, spec.arb_mass));
                const PxD6JointDrive current = bar.torsion_joint->getDrive(PxD6Drive::eTWIST);
                const float limit = spec.max_susp_force * lever;
                if (current.stiffness == rate * r2 && current.damping == damping * r2 && current.forceLimit == limit) return;
                PxD6JointDrive drive(rate * r2, damping * r2, limit, false);
                drive.flags |= PxD6JointDriveFlag::eOUTPUT_FORCE;
                bar.torsion_joint->setDrive(PxD6Drive::eTWIST, drive);
            };
            tune_bar(multibody.front_arb, spec.front_arb_stiffness);
            tune_bar(multibody.rear_arb, spec.rear_arb_stiffness);
    }


    static float get_surface_rolling_resistance(surface_type surface)
    {
        // Relative to the preset's asphalt Crr; compact dirt deforms under the tread.
        static constexpr float scale[] = { 1.0f, 1.0f, 1.0f, 3.0f, 4.0f, 1.0f, 2.5f };
        return (surface >= 0 && surface < surface_count) ? scale[surface] : 1.0f;
    }

    tire_probe_row Simulation::probe_tread_row(PxScene* scene, const PxVec3& row_center, const PxVec3& plane_down, const PxVec3& wheel_axis, const PxVec3& local_up, float row_radius, float ray_length, float max_penetration, float approach, int column_count, float arc, const PxQueryFilterData& filter, tire_probe_cache& cache)
    {
            constexpr float reuse_distance_sq = 0.001f * 0.001f; // 1 mm, and 1 mrad for the direction
            if (static_collision_revision != 0 && cache.revision == static_collision_revision &&
                (row_center - cache.center).magnitudeSquared() <= reuse_distance_sq && (plane_down - cache.direction).magnitudeSquared() <= reuse_distance_sq)
            {
                tire_probe_row held     = cache.row;
                const float held_height = cache.height + (row_center - cache.center).dot(held.normal);
                held.overlap            = planar_tread_contact(row_center, wheel_axis, held.normal, row_radius, held_height, held.point);
                held.penetration        = PxClamp(held.overlap, 0.0f, max_penetration);
                if (held.overlap > 0.0f && is_finite_vec(held.point))
                {
                    return held;
                }
            }
            cache.revision = 0;

            tire_probe_row row;
            float height_sum = 0.0f;
            float weight_sum = 0.0f;
            float best_weight = 0.0f;
            int hits = 0;
            float min_height = PX_MAX_F32, max_height = -PX_MAX_F32;
            PxVec3 normal_sum = PxVec3(0.0f);
            PxVec3 point_sum = PxVec3(0.0f);

            // Each concurrent sweep gets its own callback. Only the chassis
            // needs filtering because mechanism shapes have queries disabled.
            SelfFilterCallback chassis_filter;
            chassis_filter.ignore = body;
            for (int c = 0; c < column_count; c++)
            {
                float theta = column_count > 1 ? (static_cast<float>(c) / static_cast<float>(column_count - 1) - 0.5f) * 2.0f * arc : 0.0f;
                PxVec3 direction = PxQuat(theta, wheel_axis).rotate(plane_down);
                if (direction.normalize() < 1e-4f)
                {
                    continue;
                }

                PxSweepBuffer probe;
                const float envelope = 0.012f;
                if (!scene->sweep(PxSphereGeometry(envelope), PxTransform(row_center), direction, ray_length - envelope,
                    probe, PxHitFlag::eNORMAL | PxHitFlag::ePOSITION, filter, &chassis_filter) || !probe.block.actor)
                {
                    continue;
                }
                if (!std::isfinite(probe.block.distance) || probe.block.distance < 0.0f)
                {
                    continue;
                }

                PxVec3 probe_normal = probe.block.normal;
                if (!is_finite_vec(probe_normal) || probe_normal.magnitudeSquared() < 1e-6f)
                {
                    continue;
                }
                probe_normal.normalize();
                // a wall or a ceiling cannot hold the car up
                if (probe_normal.dot(local_up) < 0.5f)
                {
                    continue;
                }

                PxVec3 probe_point = probe.block.position;
                if (!is_finite_vec(probe_point))
                {
                    continue;
                }
                // perpendicular distance to the surface the probe found, this is the number the tire
                // deflects against and it stays honest on a banked road where a vertical drop does not
                float height = (row_center - probe_point).dot(probe_normal);
                if (!std::isfinite(height))
                {
                    continue;
                }

                float weight = PxMax(cosf(theta), 0.05f);
                if (row.actor && row.actor != probe.block.actor)
                {
                    if (weight <= best_weight) continue;
                    hits = 0;
                    min_height = PX_MAX_F32;
                    max_height = -PX_MAX_F32;
                    height_sum = weight_sum = 0; normal_sum = point_sum = PxVec3(0);
                }
                ++hits;
                min_height = PxMin(min_height, height);
                max_height = PxMax(max_height, height);
                height_sum += height * weight;
                weight_sum += weight;
                normal_sum += probe_normal * weight;
                point_sum += probe_point * weight;
                if (weight > best_weight)
                {
                    best_weight = weight;
                    row.actor = probe.block.actor;
                    if (surface_resolver)
                    {
                        if (static_collision_revision == 0 || cache.surface_revision != static_collision_revision || cache.surface_actor != row.actor)
                        {
                            cache.surface          = surface_resolver(row.actor);
                            cache.surface_actor    = row.actor;
                            cache.surface_revision = static_collision_revision;
                        }
                        row.surface = cache.surface;
                        row.friction_scale = get_surface_friction(row.surface);
                        row.rolling_scale = get_surface_rolling_resistance(row.surface);
                    }
                    else if (const PxBaseMaterial* base_material = probe.block.shape->getMaterialFromInternalFaceIndex(probe.block.faceIndex))
                    {
                        if (const PxMaterial* ground_material = base_material->is<PxMaterial>())
                        {
                            row.friction_scale = PxClamp(ground_material->getDynamicFriction() / 0.7f, 0.0f, 2.0f);
                        }
                    }
                }
            }

            if (weight_sum < 1e-4f)
            {
                return tire_probe_row();
            }

            PxVec3 normal = normal_sum / weight_sum;
            const float coherence = normal.normalize();
            if (coherence < 1e-4f) return tire_probe_row();
            const float height = height_sum / weight_sum;
            PxVec3 point = point_sum / weight_sum;
            // Probe directions pitch with the chassis. Their average hit point
            // would apply a fictitious spin moment even on a perfectly flat road.
            // Retain measured offsets for edges, steps and partial footprints.
            const bool planar = hits == column_count && coherence > 0.99999f && max_height - min_height < 0.0001f;
            const float compression = planar ? planar_tread_contact(row_center, wheel_axis, normal, row_radius, height, point)
                                             : row_radius - height;
            const float penetration = PxClamp(compression, 0.0f, max_penetration);
            // Keep approaching rows for longer validation ticks. Only positive overlap carries load.
            if (!(compression > -PxMax(approach, 0.0f)) || compression == 0.0f) return tire_probe_row();
            if (!is_finite_vec(point))
            {
                return tire_probe_row();
            }

            row.hit = true;
            row.penetration = penetration;
            row.overlap = compression;
            row.normal = normal;
            row.point = point;
            if (planar && compression > 0.0f && static_collision_revision != 0 && row.actor->is<PxRigidStatic>())
            {
                cache.center    = row_center;
                cache.direction = plane_down;
                cache.height    = height;
                cache.row       = row;
                cache.revision  = static_collision_revision;
            }
            return row;
    }


    void Simulation::invalidate_precomputed_probes()
    {
        for (int i = 0; i < wheel_count; i++)
        {
            precomputed_probes[i].valid = false;
        }
    }

    void Simulation::precompute_suspension_probes(PxScene* scene, float dt, int wheel_index)
    {
        if (wheel_index >= wheel_count) return;
        const int first = wheel_index < 0 ? 0 : wheel_index;
        const int end = wheel_index < 0 ? wheel_count : wheel_index + 1;
        for (int i = first; i < end; ++i)
            precomputed_probes[i].valid = false;
        if (!body || !scene || !std::isfinite(dt) || dt <= 0.0f || dyno.mounted || vehicle_sleeping)
        {
            return;
        }

        PxTransform pose = body->getGlobalPose();
        if (!is_finite_vec(pose.p) || !std::isfinite(pose.q.x) || !std::isfinite(pose.q.y) || !std::isfinite(pose.q.z) || !std::isfinite(pose.q.w))
        {
            return;
        }

        PxVec3 local_down = pose.q.rotate(PxVec3(0, -1, 0));
        PxVec3 local_up   = -local_down;

        PxQueryFilterData filter;
        filter.flags = PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC | PxQueryFlag::ePREFILTER;

        const int row_count      = PxClamp(spec.tire_probe_rows, 1, max_tire_probe_rows);
        const int column_count   = PxClamp(spec.tire_probe_columns, 1, max_tire_probe_columns);
        const float arc          = PxClamp(spec.tire_probe_arc, 0.0f, 0.7f);
        const float rows_inverse = 1.0f / static_cast<float>(row_count);

        for (int i = first; i < end; ++i)
        {
            float wr_raw            = cfg.wheel_radius_for(i);
            float wheel_radius      = (std::isfinite(wr_raw) && wr_raw > 0.0f) ? PxMax(wr_raw, 0.05f) : 0.34f;
            float wheel_width       = PxMax(cfg.wheel_width_for(i), 0.05f);
            PxRigidDynamic* wheel_actor = multibody.corners[i].wheel_body;
            PxTransform wheel_pose  = wheel_actor ? wheel_actor->getGlobalPose() : PxTransform(pose.transform(wheel_offsets[i]), pose.q);
            if (!wheel_pose.isFinite())
            {
                return;
            }
            PxVec3 wheel_center     = wheel_pose.p;
            PxQuat query_rotation   = wheel_pose.q;
            wheel_radius -= tread_loss(wheels[i].wear_at(wheels[i].contact_phase(query_rotation, local_down)));
            PxVec3 wheel_axis       = query_rotation.rotate(PxVec3(1.0f, 0.0f, 0.0f));
            PxVec3 plane_down       = local_down - wheel_axis * local_down.dot(wheel_axis);
            if (plane_down.normalize() < 1e-4f)
            {
                plane_down = local_down;
            }

            float downward_speed    = wheel_actor ? PxMax(wheel_actor->getLinearVelocity().dot(local_down), 0.0f) : PxMax(body->getLinearVelocity().dot(local_down), 0.0f);
            float predicted_travel  = PxMax(downward_speed * dt, 0.005f);
            float max_penetration   = tire_compression_limit(wheel_radius, spec.tire_rim_radius);
            float ray_length        = wheel_radius + PxMax(0.08f, predicted_travel);
            float crown             = PxClamp(spec.tire_crown_drop, 0.0f, wheel_radius * 0.15f);

            precomputed_wheel_probes& out = precomputed_probes[i];
            out.hit_count = 0;
            for (int r = 0; r < row_count; r++)
            {
                float offset       = (static_cast<float>(r) + 0.5f) * rows_inverse - 0.5f;
                float row_radius   = wheel_radius + crown * (1.0f / 3.0f - 4.0f * offset * offset);
                out.row_centers[r] = wheel_center + wheel_axis * (offset * wheel_width);
                out.rows[r]        = probe_tread_row(scene, out.row_centers[r], plane_down, wheel_axis, local_up, row_radius, ray_length, max_penetration, downward_speed * dt, column_count, arc, filter, probe_cache[i][r]);
                out.hit_count     += out.rows[r].hit ? 1 : 0;
            }
            out.valid = true;
        }
    }

    void Simulation::update_suspension(PxScene* scene, float dt, bool apply_forces)
    {
            PxTransform pose = body->getGlobalPose();
            PxVec3 local_down = pose.q.rotate(PxVec3(0, -1, 0));
            PxVec3 local_up = -local_down;

            PxQueryFilterData filter;
            filter.flags = PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC | PxQueryFlag::ePREFILTER;

            const int row_count = PxClamp(spec.tire_probe_rows, 1, max_tire_probe_rows);
            const int column_count = PxClamp(spec.tire_probe_columns, 1, max_tire_probe_columns);
            const float arc = PxClamp(spec.tire_probe_arc, 0.0f, 0.7f);
            const float rows_inverse = 1.0f / static_cast<float>(row_count);
            const int contact_steps = integration_steps(dt);
            const float contact_dt = dt / static_cast<float>(contact_steps);

            for (int i = 0; i < wheel_count; i++)
            {
                wheel& w = wheels[i];
                PxVec3 previous_normal = w.contact_normal;
                float wr_raw = cfg.wheel_radius_for(i);
                float wheel_radius = (std::isfinite(wr_raw) && wr_raw > 0.0f) ? PxMax(wr_raw, 0.05f) : 0.34f;
                float wheel_width = PxMax(cfg.wheel_width_for(i), 0.05f);
                PxRigidDynamic* wheel_actor = multibody.corners[i].wheel_body;
                PxTransform wheel_pose = wheel_actor ? wheel_actor->getGlobalPose() : PxTransform(pose.transform(wheel_offsets[i]), pose.q);
                PxVec3 wheel_center = wheel_pose.p;
                // The contact envelope belongs to the wheel body, including any
                // bearing error; tire forces use this same axle orientation.
                PxQuat query_rotation = wheel_pose.q;
                // Re-anchor the substep prediction after PhysX resolves the bearing and brakes.
                w.tread_phase = w.contact_phase(query_rotation, local_down);
                wheel_radius -= tread_loss(w.wear_at(w.tread_phase));
                PxVec3 wheel_axis = query_rotation.rotate(PxVec3(1.0f, 0.0f, 0.0f));

                // the probes belong in the wheel plane, so they measure against the chassis down with
                // the spin axis component taken out rather than against world down
                PxVec3 plane_down = local_down - wheel_axis * local_down.dot(wheel_axis);
                if (plane_down.normalize() < 1e-4f)
                {
                    plane_down = local_down;
                }

                float downward_speed = wheel_actor ? PxMax(wheel_actor->getLinearVelocity().dot(local_down), 0.0f) : PxMax(body->getLinearVelocity().dot(local_down), 0.0f);
                // predicted travel extends detection only and must never add tire penetration
                float predicted_travel = PxMax(downward_speed * dt, 0.005f);
                float max_penetration = tire_compression_limit(wheel_radius, spec.tire_rim_radius);
                float ray_length = wheel_radius + PxMax(0.08f, predicted_travel);
                float crown = PxClamp(spec.tire_crown_drop, 0.0f, wheel_radius * 0.15f);

                w.grounded = false;
                w.surface_grip = 0.0f;
                w.surface_rolling = 0.0f;
                w.mixed_surface = false;
                if (water_resolver)
                {
                    w.set_contact_surface(w.road_surface, 0.0f);
                }
                w.tire_load = 0.0f;
                w.soil_sink = w.soil_resistance = 0.0f;
                const bool contact_history = w.contact_history;
                w.contact_history = false;
                w.contact_actor = nullptr;
                w.contact_normal = local_up;
                w.row_count = row_count;
                for (int r = 0; r < max_tire_probe_rows; r++)
                {
                    w.row_load[r] = 0.0f;
                    w.contacts[r] = tire_probe_row();
                    std::fill(std::begin(w.patches[r].pressed), std::end(w.patches[r].pressed), 0.0f);
                }
                sweep_distance[i] = ray_length - wheel_radius;
                debug_sweep[i].origin = wheel_center;
                debug_sweep[i].hit = false;
                debug_sweep[i].hit_point = wheel_center + plane_down * wheel_radius;
                debug_sweep[i].row_count = 0;
                debug_suspension_top[i] = pose.transform(multibody.corners[i].chassis_shock_anchor);
                debug_suspension_bottom[i] = wheel_center;

                tire_probe_row rows[max_tire_probe_rows];
                PxVec3 row_centers[max_tire_probe_rows];
                int hit_count = 0;
                if (precomputed_probes[i].valid)
                {
                    for (int r = 0; r < row_count; r++)
                    {
                        row_centers[r] = precomputed_probes[i].row_centers[r];
                        rows[r]        = precomputed_probes[i].rows[r];
                    }
                    hit_count = precomputed_probes[i].hit_count;
                    precomputed_probes[i].valid = false;
                }
                else
                {
                    for (int r = 0; r < row_count; r++)
                    {
                        float offset = (static_cast<float>(r) + 0.5f) * rows_inverse - 0.5f;
                        // a tread is crowned, and the mean radius is held at nominal so a flat road at zero
                        // camber still loads exactly as the single point model did before
                        float row_radius = wheel_radius + crown * (1.0f / 3.0f - 4.0f * offset * offset);
                        row_centers[r] = wheel_center + wheel_axis * (offset * wheel_width);
                        rows[r] = probe_tread_row(scene, row_centers[r], plane_down, wheel_axis, local_up, row_radius, ray_length, max_penetration, downward_speed * dt, column_count, arc, filter, probe_cache[i][r]);
                        hit_count += rows[r].hit ? 1 : 0;
                    }
                }

                if (hit_count == 0)
                {
                    continue;
                }

                // each row carries its share of the carcass rate, so an asymmetric patch produces a real
                // moment on the upright instead of one force through the wheel centre line
                w.pressure_bar = hot_tire_pressure(spec, i, w.thermal.core, w.damage, ambient_pressure / 100000.0f);
                const float radial_stiffness = loaded_tire_stiffness(spec, w.pressure_bar);

                const float loss_time = tire_vertical_loss_time(w.angular_velocity * wheel_radius, w.slip_angle);
                float row_force_limit = spec.max_susp_force * rows_inverse;
                PxVec3 total_force = PxVec3(0.0f);
                PxVec3 point_accumulator = PxVec3(0.0f);
                float load_sum = 0.0f;
                float deepest = 0.0f;

                const float hub_mass = PxMax(wheel_actor ? cfg.wheel_mass + spec.upright_mass : cfg.mass * 0.25f, 1.0f);
                float separating[max_tire_probe_rows] = {};
                float row_impulse[max_tire_probe_rows] = {};
                soil_strip strips[max_tire_probe_rows];
                tire_patch_shape shapes[max_tire_probe_rows];
                float hub_speed = 0.0f, tread_forward = 0.0f;
                for (int r = 0; r < row_count; r++)
                {
                    tire_probe_row& row = rows[r];
                    if (!row.hit)
                    {
                        continue;
                    }

                    // Penetration measures axle-to-ground separation. An off-centre probe hit
                    // on a spinning tread has a normal velocity even at constant separation.
                    PxVec3 probe_velocity = actor_point_velocity(wheel_actor ? wheel_actor : body, row_centers[r]);
                    if (const PxRigidDynamic* ground_actor = row.actor ? row.actor->is<PxRigidDynamic>() : nullptr)
                    {
                        probe_velocity -= actor_point_velocity(ground_actor, row.point);
                    }
                    separating[r] = probe_velocity.dot(row.normal);
                    hub_speed += separating[r] / static_cast<float>(hit_count);

                    PxVec3 along = wheel_axis.cross(row.normal);
                    if (soil_resolver && along.normalize() > 1e-3f)
                    {
                        tread_forward = probe_velocity.dot(along);
                        tire_patch_row& patches = w.patches[r];
                        const float row_radius = wheel_radius + crown * (1.0f / 3.0f - 4.0f * PxSqr((static_cast<float>(r) + 0.5f) * rows_inverse - 0.5f));
                        patches.arc = tire_patch_arc(row_radius, PxMax(row.overlap, 0.0f) + PxMax(-separating[r], 0.0f) * dt);
                        soil_strip::place(patches, row_radius, tread_forward * dt);
                        PxVec3 points[tire_strip_nodes];
                        for (int n = 0; n < tire_strip_nodes; n++)
                        {
                            points[n] = row.point + scene_origin + along * (patches.strip_start + n * patches.strip_spacing);
                        }
                        row.soft = soil_resolver(row.actor, row.normal, points, tire_strip_nodes, strips[r].nodes);
                        if (row.soft)
                        {
                            shapes[r].prepare(patches.arc, tread_forward, w.angular_velocity * row_radius, -separating[r]);
                        }
                    }
                }

                const float drift = contact_history ? PxClamp((hub_speed - w.contact_speed) / dt, -2000.0f, 2000.0f) : 0.0f;
                float held_force = contact_history ? w.contact_force : -1.0f;
                float speed = hub_speed, travelled = 0.0f, soil_drag = 0.0f;
                for (int step = 0; step < contact_steps; step++)
                {
                    float step_force = 0.0f;
                    for (int r = 0; r < row_count; r++)
                    {
                        tire_probe_row& row = rows[r];
                        const float overlap = row.overlap - travelled;
                        if (!row.hit || overlap <= 0.0f)
                        {
                            continue;
                        }
                        const float row_speed = separating[r] + speed - hub_speed;
                        // damping only exists while the tread is actually squashed, applying it on a grazing
                        // hit invents a force before the tire has touched anything
                        float spring_force = 0.0f, damped_speed = row_speed;
                        const auto tangent = [&](float deflection)
                        {
                            return radial_stiffness + (deflection > max_penetration * 0.7f ? 4.0f * spec.tire_vertical_stiffness : 0.0f);
                        };
                        if (row.soft)
                        {
                            const float row_radius = wheel_radius + crown * (1.0f / 3.0f - 4.0f * PxSqr((static_cast<float>(r) + 0.5f) * rows_inverse - 0.5f));
                            const float shift = tread_forward * contact_dt * static_cast<float>(step);
                            soil_sample soil[tire_patch_columns];
                            strips[r].read(w.patches[r], shapes[r], row_radius, shift, soil);
                            const soft_contact contact = solve_soft_row(w.patches[r], shapes[r], soil, row_radius, spec.tire_rim_radius, wheel_width * rows_inverse, overlap,
                                radial_stiffness, spec.tire_vertical_stiffness, rows_inverse);
                            strips[r].press(w.patches[r], shapes[r], row_radius, shift);
                            spring_force = contact.force;
                            row.penetration = contact.deflection;
                            row.sink = contact.sink;
                            soil_drag += contact.drag / static_cast<float>(contact_steps);
                            // yielding soil takes part of the approach, the tire only damps its own share
                            if (row_speed < 0.0f && contact.soil_rate > 0.0f)
                            {
                                damped_speed *= contact.soil_rate / (contact.soil_rate + tangent(contact.deflection) * rows_inverse);
                            }
                        }
                        else
                        {
                            row.penetration = PxMin(overlap, max_penetration);
                            spring_force = tire_spring_force(row.penetration, radial_stiffness, spec.tire_vertical_stiffness, wheel_radius, spec.tire_rim_radius) * rows_inverse;
                        }
                        if (spring_force <= 0.0f)
                        {
                            continue;
                        }
                        // The tire damper alone cannot reverse normal velocity
                        // in one step. Share the wheel impulse budget across rows.
                        const float mass = PxMax(cfg.wheel_mass, 1.0f);
                        const float row_damping = PxMin(loss_time * tangent(row.penetration), mass / contact_dt) * rows_inverse;
                        const float load = PxClamp(spring_force - damped_speed * row_damping, 0.0f, row_force_limit);
                        row_impulse[r] += load * contact_dt;
                        step_force += load;
                    }
                    if (held_force < 0.0f)
                    {
                        held_force = step_force;
                    }
                    speed += (drift + (step_force - held_force) / hub_mass) * contact_dt;
                    travelled += speed * contact_dt;
                }

                for (int r = 0; r < row_count; r++)
                {
                    tire_probe_row& row = rows[r];
                    row.load = row_impulse[r] / dt;
                    if (row.load <= 0.0f)
                    {
                        row.hit = row.hit && row.overlap > 0.0f;
                        continue;
                    }
                    // the tread stands on the floor of its rut
                    row.point -= row.normal * row.sink;
                    w.soil_sink = PxMax(w.soil_sink, row.sink);

                    total_force += row.normal * row.load;
                    point_accumulator += row.point * row.load;
                    load_sum += row.load;
                    w.row_load[r] = row.load;
                    if (row.penetration > deepest)
                    {
                        deepest = row.penetration;
                        w.contact_actor = row.actor;
                    }
                }
                w.contact_speed = hub_speed;
                w.contact_force = load_sum;
                w.contact_history = true;
                const float rolling = PxClamp(fabsf(tread_forward) / 0.5f, 0.0f, 1.0f);
                w.soil_resistance = soil_drag * rolling * rolling * (3.0f - 2.0f * rolling);

                if (load_sum <= 0.0f)
                {
                    w.contact_actor = nullptr;
                    continue;
                }

                PxVec3 aggregate_normal = total_force;
                if (aggregate_normal.normalize() < 1e-4f)
                {
                    aggregate_normal = local_up;
                }
                // normal filtering prevents mesh seams from converting forward speed into launch force
                if (is_finite_vec(previous_normal) && previous_normal.magnitudeSquared() > 1e-6f)
                {
                    previous_normal.normalize();
                    float normal_blend = exp_decay(30.0f, dt);
                    aggregate_normal = previous_normal * (1.0f - normal_blend) + aggregate_normal * normal_blend;
                    if (aggregate_normal.normalize() < 1e-4f)
                    {
                        aggregate_normal = local_up;
                    }
                }
                PxVec3 aggregate_point = point_accumulator / load_sum;
                if (!is_finite_vec(aggregate_point))
                {
                    w.contact_actor = nullptr;
                    continue;
                }

                w.grounded = true;
                float surface_load[surface_count] = {};
                for (int r = 0; r < row_count; ++r)
                {
                    const auto& row = rows[r];
                    w.surface_grip += row.load * row.friction_scale;
                    w.surface_rolling += row.load * row.rolling_scale;
                    if (row.surface >= 0 && row.surface < surface_count)
                        surface_load[row.surface] += row.load;
                }
                w.surface_grip /= load_sum;
                w.surface_rolling /= load_sum;
                surface_type road = w.road_surface;
                if (surface_resolver)
                {
                    int dominant = 0, loaded_surfaces = 0;
                    for (int surface = 0; surface < surface_count; ++surface)
                    {
                        if (surface_load[surface] > 0.0f) ++loaded_surfaces;
                        if (surface_load[surface] > surface_load[dominant]) dominant = surface;
                    }
                    road = static_cast<surface_type>(dominant);
                    w.mixed_surface = loaded_surfaces > 1;
                }
                // A film changes the display label. Keep the material for the
                // continuous wet friction law and the next water sample.
                w.set_contact_surface(road, water_resolver ? water_resolver(aggregate_point, road) : w.water_depth);
                w.contact_point = aggregate_point;
                w.contact_normal = aggregate_normal;
                w.tire_load = PxMax(total_force.dot(aggregate_normal), 0.0f);
                sweep_distance[i] = -deepest;
                debug_sweep[i].hit = true;
                debug_sweep[i].hit_point = aggregate_point;

                for (int r = 0; r < row_count; r++)
                {
                    w.contacts[r] = rows[r];
                    const tire_probe_row& row = rows[r];
                    if (!row.hit || row.load <= 0.0f)
                    {
                        continue;
                    }
                    if (apply_forces)
                    {
                        safe_add_force_at_pos(wheel_actor ? wheel_actor : body, row.normal * row.load, row.point);
                        if (PxRigidDynamic* ground_actor = row.actor ? row.actor->is<PxRigidDynamic>() : nullptr)
                        {
                            safe_add_force_at_pos(ground_actor, -row.normal * row.load, row.point);
                        }
                    }
                    int slot = debug_sweep[i].row_count++;
                    debug_sweep[i].row_point[slot] = row.point;
                    debug_sweep[i].row_normal[slot] = row.normal;
                    debug_sweep[i].row_load[slot] = row.load;
                }
            }
    }


    float Simulation::angular_velocity_to_rpm(float angular_velocity)
    {
            return angular_velocity * 60.0f / (2.0f * PxPi);
    }


    float Simulation::get_driven_wheel_radius()
    {
            float raw_radius = cfg.rear_wheel_radius;
            if (active_drivetrain() == 1)
            {
                raw_radius = cfg.front_wheel_radius;
            }
            else if (active_drivetrain() == 2)
            {
                // The centre shaft sees a weighted sum of wheel speeds, hence
                // a weighted harmonic radius for equal linear road speeds.
                const float inverse = lerp(1.0f / PxMax(cfg.rear_wheel_radius, 0.05f), 1.0f / PxMax(cfg.front_wheel_radius, 0.05f), spec.torque_split_front);
                raw_radius = 1.0f / inverse;
            }
            return std::isfinite(raw_radius) && raw_radius > 0.0f ? PxMax(raw_radius, 0.05f) : 0.34f;
    }


    float Simulation::get_average_driven_angular_velocity(bool absolute, int* count )
    {
        auto axle_speed = [&](int left, int right)
        {
            const float a = wheels[left].angular_velocity;
            const float b = wheels[right].angular_velocity;
            return 0.5f * (absolute ? fabsf(a) + fabsf(b) : a + b);
        };
        if (count) *count = active_drivetrain() == 2 ? 4 : 2;
        if (active_drivetrain() == 0) return axle_speed(rear_left, rear_right);
        if (active_drivetrain() == 1) return axle_speed(front_left, front_right);

        // Match apply_drive_torque so shaft power equals the sum of the two
        // axle powers before the centre coupling dissipates relative motion.
        return lerp(axle_speed(rear_left, rear_right), axle_speed(front_left, front_right), spec.torque_split_front);
    }


    void Simulation::update_boost(float throttle, float rpm, float dt)
    {
            if (!spec.turbo_enabled)
            {
                boost_pressure = lerp(boost_pressure, 0.0f, exp_decay(spec.boost_spool_rate * 3.0f, dt));
                return;
            }

            float target = get_boost_target(throttle, rpm);

            float rate = spec.forced_induction > 0 ? 30.0f :
                ((target > boost_pressure) ? spec.boost_spool_rate : spec.boost_spool_rate * 2.0f);
            boost_pressure = lerp(boost_pressure, target, exp_decay(rate, dt));
    }

    static float boost_target(const car_preset& engine, float throttle, float rpm)
    {
            if (!engine.turbo_enabled) return 0.0f;
            if (engine.forced_induction > 0)
            {
                const float speed = PxClamp(rpm / PxMax(engine.engine_redline_rpm, 1000.0f), 0.0f, 1.0f);
                const float delivery = engine.forced_induction == 3 ? speed * speed : PxClamp(0.65f + speed, 0.0f, 1.0f);
                return engine.boost_max_pressure * delivery * PxClamp((throttle - 0.15f) / 0.85f, 0.0f, 1.0f);
            }
            float target = 0.0f;
            if (throttle > 0.0f && rpm > engine.boost_min_rpm)
            {
                // In the absence of a compressor map, use the first torque peak
                // as the full-boost landmark, bounded by the wastegate taper.
                const float peak = PxMin(engine.engine_peak_torque_rpm, engine.boost_wastegate_rpm);
                const float span = peak > engine.boost_min_rpm ? peak - engine.boost_min_rpm :
                    PxMax(engine.engine_redline_rpm - engine.boost_min_rpm, 1.0f);
                // Approximate exhaust flow by load. An on/off boost request at
                // a fixed pedal position caused hunting under steady cruise.
                target = engine.boost_max_pressure * PxClamp(throttle, 0.0f, 1.0f) *
                    PxMin((rpm - engine.boost_min_rpm) / span, 1.0f);

                if (rpm > engine.boost_wastegate_rpm)
                {
                    target *= PxMax(0.0f, 1.0f - (rpm - engine.boost_wastegate_rpm) / 2000.0f);
                }
            }

            return target;
    }


    float Simulation::get_boost_target(float throttle, float rpm, const car_preset* calibration) const
    { return boost_target(calibration ? *calibration : spec, throttle, rpm); }


    static float mapped_torque(const car_preset& spec, const car_preset& reference, float rpm)
    {
            if (spec.engine_map_count >= 2 && spec.engine_map_count <= 16)
            {
                const int count = spec.engine_map_count;
                const auto* x = spec.engine_map_rpm;
                const auto* y = spec.engine_map_torque;
                // Interpolate the base engine between measured points. A net
                // map already includes steady charge pressure at each point.
                const bool boosted = spec.engine_torque_is_net && reference.turbo_enabled;
                auto charge = [&](float speed)
                {
                    return charge_density_ratio(reference, boost_target(reference, 1.0f, speed));
                };
                float unboosted[16];
                float map_peak = 1, power_peak = 0;
                int upper = 1;
                for (int i = 0; i < count; ++i)
                {
                    map_peak = PxMax(map_peak, y[i]);
                    power_peak = PxMax(power_peak, x[i] * y[i]);
                    if (i > 0 && x[i] < rpm && i + 1 < count) upper = i + 1;
                    if (boosted) unboosted[i] = y[i] / charge(x[i]);
                }
                const float speed = PxClamp(rpm, x[0], x[count - 1]);
                float torque = sample_engine_map(x, boosted ? unboosted : y, count, speed);
                if (boosted) torque *= charge(speed);
                // Respect both torque and power limits of the supplied map.
                torque = PxClamp(torque, PxMin(y[upper - 1], y[upper]), PxMax(y[upper - 1], y[upper]));
                if (speed > 0) torque = PxMin(torque, power_peak / speed);
                return torque * spec.engine_peak_torque / map_peak;
            }
            float idl = spec.engine_idle_rpm;
            float mx = spec.engine_max_rpm;
            if (idl > mx)
            {
                mx = idl + 1000.0f;
            }
            rpm = PxClamp(rpm, idl, mx);

            // breakpoints are relative to the engine's actual operating range
            float idle    = spec.engine_idle_rpm;
            float peak    = spec.engine_peak_torque_rpm;
            float redline = spec.engine_redline_rpm;
            float max_rpm = spec.engine_max_rpm;
            if (redline <= peak)
            {
                redline = peak + 1.0f;
            }

            // split idle-to-peak into three progressive ramp zones
            float ramp_range = peak - idle;
            if (ramp_range <= 0.0f)
            {
                ramp_range = 1.0f;
            }
            float bp1 = idle + ramp_range * 0.30f; // low-end spool
            float bp2 = idle + ramp_range * 0.65f; // mid-range build

            float factor;
            if (rpm < bp1)
            {
                factor = 0.55f + ((rpm - idle) / (bp1 - idle)) * 0.15f;
            }
            else if (rpm < bp2)
            {
                factor = 0.70f + ((rpm - bp1) / (bp2 - bp1)) * 0.15f;
            }
            else if (rpm < peak)
            {
                factor = 0.85f + ((rpm - bp2) / (peak - bp2)) * 0.15f;
            }
            else if (rpm < redline)
            {
                float t = (rpm - peak) / (redline - peak);
                factor = 1.0f - t * t * 0.20f;
            }
            else
            {
                if (max_rpm <= redline)
                {
                    max_rpm = redline + 1.0f;
                }
                factor = 0.80f * (1.0f - ((rpm - redline) / (max_rpm - redline)) * 0.8f);
            }

            return spec.engine_peak_torque * factor;
    }


    float Simulation::get_electric_motor_torque(float rpm, float throttle)
    {
            if (!spec.electric_enabled || throttle <= spec.input_deadzone)
            {
                return 0.0f;
            }
            if (spec.electric_motor_max_rpm > 0.0f && rpm >= spec.electric_motor_max_rpm)
            {
                return 0.0f;
            }
            float tq = spec.electric_motor_torque;
            if (tq <= 0.0f)
            {
                return 0.0f;
            }
            float pkw = spec.electric_motor_power_kw;
            if (pkw > 0.0f && rpm > 50.0f)
            {
                float omega = rpm * (2.0f * 3.14159265f / 60.0f);
                float p_tq = (pkw * 1000.0f) / PxMax(omega, 1.0f);
                tq = PxMin(tq, p_tq);
            }
            return throttle * tq;
    }


    float Simulation::wheel_rpm_to_engine_rpm(float wheel_rpm, int gear)
    {
            if (gear < 0 || gear >= spec.gear_count || gear == 1)
            {
                return spec.engine_idle_rpm;
            }
            return fabsf(wheel_rpm * spec.gear_ratios[gear] * spec.output_ratio(gear));
    }


    // Use the reference engine for removing steady boost so an upgraded
    // compressor still increases output. Shared by the crank, dyno and AI.
    static float gross_torque(const car_preset& engine, const car_preset& reference, float rpm, float friction)
    {
        const float torque = mapped_torque(engine, reference, rpm);
        if (!engine.engine_torque_is_net) return torque;
        return (torque + friction) / charge_density_ratio(reference, boost_target(reference, 1.0f, rpm));
    }


    float engine_torque_curve(const car_preset& spec, float rpm)
    { return mapped_torque(spec, spec, rpm); }


    float engine_peak_power_kw(const car_preset& spec)
    {
        float peak = 0.0f;
        for (float rpm = PxMax(spec.engine_idle_rpm, 500.0f); rpm <= spec.engine_redline_rpm; rpm += 50.0f)
        {
            const float speed    = rpm * PxTwoPi / 60.0f;
            const float friction = mechanical_loss(spec, speed);
            const float gross    = gross_torque(spec, spec, rpm, friction);
            peak = PxMax(peak, (gross * charge_density_ratio(spec, boost_target(spec, 1.0f, rpm)) - friction) * speed / 1000.0f);
        }
        return PxMax(peak, spec.electric_enabled && spec.engine_peak_torque <= 0.0f ? spec.electric_motor_power_kw : 0.0f);
    }


    float Simulation::get_engine_torque(float rpm)
    { return mapped_torque(spec, base_spec, rpm); }


    static constexpr float economy_pedal = 0.3f;


    float Simulation::predict_crank_torque(float rpm, float pedal, float boost) const
    {
        const float speed = rpm * PxTwoPi / 60.0f;
        const float friction = mechanical_loss(spec, speed);
        const float gross = gross_torque(spec, base_spec, rpm, friction) * charge_density_ratio(spec, boost);
        return pedal * gross - friction - engine_oil_loss(speed, spec) - (1 - pedal) * pumping_torque(spec, speed, ambient_pressure);
    }


    float Simulation::get_upshift_speed(int from_gear, float throttle)
    {
            if (from_gear < 2 || from_gear >= spec.gear_count - 1)
            {
                return 999.0f;
            }
            float t = PxClamp((throttle - economy_pedal) / 0.5f, 0.0f, 1.0f);
            return spec.upshift_speed_base[from_gear] + t * (spec.upshift_speed_sport[from_gear] - spec.upshift_speed_base[from_gear]);
    }


    float Simulation::get_downshift_speed(int gear)
    {
            return (gear >= 2 && gear < spec.gear_count) ? spec.downshift_speeds[gear] : 0.0f;
    }


    void Simulation::set_active_gear(int gear)
    {
            gear = PxClamp(gear, 0, spec.gear_count - 1);
            if (gear == current_gear)
            {
                return;
            }

            // A powered downshift must spin up the input rotor. Retain its
            // momentum rather than teleporting it to the new ratio. Other
            // automatic changes still use a preselected input shaft.
            power_shift = !spec.manual_transmission && current_gear >= 2 && gear >= 2;
            matching_upshift = power_shift && gear > current_gear;
            matching_downshift = power_shift && gear < current_gear && input_target.throttle > spec.input_deadzone &&
                input.brake <= spec.input_deadzone && engine_running;
            if (power_shift && !matching_downshift)
            {
                const float ig         = PxMax(spec.driveline_inertia, 0.001f);
                const float old_speed  = gearbox_input_angular_velocity;
                gearbox_input_angular_velocity *= spec.gear_ratios[gear] / spec.gear_ratios[current_gear];
                gearbox_input_angular_velocity *= spec.pinion_ratio(gear) / spec.pinion_ratio(current_gear);
                gearbox_loss_j += fabsf(0.5f * ig * (old_speed * old_speed - gearbox_input_angular_velocity * gearbox_input_angular_velocity));
                current_gear = gear;
                return;
            }

            // The disconnected gearbox rotor keeps its angular momentum.
            // Synchronization is resolved by the shaft/clutch model on engagement.
            gearbox_loss_j += 0.5f * spec.driveshaft_stiffness * driveshaft_twist * driveshaft_twist;
            previous_axle_dt = 0;
            previous_axle_speed = 0;
            driveshaft_twist = 0.0f;
            driveshaft_torque = 0.0f;
            current_gear = gear;
    }


    void Simulation::update_automatic_gearbox(float dt, float throttle, float forward_speed)
    {
            // Reserve a full pedal request while the throttle actuator opens.
            // Ordinary one-gear corrections must not consume it mid-ramp.
            if (input_target.throttle <= 0.75f) kickdown_armed = true;
            if (current_gear <= 2 || manual_shifting) kickdown_armed = false;
            const bool kickdown_requested = input_target.throttle > 0.9f && kickdown_armed;
            // An automatic reads the pedal, picks a ratio and fills the clutch
            // before drive changes. Reported responses run from 0.45 to 0.6 s.
            constexpr float kickdown_delay = 0.5f;
            kickdown_wait = input_target.throttle > 0.9f ? kickdown_wait + dt : 0.0f;
            const bool kickdown_pending = kickdown_requested && !spec.manual_transmission && kickdown_wait < kickdown_delay;

            if (shift_cooldown > 0.0f)
            {
                shift_cooldown = PxMax(shift_cooldown - dt, 0.0f);
            }

            if (is_shifting)
            {
                shift_timer = PxMax(shift_timer - dt, 0.0f);
                if (shift_timer <= 0.0f && !matching_downshift && !matching_upshift)
                {
                    is_shifting = false;
                    shift_cooldown = shift_cooldown_time;
                    // With a manual box the cone has now matched the gearbox
                    // input to the wheels. The automated driver still has to
                    // match the crank while closing the clutch.
                    if (!power_shift && !manual_shifting && last_shift_direction > 0 && current_gear > 2)
                        matching_upshift = true;
                }
                return;
            }

            shift_lateral_load = 0;
            if (manual_shifting || matching_downshift)
            {
                return;
            }

            float speed_kmh = fabsf(forward_speed) * 3.6f;
            // Automatic reverse has a single entry point in apply_service_brakes.
            // A rolling car may have negative forward speed during a spin.

            // neutral to first: clutch engagement, no shift delay
            if (current_gear == 1 && throttle > 0.1f && forward_speed >= -0.5f)
            {
                set_active_gear(2);
                last_shift_direction = 1;
                return;
            }

            // reverse to first
            if (current_gear == 0)
            {
                if (throttle > 0.1f || forward_speed > 0.5f)
                {
                    set_active_gear(2);
                    is_shifting = true;
                    shift_timer = spec.shift_time * 2.0f;
                    last_shift_direction = 1;
                    return;
                }
            }

            if (current_gear >= 2)
            {
                // A wheel locked by the handbrake gives a false lugging
                // signal. Keep the selected gear until the driven axle rolls.
                bool can_shift = shift_cooldown <= 0.0f && input.handbrake <= spec.input_deadzone;
                if (can_shift && speed_kmh > spec.braking_speed_threshold)
                    for (int i = 0; i < wheel_count; ++i)
                        if (is_driven(i) && wheels[i].grounded && wheels[i].slip_ratio < -0.5f) can_shift = false;

                // Estimate propulsion headroom at the driven contact patches.
                // The friction ellipse leaves Fx_max * sqrt(1 - (Fy/Fy_max)^2).
                // Weight by available torque so an unloaded inside tire cannot
                // dictate the shift for a loaded outside tire.
                float available = 0, straight = 0;
                const auto axle_slipping = [&]()
                {
                    for (int i = 0; i < wheel_count; ++i)
                        if (is_driven(i) && wheels[i].grounded && fabsf(wheels[i].slip_ratio) > traction_slip_limit(i))
                            return true;
                    return false;
                };
                for (int i = 0; i < wheel_count; ++i)
                {
                    const auto& w = wheels[i];
                    if (!is_driven(i) || !w.grounded || w.peak_force_lat <= 0) continue;
                    const float lateral = w.lateral_force / w.peak_force_lat;
                    const float capacity = w.peak_force_long * w.effective_radius;
                    straight += capacity;
                    available += capacity * sqrtf(PxMax(1.0f - lateral * lateral, 0.0f));
                }
                // Move continuously toward the later shift schedule as lateral
                // demand consumes longitudinal capacity. Keep the rpm trigger.
                shift_lateral_load = straight > 0 ? PxClamp(1.0f - available / straight, 0.0f, 1.0f) : 0;
                float upshift_threshold = lerp(get_upshift_speed(current_gear, throttle),
                    get_upshift_speed(current_gear, 1.0f), shift_lateral_load);
                if (last_shift_direction == -1) upshift_threshold += 10.0f;
                const bool speed_trigger = speed_kmh >= upshift_threshold;
                const float idle_reserve = 1.25f * spec.engine_idle_rpm;
                const bool automatic = !spec.manual_transmission;
                // Evaluate both directions on the same pedal map. Predict
                // revs after grip returns, when driven wheel speed once
                // again reflects road speed instead of tire spin.
                const auto downshift_threshold_rpm = [&](int gear)
                {
                    const float coast = angular_velocity_to_rpm(get_downshift_speed(gear) / (3.6f * get_driven_wheel_radius()));
                    const float base = automatic ? idle_reserve : PxMax(idle_reserve, wheel_rpm_to_engine_rpm(coast, gear));
                    return lerp(PxMin(base, spec.shift_down_rpm), spec.shift_down_rpm,
                        PxClamp((throttle - economy_pedal) / 0.5f, 0.0f, 1.0f));
                };
                // At light load choose a taller ratio if it can carry the
                // current axle demand within the economy part of the pedal
                // map. Use the same idle reserve as the lugging check.
                bool cruise_upshift = false;
                if (automatic && can_shift && current_gear + 1 < spec.gear_count && !launching &&
                    clutch >= 0.99f && input.brake <= spec.input_deadzone && forward_speed > 0 &&
                    throttle > spec.input_deadzone && input_target.throttle <= economy_pedal &&
                    throttle <= economy_pedal && axle_drive_torque > 0 && available > 0)
                {
                    const float ratio = spec.overall_ratio(current_gear + 1);
                    const float omega = forward_speed * ratio / get_driven_wheel_radius();
                    const float rpm = angular_velocity_to_rpm(omega);
                    if (rpm > idle_reserve)
                    {
                        const float boost = get_boost_target(economy_pedal, rpm);
                        const float net = predict_crank_torque(rpm, economy_pedal, boost);
                        const float capacity = net * ratio * spec.drivetrain_efficiency;
                        cruise_upshift = axle_drive_torque < PxMin(available, capacity * (1 - shift_lateral_load))
                            && !axle_slipping();
                    }
                }
                int driven_wheel_count = 0;
                float average_wheel_rpm = angular_velocity_to_rpm(get_average_driven_angular_velocity(true, &driven_wheel_count));
                float coupled_engine_rpm = driven_wheel_count > 0 ? wheel_rpm_to_engine_rpm(average_wheel_rpm, current_gear) : engine_rpm;
                float shift_rpm = PxMax(engine_rpm, coupled_engine_rpm);
                // Wheelspin can take the engine and the input shaft to the
                // limiter together. An rpm-only upshift must still carry the
                // car above the new gear's lugging threshold after regrip.
                // The road speed schedule remains authoritative for wide ratios.
                // The engine samples redline several times per gearbox tick.
                // It can cut fuel and fall back below the shift point before
                // this sample. Keep the limiter signal while the clutch is
                // coupled, but ignore a free-revving engine during launch.
                const bool at_shift_point = (launching ? coupled_engine_rpm : shift_rpm) >= spec.shift_up_rpm ||
                    (!launching && clutch >= 0.95f && rev_limiter_active);
                const bool rpm_trigger = at_shift_point &&
                    current_gear + 1 < spec.gear_count && straight > 0 && forward_speed > 0 &&
                    wheel_rpm_to_engine_rpm(angular_velocity_to_rpm(forward_speed / get_driven_wheel_radius()), current_gear + 1)
                        >= downshift_threshold_rpm(current_gear + 1);

                // hold the gear through a line lock, the driven wheels are spinning so both triggers are
                // armed even though the car has not moved and the box would run out of gears standing still
                if (can_shift && !burnout_active && current_gear < spec.gear_count - 1 &&
                    (cruise_upshift || ((speed_trigger || rpm_trigger) && throttle > 0.1f)))
                {
                    set_active_gear(current_gear + 1);
                    is_shifting = true;
                    shift_timer = spec.shift_time;
                    last_shift_direction = 1;
                    return;
                }

                float downshift_threshold = get_downshift_speed(current_gear);
                if (last_shift_direction == 1)
                {
                    downshift_threshold -= 10.0f;
                }

                // hold gear on pure lift, coast downshifts only when braking for engine brake
                bool brake_requested = input.brake > spec.input_deadzone;
                if (can_shift && brake_requested && speed_kmh < downshift_threshold && current_gear > 2)
                {
                    set_active_gear(current_gear - 1);
                    is_shifting = true;
                    shift_timer = spec.shift_time;
                    last_shift_direction = -1;
                    downshift_blip_timer = spec.downshift_blip_duration;
                    return;
                }

                // Estimate revs after the car straightens. Using just the
                // forward component mistakes a large sideslip for slowing
                // down and can engage a gear too short for the exit speed.
                const PxVec3 local = body->getGlobalPose().q.rotateInv(body->getLinearVelocity());
                const float road_rpm = angular_velocity_to_rpm(sqrtf(local.x * local.x + local.z * local.z) / get_driven_wheel_radius());
                // Hold the gear meanwhile, or single downshifts pre-empt the request.
                if (kickdown_pending && input.brake <= spec.input_deadzone) return;
                // Evaluate a full pedal request before ordinary low-rpm
                // downshifts. Otherwise the first single shift consumes the
                // request and every intermediate gear incurs a cooldown.
                if (can_shift && kickdown_requested && current_gear > 2 && input.brake <= spec.input_deadzone)
                {
                    if (throttle <= 0.9f || available <= 0 || forward_speed <= 0 || axle_slipping()) return;
                    kickdown_armed = false;
                    const float radius = get_driven_wheel_radius();
                    const float load = cfg.mass * radius * radius;
                    const float inertia = spec.engine_inertia + spec.driveline_inertia;
                    const float efficiency = spec.drivetrain_efficiency;
                    float best = 0;
                    int target = current_gear;
                    for (int g = current_gear; g >= 2; --g)
                    {
                        const float rpm = wheel_rpm_to_engine_rpm(road_rpm, g);
                        if (rpm >= spec.shift_up_rpm) break;
                        const float torque = predict_crank_torque(rpm, 1.0f, boost_pressure);
                        // Compare tractive effort after accelerating the input
                        // rotors. A shorter ratio brings no advantage when
                        // both choices are capped by the same contact load.
                        const float ratio = spec.overall_ratio(g);
                        const float rotor = inertia * ratio * ratio * efficiency;
                        const float drive = torque * ratio * efficiency * load / (load + rotor);
                        const float usable = PxMin(drive, available);
                        // Avoid selecting a gear that would already need
                        // another shift before the selector can act again.
                        const float gain = PxMax(usable, 0.0f) * shift_cooldown_time / load;
                        const float wheel = PxMax(road_rpm, average_wheel_rpm) + angular_velocity_to_rpm(gain);
                        if (g < current_gear && wheel_rpm_to_engine_rpm(wheel, g) >= spec.shift_up_rpm) break;
                        if (usable > best)
                        {
                            best = usable;
                            target = g;
                        }
                    }
                    if (target < current_gear)
                    {
                        set_active_gear(target);
                        begin_shift(-1);
                        downshift_blip_timer = spec.downshift_blip_duration;
                        return;
                    }
                }
                const float downshift_rpm = downshift_threshold_rpm(current_gear);
                if (can_shift && throttle > 0.1f && current_gear > 2 && engine_rpm < downshift_rpm &&
                    wheel_rpm_to_engine_rpm(road_rpm, current_gear) < downshift_rpm)
                {
                    const float potential_rpm = wheel_rpm_to_engine_rpm(road_rpm, current_gear - 1);
                    // When wheelspin subsides, engine rpm can dip while
                    // the car is still accelerating hard. A lower gear must
                    // repay two interruptions (down and back up). Stay in
                    // gear if the road speed alone will clear the threshold
                    // in that time. Preserve kickdown and anti-stall shifts.
                    if (!automatic && engine_rpm > idle_reserve && longitudinal_accel > 0)
                    {
                        const float gain = longitudinal_accel * (2.0f * spec.shift_time);
                        const float projected = road_rpm + angular_velocity_to_rpm(gain / get_driven_wheel_radius());
                        if (wheel_rpm_to_engine_rpm(projected, current_gear) >= downshift_rpm)
                            return;
                    }
                    if (potential_rpm < spec.shift_up_rpm * 0.85f)
                    {
                        set_active_gear(current_gear - 1);
                        is_shifting = true;
                        shift_timer = spec.shift_time;
                        last_shift_direction = -1;
                        downshift_blip_timer = spec.downshift_blip_duration;
                        return;
                    }
                }
            }
    }


    const char* Simulation::get_gear_string()
    {
            static constexpr const char* names[] = { "R", "N", "1", "2", "3", "4", "5", "6", "7", "8", "9" };
            constexpr int name_count = static_cast<int>(sizeof(names) / sizeof(names[0]));
            return (current_gear >= 0 && current_gear < spec.gear_count && current_gear < name_count) ? names[current_gear] : "?";
    }


    // Solve the relative mode after applying the road torques. A positive
    // transfer brakes the left wheel and drives the right. The two calipers
    // can each hold a wheel at rest relative to its upright.
    float differential_transfer(float left_speed, float right_speed, float left_step, float right_step,
        float left_brake, float right_brake, float capacity, float viscous)
    {
        const float mobility = left_step + right_step; // dt / I on each side
        const float free_delta = left_speed - right_speed;
        if (left_brake == 0 && right_brake == 0)
        {
            // Backward Euler for viscous drag plus a dry clutch. Stick when
            // the clutch can remove the speed difference in this substep.
            const float sliding = (capacity + viscous * fabsf(free_delta)) / (1.0f + mobility * viscous);
            return copysignf(PxMin(fabsf(free_delta) / mobility, sliding), free_delta);
        }

        auto braked = [](float speed, float step, float brake)
        {
            return speed - PxClamp(speed, -step * brake, step * brake);
        };
        auto delta = [&](float transfer)
        {
            return braked(left_speed - left_step * transfer, left_step, left_brake)
                 - braked(right_speed + right_step * transfer, right_step, right_brake);
        };
        // The brake projections are piecewise linear. Solve the monotone
        // slip equation, preferring zero transfer if both wheels are held.
        const float slip = delta(0);
        if (slip == 0) return 0;
        const float sign = copysignf(1.0f, slip);
        float lo = 0, hi = capacity + viscous * fabsf(slip);
        for (int iteration = 0; iteration < 20; ++iteration)
        {
            const float mid = (lo + hi) * 0.5f;
            const float remaining = sign * delta(sign * mid);
            if (remaining > 0 && mid < capacity + viscous * remaining) lo = mid;
            else hi = mid;
        }
        return sign * lo;
    }

    void Simulation::split_axle_torque(int left, int right, float axle_torque)
    {
        // Start with the open split. Limited-slip transfer is solved with the
        // tire forces. A spool uses the mechanical constraint in PhysX.
        for (int i : {left, right})
        {
            wheels[i].net_torque += axle_torque * 0.5f;
            wheels[i].drive_torque += axle_torque * 0.5f;
        }
    }


    void Simulation::apply_drive_torque(float total_torque, float dt)
    {
            if (active_drivetrain() == 2)
            {
                // awd - center diff torque split
                float front_torque = total_torque * spec.torque_split_front;
                float rear_torque  = total_torque * (1.0f - spec.torque_split_front);

                // Compare the two outputs at the centre coupling. With a
                // staggered fitment the axle reductions match nominal road
                // speeds, not wheel rpm. Never use instantaneous loaded radii
                // here: changes of tire deflection should still cause slip.
                const float radius = get_driven_wheel_radius();
                const float front_ratio = cfg.front_wheel_radius / radius;
                const float rear_ratio  = cfg.rear_wheel_radius  / radius;
                const float front_speed = (wheels[front_left].angular_velocity + wheels[front_right].angular_velocity) * 0.5f;
                const float rear_speed  = (wheels[rear_left].angular_velocity + wheels[rear_right].angular_velocity) * 0.5f;
                const float delta = front_ratio * front_speed - rear_ratio * rear_speed;

                // Each wheel receives half its axle torque. Integrate the
                // isolated viscous mode exactly over dt, so the transfer
                // cannot reverse slip or add power even at coarse timesteps.
                auto inverse_inertia = [&](int i) { return 1.0f / PxMax(wheel_moi[i], 0.1f); };
                const float inverse = 0.25f * (
                    PxSqr(front_ratio) * (inverse_inertia(front_left) + inverse_inertia(front_right)) +
                    PxSqr(rear_ratio)  * (inverse_inertia(rear_left)  + inverse_inertia(rear_right)));
                // Opening the active centre clutch leaves the bevel gear
                // differential free. A passive viscous unit stays coupled.
                const bool released = spec.center_release_on_handbrake && input.handbrake > spec.input_deadzone &&
                    body->getLinearVelocity().magnitudeSquared() > PxSqr(5.0f / 3.6f);
                const float transfer = released ? 0.0f : delta * exp_decay(spec.center_diff_coupling * inverse, dt) / (inverse * dt);
                center_slip_rad_s = delta;
                center_transfer_nm = transfer;
                // Transpose the speed mapping for torque. Coupling power at
                // the wheels is -transfer * delta. Keep the preset's open
                // wheel torque split independent of the viscous branch.
                front_torque -= transfer * front_ratio;
                rear_torque  += transfer * rear_ratio;

                split_axle_torque(front_left, front_right, front_torque);
                split_axle_torque(rear_left,  rear_right,  rear_torque);
            }
            else if (active_drivetrain() == 1)
            {
                // fwd
                split_axle_torque(front_left, front_right, total_torque);
            }
            else
            {
                // rwd
                split_axle_torque(rear_left, rear_right, total_torque);
            }
    }


    shaft_step solve_shaft(float initial_engine, float free_engine, float input, float wheel, float twist,
        float ie, float ig, float ratio, float efficiency, float stiffness, float damping, float capacity, float h,
        float inverse_output_inertia)
    {
        // The axle endpoint is its free speed plus h * torque / inertia.
        // Eliminate that impulse from the spring and damper together. A
        // prescribed speed (dyno) has zero inverse output inertia.
        const float feedback = 1.0f + h * inverse_output_inertia * (damping + h * stiffness);
        const float k = stiffness / feedback;
        const float c = damping / feedback;
        // Eliminate the end-of-step twist from the gearbox momentum equation.
        // The clutch impulse J then gives Ieff * input_next = momentum + J.
        // Solve the common speed first. Only slip if the plates cannot carry J.
        const float a = c + h * k;
        const float limit = capacity * h;
        auto solve = [&](float loss_factor)
        {
            const float reflected_step = h * loss_factor / ratio;
            const float effective = ig + reflected_step * a / ratio;
            const float momentum = ig * input + reflected_step * (a * wheel - k * twist);
            const float locked = (ie * free_engine + momentum) / (ie + effective);
            const float required = ie * (free_engine - locked);
            const float impulse = PxClamp(required, -limit, limit);
            const bool sliding = fabsf(required) > limit;
            const float engine = sliding ? free_engine - impulse / ie : locked;
            const float gearbox = sliding ? (momentum + impulse) / effective : locked;
            const float free_relative = gearbox / ratio - wheel;
            const float torque = k * (twist + h * free_relative) + c * free_relative;
            const float relative = gearbox / ratio - (wheel + h * inverse_output_inertia * torque);
            const float angle = twist + h * relative;
            const float power = torque * gearbox / ratio;
            // Friction acts on actual plate slip, not the free acceleration
            // that a locked clutch prevented. Integrate over the two endpoints.
            const float heat = PxMax(0.0f, 0.5f * impulse * ((initial_engine - input) + (engine - gearbox)));
            const float loss = h * (damping * relative * relative + power * (loss_factor - 1.0f));
            return shaft_step{engine, gearbox, angle, torque, heat, loss, impulse};
        };

        // Damping can reverse torque before the spring unwinds. Check power
        // at the solved port so a back-driven gear also dissipates energy.
        const bool driving = (k * twist + c * (input / ratio - wheel)) * (input / ratio) >= 0;
        auto result = solve(driving ? 1.0f / efficiency : efficiency);
        if ((result.torque * (result.input_speed / ratio) >= 0) != driving)
        {
            result = solve(driving ? efficiency : 1.0f / efficiency);
            // At a zero-speed crossing neither one-sided efficiency law
            // may agree with its assumed direction. Use a lossless gear there.
            if ((result.torque * (result.input_speed / ratio) >= 0) == driving)
                result = solve(1.0f);
        }
        return result;
    }


    synchronizer_step solve_synchronizer(float input, float wheel, float inertia, float ratio,
        float efficiency, float capacity, float remaining, float dt, float inverse_output_inertia)
    {
        // Both sides of the cone turn. Refer the selected gear to the
        // input shaft and request just enough torque to match by engagement.
        const float target = ratio * wheel;
        const float gap = target - input;
        // The wheels advance once per outer physics frame. Bound the
        // impulse by the free two-rotor match, otherwise a light axle
        // can overshoot and reverse the cone torque on every frame.
        auto solve = [&](float factor)
        {
            const float response = 1.0f / inertia + ratio * ratio * factor * inverse_output_inertia;
            const float torque = PxClamp(gap / PxMax(remaining / inertia, dt * response), -capacity, capacity);
            const float impulse = torque * dt;
            const float axle = -ratio * torque * factor;
            const float mean_target = target + 0.5f * dt * ratio * axle * inverse_output_inertia;
            const float heat = impulse * (gap - 0.5f * impulse * response);
            const float mesh_loss = impulse * mean_target * (factor - 1.0f);
            return synchronizer_step{input + impulse / inertia, axle, heat + mesh_loss};
        };
        const bool backdrive = gap * target > 0;
        const auto result = solve(backdrive ? 1.0f / efficiency : efficiency);
        // Zero crossing within the frame can reverse mesh power.
        const float mean = target + 0.5f * dt * ratio * result.axle_torque * inverse_output_inertia;
        return (gap * mean > 0) == backdrive ? result : solve(1.0f);
    }


    static float synchronizer_capacity(const car_preset& spec)
    {
        return PxMax(spec.clutch_max_torque * 0.25f, 50.0f);
    }


    void Simulation::integrate_powertrain(float dt)
    {
        const float ratio = is_in_neutral() ? 0.0f : spec.overall_ratio(current_gear);
        const float wheel_speed = get_average_driven_angular_velocity(false);
        // Project wheel inertia through the same differential weights used
        // for shaft speed and axle torque, including a non-centred AWD split.
        const float front = active_drivetrain() == 2 ? spec.torque_split_front : (active_drivetrain() == 1 ? 1.0f : 0.0f);
        float inverse = 0;
        for (int i = 0; i < wheel_count; ++i)
        {
            const float share = 0.5f * (is_front(i) ? front : 1.0f - front);
            inverse += share * share / PxMax(wheel_moi[i], 0.1f);
        }

        // The tire and brake reactions arrive once per PhysX step. Infer
        // their combined acceleration, including any electric assist, by
        // removing the last shaft impulse from the observed speed change.
        // Only the shaft reaction is implicit. PhysX advances the actual wheels.
        bool predict = !dyno.mounted && previous_axle_dt > 0;
#ifdef SPARTAN_VALIDATION_FIXED_SHAFT_SPEED
        predict = false;
#endif
        const float mobility = predict ? inverse : 0.0f;
        const float external = predict ? (wheel_speed - previous_axle_speed) / previous_axle_dt - mobility * driveshaft_torque : 0;
        previous_axle_speed = wheel_speed;
        previous_axle_dt = dyno.mounted ? 0 : dt;
        float axle_speed = wheel_speed;
#ifdef SPARTAN_VALIDATION_SHAFT_WORK
        shaft_output_work = shaft_output_impulse = 0;
#endif
        const float ie = PxMax(spec.engine_inertia, 0.01f), ig = PxMax(spec.driveline_inertia, 0.001f);
        const float efficiency = PxClamp(spec.drivetrain_efficiency, 0.1f, 1.0f);
        const float idle = spec.engine_idle_rpm * PxTwoPi / 60.0f;
        float engine_speed = engine_rpm * PxTwoPi / 60.0f;
        float demand = is_brake_reverse_throttle() ? input.brake : input.throttle;
        if (is_in_reverse()) demand *= spec.reverse_power_ratio;
        const float blip = downshift_blip_timer > 0 ? spec.downshift_blip_amount : 0.0f;
        bool starting = !intake_flooded && (starter_requested || (!engine_running && demand > spec.input_deadzone && fabsf(wheel_speed) < 2));
        starter_engaged = starting && !engine_running;
        const int steps = integration_steps(dt);
        const float h = dt / steps;
        // An automatic clutch lets the engine build torque before taking up
        // load. Only arm from rest in first gear, never reopen after lockup.
        if (current_gear != 2 || is_shifting || parked || demand <= spec.input_deadzone || input.brake > spec.input_deadzone)
            launching = false;
        const float stall = spec.engine_stall_rpm * PxTwoPi / 60;
        // Staging needs a brake hold with an open clutch. Keep the two-pedal
        // line lock independent and disarm on lift, shift or clutch lockup.
        const bool staging = current_gear == 2 && !parked && !is_shifting && clutch == 0 &&
            input.brake > 0.5f && fabsf(wheel_speed) < 1.0f;
        launch_control_active = spec.launch_control_rpm > 0 && spec.tc_enabled && demand > 0.8f &&
            spec.assists.traction_control_level > 0 && !burnout_active && (staging || (launch_control_active && launching));
        if (staging)
            staged_speed = engine_speed;
        else if (!launching || demand < 0.5f)
            staged_speed = 0;
        const float bite = launching ? lerp(stall, idle, demand * demand) : stall;
        const float launch_target = PxMax(idle, PxMin(spec.engine_peak_torque_rpm, 0.5f * spec.engine_redline_rpm) * PxTwoPi / 60);
        // While slipping, meter the automatic clutch to the torque the
        // driven contacts can support. Feed forward the available traction
        // before the slower engine torque controller has to cut combustion.
        float launch_capacity = spec.clutch_max_torque;
        // At the highest settings keep a margin for lateral disturbances.
        // This is a torque budget at the driven patches, not an engine derate.
        const float tc_margin = 1.0f - 0.22f * PxSqr(PxMax(0.0f, (spec.assists.traction_control_level - 0.5f) * 2.0f));
        if (launching && spec.tc_enabled && spec.assists.traction_control_level > 0 && !burnout_active)
        {
            float available = 0;
            const float rolling = PxClamp(body->getLinearVelocity().magnitude() / PxMax(spec.min_slip_speed * 2.0f, 1.0f), 0.0f, 1.0f);
            float slip_fraction = 0;
            for (int i = 0; i < wheel_count; ++i)
            {
                if (!is_driven(i) || !wheels[i].grounded) continue;
                available += wheels[i].peak_force_long * (is_front(i) ? cfg.front_wheel_radius : cfg.rear_wheel_radius);
                // At rest raw slip is singular. Use the contact's relaxed
                // slip until the low-speed solver has blended out.
                const float slip = lerp(wheels[i].slip_ratio, wheels[i].wheel_speed_slip, rolling);
                slip_fraction = PxMax(slip_fraction, slip / PxMax(traction_slip_limit(i), 0.01f));
            }
            if (available > 0)
            {
                // The input shaft has to accelerate as the car moves. Refer
                // both inertias to the axle and request the clutch torque
                // that carries the desired tire force plus rotor acceleration.
                const float radius = get_driven_wheel_radius();
                const float load_inertia = PxMax(cfg.mass * radius * radius, 0.01f);
                const float rotor = ig * ratio * ratio * efficiency;
                const float reduced = rotor * load_inertia / (rotor + load_inertia);
                // Raw wheel speed leads the relaxed tire force. Ease pressure
                // before the tire runs past its peak and the engine cut arrives.
                const float reserve = PxClamp((slip_fraction - 0.5f) * 0.25f, 0.0f, 1.0f);
                const float target = tc_margin * (1.0f - reserve) * lerp(0.8f, 1.0f, rolling) * available;
                // Dampen the winding mode at the slipping plates. Feeding the
                // delayed engine cut straight back into clutch pressure used
                // to unload the shaft completely on each TC intervention.
                const float winding = gearbox_input_angular_velocity / ratio - wheel_speed;
                const float damping = PxMax(2.0f * sqrtf(spec.driveshaft_stiffness * reduced) - spec.driveshaft_damping, 0.0f);
                const float command = target * (1.0f + rotor / load_inertia) - damping * winding;
                const float limit = PxMax(command, 0.0f) / PxMax(fabsf(ratio) * efficiency, 0.01f);
                // Launch control owns the clutch. The assist level only
                // blends the metering of an ordinary start.
                const float authority = launch_control_active ? 1.0f : PxClamp(spec.assists.traction_control_level, 0.0f, 1.0f);
                launch_capacity = lerp(launch_capacity, PxMin(launch_capacity, limit), authority);
            }
        }

        matching_upshift = matching_upshift && ratio > 0 && !launching && !burnout_active && clutch > 0 &&
            input.brake <= spec.input_deadzone && !parked && wheel_speed > 0 &&
            demand > spec.input_deadzone && engine_running && engine_speed > gearbox_input_angular_velocity;
        float plate_limit = spec.clutch_max_torque * clutch;
        if (matching_upshift)
        {
            // Request the torque available after lockup. While the clutch
            // slips only the input rotor winds the shaft. Damp that mode
            // with clutch pressure as the stored twist unwinds.
            const float target = predict_crank_torque(wheel_speed * ratio * 60.0f / PxTwoPi, demand, boost_pressure);
            const float rotor = ig * ratio * ratio * efficiency;
            const float load = PxMax(cfg.mass * PxSqr(get_driven_wheel_radius()), 0.01f);
            const float critical = 2.0f * sqrtf(spec.driveshaft_stiffness * rotor * load / (rotor + load));
            const float winding = gearbox_input_angular_velocity / ratio - wheel_speed;
            const float trim = PxMax(critical - spec.driveshaft_damping, 0.0f) * winding / (ratio * efficiency);
            // Allow the plates to transmit the crank's angular momentum as
            // revs fall. Limiting a power shift to the new steady torque
            // forced an unnecessary ignition cut during synchronization.
            // Fade the extra plate pressure on light-pedal automatic shifts.
            // The shaft solve still applies equal and opposite clutch impulses.
            const float impulse = ie * (engine_speed - gearbox_input_angular_velocity);
            const float transfer = (power_shift ? demand : 1.0f) * impulse / PxMax(spec.shift_time, dt);
            plate_limit = PxClamp(target + transfer - trim, 0.0f, plate_limit);
        }

        // Electronic anti-jerk control for TC-equipped powertrains. Trim
        // combustion only on positive wind-up after engagement.
        float torque_trim = 0;
        float traction_limit = FLT_MAX;
        if (spec.tc_enabled && spec.assists.traction_control_level > 0 && ratio > 0 && (clutch > 0.95f || matching_upshift) &&
            !launching && (!is_shifting || matching_upshift) && !burnout_active && demand > spec.input_deadzone)
        {
            const float input_inertia = (ie + ig) * ratio * ratio;
            const float output_inertia = cfg.mass * PxSqr(get_driven_wheel_radius());
            const float reduced = input_inertia * output_inertia / PxMax(input_inertia + output_inertia, 0.001f);
            const float critical = 2.0f * sqrtf(spec.driveshaft_stiffness * reduced);
            const float damping = PxMax(0.3f * critical - spec.driveshaft_damping, 0.0f);
            const float winding = PxMax(gearbox_input_angular_velocity / ratio - wheel_speed, 0.0f);
            torque_trim = damping * winding * spec.assists.traction_control_level / (ratio * efficiency);

            // Feed forward the tire controller's force estimate before relaxed
            // slip catches up. Reserve grip already carrying lateral load.
            float contact_torque = 0, force = 0, driven_inertia = 0;
            for (int i = 0; i < wheel_count; ++i)
            {
                const auto& w = wheels[i];
                if (!is_driven(i) || !w.grounded || w.peak_force_lat <= 0) continue;
                const float reserve = sqrtf(PxMax(1.0f - PxSqr(w.lateral_force / w.peak_force_lat), 0.0f));
                const float longitudinal = tc_margin * PxMin(assisted_actuators.traction_force[i], w.peak_force_long * reserve);
                contact_torque += longitudinal * w.effective_radius;
                force += longitudinal;
                driven_inertia += wheel_moi[i];
            }
            // With loaded driven tires, zero longitudinal reserve is a
            // valid limit. Only skip prediction when there is no contact.
            if (driven_inertia > 0)
            {
                const float alpha = force / (cfg.mass * get_driven_wheel_radius());
                // The motor acts at gearbox output. Use its last delivered torque.
                contact_torque -= PxMax(motor_torque, 0.0f) * spec.final_drive * efficiency;
                traction_limit = PxMax(0.0f, traction_crank_torque(contact_torque, driven_inertia, alpha, ie + ig, ratio, efficiency));
                if (matching_upshift)
                {
                    const float limit = PxMax(0.0f, traction_limit - ie * ratio * alpha);
                    plate_limit = lerp(plate_limit, PxMin(plate_limit, limit), PxClamp(spec.assists.traction_control_level, 0.0f, 1.0f));
                }
            }
        }
        const float nitrous_flow = nitrous_requested ? effects.nitrous_flow : 0.0f;
        float shaft_sum = 0, combustion_sum = 0, net_sum = 0, demand_sum = 0;
        float drag_sum = 0, pumping_sum = 0, exhaust_sum = 0, tc_cut_sum = 0;
        float clutch_impulse = 0.0f;
        PxVec3 shaking_force(0), rocking_moment(0);
        // A parked display car can settle and sleep. The stand still runs the
        // crank and clutch even though the rigid bodies are disabled.
        const bool reciprocating = !spec.engine_rotary && (!parked || dyno.mounted);
        const bool mounted_pistons = reciprocating && multibody.engine_block && !dyno.mounted;
        float spin_change = 0, spin_sum = 0;
        cylinder_torque = cylinder_pressure = piston_friction_torque = piston_side_load = 0.0f;
        float initial_engine_speed = engine_speed, initial_gearbox_speed = gearbox_input_angular_velocity;
        for (int j = 0; j < steps; ++j)
        {
            float rpm = engine_speed * 60.0f / PxTwoPi;
            if (engine_running && (rpm < spec.engine_stall_rpm || intake_flooded)) engine_running = false;
            if (!engine_running && !intake_flooded && rpm > spec.engine_idle_rpm * 0.7f) engine_running = true;
            // Published torque already includes steady boost and engine friction.
            // Recover gross torque before applying transient boost and demand;
            // never boost an already boosted net curve a second time.
            const float friction = mechanical_loss(spec, engine_speed);
            const float full_load = gross_torque(spec, base_spec, rpm, friction);
            const float charge = charge_density_ratio(spec, boost_pressure);
            // the limiter cuts fuel at redline and restores it with hysteresis, like a real ecu
            if (rpm >= spec.engine_redline_rpm) rev_limiter_active = true;
            else if (rpm < spec.engine_redline_rpm - 200.0f) rev_limiter_active = false;
            // The blip only has to bring the engine up to the lower gear's speed. Held for its whole timer it
            // kept pushing through the closed clutch and cancelled most of the rear brake force on every downshift.
            // With the clutch open for a shift the driver is off the throttle until the engine has come down to the
            // next gear's speed. Held open it flared into the limiter and sat on the fuel cut for the whole shift.
            const bool shift_lift = is_shifting && !power_shift && fabsf(ratio) > 0.001f && engine_speed > gearbox_input_angular_velocity;
            float step_demand = shift_lift ? 0.0f : (engine_speed < gearbox_input_angular_velocity ? PxMax(demand, blip) : demand);
            const float pumping = pumping_torque(spec, engine_speed, ambient_pressure);
            const float drag = friction + engine_oil_loss(engine_speed, spec);
            if (launch_control_active && (staging || launching))
            {
                // Regulate crank torque against plate load, friction and throttle-dependent pumping.
                // Let revs fall toward the ordinary launch speed as the shafts
                // synchronize. Holding the staged speed only heats the plates.
                const float staged = spec.launch_control_rpm * PxTwoPi / 60;
                const float sync = staging ? 0.0f : PxClamp(gearbox_input_angular_velocity / PxMax(engine_speed, 1.0f), 0.0f, 1.0f);
                const float target = lerp(staged, PxMin(launch_target, staged), sync);
                const float gross = full_load * charge * assisted_actuators.engine_torque_scale;
                const float load = staging ? 0.0f : PxMin(clutch * spec.clutch_max_torque, launch_capacity);
                const float budget = load + drag + pumping + (target - engine_speed) * ie * 25.0f;
                step_demand = PxMin(step_demand, PxMax(budget, 0.0f) / PxMax(gross + pumping, 1.0f));
            }
            else if (launching && launch_capacity < spec.clutch_max_torque && engine_speed > gearbox_input_angular_velocity)
            {
                // Continue through the last idle-speed band of slip. Dropping
                // the governor there repeatedly opened the throttle as the
                // shaft caught up, keeping the plates sliding until upshift.
                // Pressure and available grip both limit transmitted torque.
                const float load = PxMin(clutch * spec.clutch_max_torque, launch_capacity);
                const float budget = load + drag + pumping + (launch_target - engine_speed) * ie * spec.engine_rpm_smoothing;
                const float gross = full_load * charge * assisted_actuators.engine_torque_scale;
                const float requested = step_demand;
                step_demand = PxMin(step_demand, PxMax(budget, 0.0f) / PxMax(gross + pumping, 1.0f));
                if (load == launch_capacity) tc_cut_sum += requested - step_demand;
            }
            if (matching_downshift)
            {
                const float gross = full_load * charge * assisted_actuators.engine_torque_scale;
                const float target = ratio * wheel_speed;
                const float torque = (ie * (target - engine_speed) + ig * (target - gearbox_input_angular_velocity))
                    / PxMax(shift_timer, h);
                step_demand = PxMax(step_demand, PxClamp((torque + drag + pumping) / PxMax(gross + pumping, 1.0f), 0.0f, 1.0f));
            }
            if (traction_limit < FLT_MAX)
            {
                const float scale = assisted_actuators.engine_torque_scale;
                const float gross = full_load * charge * scale;
                const float limit = (traction_limit + drag + pumping) / PxMax(gross + pumping, 1.0f);
                // Feedback and prediction share the driver's maximum TC authority.
                const float level = PxClamp(spec.assists.traction_control_level, 0.0f, 1.0f);
                const float remaining = PxClamp((spec.tc_power_reduction * level - tc_feedback) / PxMax(1.0f - tc_feedback, 0.001f), 0.0f, 1.0f);
                const float cut = PxMin(level * PxMax(step_demand - limit, 0.0f), step_demand * remaining);
                step_demand -= cut;
                tc_cut_sum += cut;
            }
            if (!matching_upshift && torque_trim > 0)
            {
                const float gross = full_load * charge;
                step_demand = PxMax(step_demand - torque_trim / PxMax(gross, 1.0f), 0.0f);
            }
            float upshift_capacity = spec.clutch_max_torque;
            float ignition = 1.0f;
            // On a manual gearbox the automated driver feeds the pedal
            // back in as the clutch closes. Reserve plate torque to slow
            // the crank on the clutch engagement time scale.
            if (matching_upshift && !power_shift)
            {
                const float slip = engine_speed - gearbox_input_angular_velocity;
                const float gross = full_load * charge * assisted_actuators.engine_torque_scale;
                const float budget = plate_limit + drag + pumping - ie * slip * spec.clutch_engagement_rate;
                step_demand = PxMin(step_demand, PxMax(budget, 0.0f) / PxMax(gross + pumping, 1.0f));
                upshift_capacity = plate_limit;
            }
            else if (matching_upshift)
            {
                // Power shifts reduce firing torque with the throttle open.
                const float slip = engine_speed - gearbox_input_angular_velocity;
                const float remaining = PxMax(shift_timer - j * h, h);
                const float inertia_torque = ie * slip / remaining;
                const float gross = full_load * charge * step_demand * assisted_actuators.engine_torque_scale;
                const float losses = drag + (1 - step_demand) * pumping;
                upshift_capacity = PxMin(plate_limit, PxMax(gross - losses + inertia_torque, 0.0f));
                if (gross > 0)
                    ignition = PxClamp((upshift_capacity + losses - inertia_torque) / gross, 0.0f, 1.0f);
            }
            demand_sum += step_demand;
            const bool firing = engine_running && !rev_limiter_active;
            float combustion = firing ? full_load * charge * step_demand * assisted_actuators.engine_torque_scale * ignition : 0;
            // Exhaust drives the turbine. A held pedal cannot keep it
            // spooling through a shift lift, limiter cut or stopped engine.
            // Belt-driven compressors follow the bypass and shaft speed.
            const float firing_load = firing ? step_demand * assisted_actuators.engine_torque_scale * ignition : 0.0f;
            exhaust_sum += firing_load;
            if (spec.turbo_enabled || boost_pressure > 0.0f)
                update_boost(spec.forced_induction > 0 ? step_demand : firing_load, rpm, h);
            // Feed forward the warm shaft losses. Pure speed feedback
            // otherwise needs a permanent idle underspeed to carry them.
            const float idle_request = drag + (idle - engine_speed) * ie * spec.engine_rpm_smoothing - combustion;
            const float idle_torque = firing ? PxClamp(idle_request, 0.0f, spec.engine_peak_torque * 0.35f) : 0;
            float starter = starting && rpm < spec.engine_idle_rpm ? spec.starter_torque : 0;
            nitrous_delivery = 0.0f;
            if (engine_running && !rev_limiter_active && !is_shifting && current_gear >= 2 && demand > 0.85f && rpm > 2500.0f)
            {
                // Meter gas on the same substep as combustion; limiter and traction cuts also stop injection.
                nitrous_delivery = PxMin(nitrous_flow * PxClamp(assisted_actuators.engine_torque_scale, 0.0f, 1.0f), condition.nitrous_kg / h);
                condition.nitrous_kg = PxMax(0.0f, condition.nitrous_kg - nitrous_delivery * h);
                combustion += nitrous_delivery * 1500000.0f / PxMax(engine_speed, 100.0f);
            }
            const float pumping_loss = (1 - step_demand) * pumping;
            drag_sum += drag;
            pumping_sum += pumping_loss;
            const float losses = drag + pumping_loss;
            net_sum += combustion + idle_torque - losses;
            const float initial_speed = engine_speed;
            // The map supplies cycle-average work to the cylinders. Resolve that work
            // at the actual crank angle before solving the clutch, keeping the ECU
            // and dyno channels on their existing mean-torque convention.
            float crank_inertia = ie;
            float crank_torque = combustion + idle_torque + starter - losses;
            if (reciprocating)
            {
                const float filling = charge * (0.25f + 0.75f * step_demand);
                const float external_nm = starter - (drag - friction) - pumping_loss - previous_clutch_torque;
                const auto pulse = engine.evaluate(crank_cycle, engine_speed, h, combustion + idle_torque, friction, filling,
                    external_nm, full_load * charge, charge);
                drag_sum += pulse.mean_friction - friction;
                net_sum -= pulse.mean_friction - friction;
                crank_inertia = pulse.inertia;
                crank_torque = pulse.gas_torque + pulse.inertia_torque + starter - pulse.friction_torque -
                    (drag - friction) - pumping_loss;
                cylinder_torque = pulse.gas_torque;
                cylinder_pressure = pulse.pressure_pa;
                piston_friction_torque = pulse.ring_friction + pulse.skirt_friction;
                piston_side_load = pulse.side_load_n;
            }
            engine_speed = PxMax(0.0f, engine_speed + h * crank_torque / crank_inertia);
            combustion_sum += combustion + idle_torque;
            bool connected = fabsf(ratio) > 0.001f && (!is_shifting || power_shift);
            // Launch/anti-stall clutch controller modulates capacity, not RPM.
            if (launching && gearbox_input_angular_velocity >= engine_speed - idle * 0.05f && gearbox_input_angular_velocity > idle)
                launching = false;
            const float launch = PxClamp((engine_speed - (launching ? bite : stall)) / PxMax(idle * 0.6f, 1.0f), 0.0f, 1.0f);
            float capacity = connected ? PxMin(upshift_capacity, spec.clutch_max_torque * clutch * launch) : 0;
            if (launching)
            {
                // Plate pressure is already in capacity. Keep the independent
                // traction ceiling until lock, even as the speed gap closes.
                capacity = PxMin(capacity, launch_capacity);
                // The automated driver can ease the clutch even on a car
                // without traction control. Let the flywheel give up speed,
                // then unload the plates as revs fall below the release rpm.
                // Fade this correction out again as the shafts synchronize.
                if (staged_speed > idle)
                {
#ifdef SPARTAN_VALIDATION_LEGACY_LAUNCH_CLUTCH
                    const float relief = spec.tc_enabled ? spec.assists.traction_control_level : 0.0f;
                    const float floor_speed = 0.5f * (staged_speed + idle);
#else
                    const float relief = burnout_active ? 0.0f : PxClamp((staged_speed - engine_speed) / idle, 0.0f, 1.0f);
                    const float floor_speed = PxMin(staged_speed, launch_target);
#endif
                    const float sync = PxClamp((engine_speed - gearbox_input_angular_velocity) / idle, 0.0f, 1.0f);
                    const float sustainable = PxMax(0.0f, combustion - losses + ie * spec.engine_rpm_smoothing * (engine_speed - floor_speed));
                    capacity = lerp(capacity, PxMin(capacity, sustainable), sync * relief);
#ifndef SPARTAN_VALIDATION_LEGACY_LAUNCH_CLUTCH
                    // At full pedal after staging, easing the clutch only
                    // after revs fall loses boost before the driver reacts.
                    // Feed forward the net torque and allow the flywheel to
                    // give up excess speed over roughly 80 ms. The clutch
                    // still has to dissipate the slip energy until lockup.
                    if (!burnout_active && spec.turbo_enabled && spec.forced_induction == 0 && demand > 0.8f)
                    {
                        const float limit = combustion - losses + 12.0f * ie * (engine_speed - floor_speed);
                        capacity = PxMin(capacity, PxMax(0.0f, limit));
                    }
#endif
                }
            }
            float shaft_torque = 0;
            previous_clutch_torque = 0.0f;
            if (connected)
            {
                // While selecting a lower ratio under power, accelerate
                // both rotors with the engine. No spring or damper reaction
                // reaches the wheels until the input speed matches.
                const float stiffness = matching_downshift ? 0.0f : PxMax(spec.driveshaft_stiffness, 1.0f);
                const float damping = matching_downshift ? 0.0f : PxMax(spec.driveshaft_damping, 0.0f);
                const float free_axle_speed = axle_speed + h * external;
                const auto solved = solve_shaft(initial_speed, engine_speed, gearbox_input_angular_velocity,
                    free_axle_speed, driveshaft_twist, crank_inertia, ig, ratio, efficiency, stiffness, damping, capacity, h, mobility);
                clutch_impulse += solved.clutch_impulse;
                previous_clutch_torque = solved.clutch_impulse / h;
                axle_speed = free_axle_speed + h * mobility * solved.torque;
#ifdef SPARTAN_VALIDATION_SHAFT_WORK
                // Integrate only work delivered through the elastic shaft.
                // The synchronizer and electric motor use separate ports.
                const double impulse = static_cast<double>(h) * solved.torque;
                shaft_output_impulse += impulse;
                shaft_output_work += impulse * axle_speed;
#endif
                engine_speed = solved.engine_speed;
                gearbox_input_angular_velocity = solved.input_speed;
                driveshaft_twist = matching_downshift ? 0.0f : solved.twist;
                if (matching_downshift && gearbox_input_angular_velocity >= wheel_speed * ratio)
                    matching_downshift = false;
                if (engine_speed <= gearbox_input_angular_velocity)
                    matching_upshift = false;
                shaft_torque = solved.torque;
                clutch_heat_j += solved.clutch_heat;
                gearbox_loss_j += solved.gearbox_loss;
            }
            else
            {
                // Disengaging the gear dissipates residual synchronizer/shaft
                // energy; record it instead of silently erasing the state.
                gearbox_loss_j += 0.5f * spec.driveshaft_stiffness * driveshaft_twist * driveshaft_twist;
                driveshaft_twist = 0;
                const float before = gearbox_input_angular_velocity;
                gearbox_input_angular_velocity /= 1 + h * spec.bearing_friction;
                gearbox_loss_j += 0.5f * ig * (before - gearbox_input_angular_velocity) * (before + gearbox_input_angular_velocity);
            }
            if (mounted_pistons)
            {
                const auto load = engine.reaction(crank_cycle, initial_speed, engine_speed, h);
                shaking_force += load.force;
                rocking_moment += load.moment;
                spin_change += load.spin_change;
                spin_sum += load.mean_spin;
            }
            crank_cycle = fmodf(crank_cycle + 0.5f * (initial_speed + engine_speed) * h, 2.0f * PxTwoPi);
            if (crank_cycle < 0.0f) crank_cycle += 2.0f * PxTwoPi;
            shaft_sum += shaft_torque;
        }
        if (is_shifting && !power_shift && fabsf(ratio) > 0.001f)
        {
            const float capacity = synchronizer_capacity(spec);
            const auto sync = solve_synchronizer(gearbox_input_angular_velocity, wheel_speed, ig, ratio,
                efficiency, capacity, shift_timer, dt, inverse);
            gearbox_input_angular_velocity = sync.input_speed;
            shaft_sum = sync.axle_torque * steps;
            gearbox_loss_j += sync.loss;

            // A saturated cone can need more time than the selector timer.
            // Re-evaluate after each wheel update as road forces can change
            // the target during the shift.
            if (shift_timer <= dt && fabsf(ratio * wheel_speed - sync.input_speed) * ig > capacity * dt)
                shift_timer = 2 * dt;
        }
        engine_rpm = engine_speed * 60 / PxTwoPi;

        // Report both sensor feedback and predictive throttle intervention.
        // Only feedback carries over to the next controller sample.
        tc_reduction = tc_feedback + (1.0f - tc_feedback) * tc_cut_sum / PxMax(demand_sum + tc_cut_sum, 0.001f);
        tc_active = tc_reduction > 0.001f;
        engine_demand = demand_sum / steps;
        engine_output_torque = combustion_sum / steps;
        engine_net_output_torque = net_sum / steps;
        engine_drag_torque = drag_sum / steps;
        engine_pumping_torque = pumping_sum / steps;
        exhaust_load = exhaust_sum / steps;
        driveshaft_torque = shaft_sum / steps;
        float motor_speed = wheel_speed * spec.final_drive;
        float thermal_limit = PxClamp((spec.battery_cutoff_temp - battery.temperature) / (spec.battery_cutoff_temp - spec.battery_derate_temp), 0.0f, 1.0f);
        float target = is_in_forward_gear() ? get_electric_motor_torque(angular_velocity_to_rpm(fabsf(motor_speed)), input.throttle) * assisted_actuators.engine_torque_scale * thermal_limit : 0;
        // Regen is a brake request. Do not carry its negative torque into
        // the motor response filter when the driver gets back on the gas.
        motor_torque = demand > spec.input_deadzone ? lerp(PxMax(motor_torque, 0.0f), target, exp_decay(spec.electric_torque_response, dt)) : 0;
        motor_torque = PxMin(motor_torque, target);
        regen_axle_torque = 0;
        if (spec.electric_enabled && is_in_forward_gear() && input.brake > 0 && input.throttle <= spec.input_deadzone && fabsf(motor_speed) > 10 && angular_velocity_to_rpm(fabsf(motor_speed)) < spec.electric_motor_max_rpm && !burnout_active)
        {
            float abs_scale = 1;
            for (int i = 0; i < wheel_count; ++i) if (is_driven(i)) abs_scale = PxMin(abs_scale, abs_active[i] ? 0.0f : assisted_actuators.brake_torque_scale[i]);
            const float front_demand = cfg.front_wheel_radius * input.brake * spec.brake_bias_front;
            const float rear_demand = cfg.rear_wheel_radius * spec.rear_brake_pressure(input.brake) * (1 - spec.brake_bias_front);
            // The first axle to exhaust its requested brake torque caps
            // regeneration. The mechanical centre split also applies on lift.
            const float front_share = active_drivetrain() == 2 ? spec.torque_split_front : (active_drivetrain() == 1 ? 1.0f : 0.0f);
            float demand_axle = front_demand + rear_demand;
            if (front_share > 0) demand_axle = PxMin(demand_axle, front_demand / front_share);
            if (front_share < 1) demand_axle = PxMin(demand_axle, rear_demand / (1 - front_share));
            demand_axle *= spec.brake_force;
            float regen = PxMin(spec.regen_power_kw * 1000 / fabsf(motor_speed), demand_axle * efficiency / spec.final_drive);
            motor_torque = -copysignf(PxMin(regen, spec.electric_motor_torque) * abs_scale * thermal_limit, motor_speed);
        }
        float requested_power = motor_torque * motor_speed;
        float delivered = integrate_hybrid(spec, battery, requested_power, dt, environment_enabled ? ambient_temperature : spec.brake_ambient_temp, sample_curve(spec.motor_efficiency_rpm, spec.motor_efficiency_value, spec.motor_efficiency_count, angular_velocity_to_rpm(fabsf(motor_speed)), spec.motor_efficiency));
        if (fabsf(motor_speed) > 0.01f) motor_torque = delivered / motor_speed;
        else if (battery.energy_j <= 0) motor_torque = 0;
        // driveline losses shrink the torque the motor delivers, but in regen the wheels have to supply them as well
        float electric_axle = motor_torque * spec.final_drive * (motor_torque * motor_speed < 0 ? 1.0f / efficiency : efficiency);
        if (electric_axle * wheel_speed < 0) regen_axle_torque = fabsf(electric_axle);
        axle_drive_torque = driveshaft_torque + electric_axle;
        engine_brake_torque = driveshaft_torque * wheel_speed < 0 ? fabsf(driveshaft_torque) : 0;
        // React crank acceleration and clutch load on the block. Only the mounts
        // transmit these to the shell. The equal clutch impulse goes to the gearbox
        // casing, which is still rigidly attached to the chassis.
        PxRigidDynamic* block = multibody.engine_block ? multibody.engine_block : body;
        const PxTransform block_pose = block->getGlobalPose();
        const PxVec3 crank = PxVec3(spec.engine_crank_axis_x, spec.engine_crank_axis_y, spec.engine_crank_axis_z).getNormalized();
        const PxVec3 axis = block_pose.q.rotate(crank);
        const PxVec3 clutch_reaction = axis * (clutch_impulse / dt);
        const float inverse_steps = 1.0f / static_cast<float>(steps);
        const float change = mounted_pistons ? spin_change : ie * (engine_speed - initial_engine_speed);
        const float spin = mounted_pistons ? spin_sum * inverse_steps : 0.5f * ie * (engine_speed + initial_engine_speed);
        safe_add_torque(block, rotor_reaction(axis, block->getAngularVelocity(), change / dt, spin)
            - clutch_reaction + block_pose.q.rotate(rocking_moment * inverse_steps));
        if (!shaking_force.isZero())
            safe_add_force_at_pos(block, block_pose.q.rotate(shaking_force * inverse_steps), block_pose.p);
        safe_add_torque(body, clutch_reaction + rotor_reaction(body->getGlobalPose().q.rotate(crank), body->getAngularVelocity(),
            ig * (gearbox_input_angular_velocity - initial_gearbox_speed) / dt,
            0.5f * ig * (gearbox_input_angular_velocity + initial_gearbox_speed)));
        apply_drive_torque(axle_drive_torque, dt);
        // Staggered centre gearing also reacts against the transfer case.
        float reaction = -axle_drive_torque;
        if (active_drivetrain() == 2)
        {
            reaction = 0;
            for (const auto& wheel : wheels) reaction -= wheel.drive_torque;
        }
        safe_add_torque(body, body->getGlobalPose().q.rotate(PxVec3(1, 0, 0)) * reaction);
    }


    float Simulation::brake_torque_sign(int wheel_index)
    {
            const wheel& wheel_state = wheels[wheel_index];
            if (fabsf(wheel_state.angular_velocity) > 0.1f)
            {
                return wheel_state.angular_velocity > 0.0f ? -1.0f : 1.0f;
            }

            PxRigidDynamic* wheel_actor = multibody.corners[wheel_index].wheel_body;
            if (!wheel_actor || !wheel_state.grounded)
            {
                return 0.0f;
            }

            PxVec3 wheel_axis = wheel_actor->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f));
            PxVec3 wheel_forward = wheel_axis.cross(wheel_state.contact_normal);
            if (wheel_forward.normalize() < 1e-4f)
            {
                return 0.0f;
            }
            float longitudinal_speed = tire_road_velocity(wheel_index).dot(wheel_forward);
            return fabsf(longitudinal_speed) > 0.05f ? (longitudinal_speed > 0.0f ? -1.0f : 1.0f) : 0.0f;
    }


    void Simulation::apply_service_brakes(float forward_speed_ms, float dt)
    {
            if (input.brake <= spec.input_deadzone)
            {
                clear_abs_state();
                reverse_request_timer = 0.0f;
                return;
            }

            // in automatic reverse the brake pedal is the reverse throttle, apply_drivetrain already routed the drive torque
            if (is_brake_reverse_throttle())
            {
                clear_abs_state();
                reverse_request_timer = 0.0f;
                return;
            }

            // require true near-stop, forward-only gate was engaging reverse mid-spin
            float body_speed_ms = body ? body->getLinearVelocity().magnitude() : fabsf(forward_speed_ms);
            bool reverse_conditions_met = !manual_shifting && !braking_to_stop
                && body_speed_ms < 1.0f
                && fabsf(forward_speed_ms) < 0.5f
                && input.brake > 0.8f
                && input.throttle < spec.input_deadzone
                && is_in_forward_gear()
                && !is_shifting;
            // dwell on the request, reaching for the throttle to hold a line lock lands the brake first
            // and a single frame of that used to drop the car straight into reverse
            reverse_request_timer = reverse_conditions_met ? reverse_request_timer + dt : 0.0f;
            bool reverse_requested = reverse_request_timer >= 0.25f;
            if (reverse_requested)
            {
                clear_abs_state();
                set_active_gear(0);
                is_shifting  = true;
                shift_timer  = spec.shift_time * 2.0f;
                return;
            }

            // line lock sends the whole circuit to the front so the held axle can out grip the driven one
            float bias_front = burnout_active ? 1.0f : spec.brake_bias_front;
            float front_t = spec.brake_force * cfg.front_wheel_radius * input.brake * bias_front * 0.5f;
            float rear_t  = burnout_active ? 0.0f : spec.brake_force * cfg.rear_wheel_radius * spec.rear_brake_pressure(input.brake) * (1.0f - spec.brake_bias_front) * 0.5f;

            for (int i = 0; i < wheel_count; i++)
            {
                float t = is_front(i) ? front_t : rear_t;

                float brake_efficiency = get_brake_efficiency(wheels[i].brake_temp);
                t *= brake_efficiency * assisted_actuators.brake_torque_scale[i];
                if (is_driven(i))
                {
                    const float share = active_drivetrain() == 2 ? (is_front(i) ? spec.torque_split_front : 1 - spec.torque_split_front) : 1.0f;
                    t = PxMax(t - regen_axle_torque * share * 0.5f, 0.0f);
                }
                wheels[i].brake_torque = t;

                wheels[i].net_torque += brake_torque_sign(i) * t;
            }
    }


    void Simulation::apply_drivetrain(float forward_speed_kmh, float dt)
    {
            float forward_speed_ms = forward_speed_kmh / 3.6f;

            update_burnout(forward_speed_ms);
            update_automatic_gearbox(dt, input.throttle, forward_speed_ms);
            bool traction_requested = input.throttle > spec.input_deadzone && is_in_forward_gear();
            // abs must not pulse the held front wheels out of a line lock
            bool braking_requested = input.brake > spec.input_deadzone && !is_brake_reverse_throttle() && !burnout_active && fabsf(forward_speed_kmh) > spec.braking_speed_threshold;
            update_assist_controller(traction_requested, braking_requested, dt);

            if (downshift_blip_timer > 0.0f)
            {
                downshift_blip_timer = PxMax(downshift_blip_timer - dt, 0.0f);
            }

            const bool clutch_open = clutch < 0.25f;
            if (matching_downshift && (!engine_running || rev_limiter_active || parked ||
                input_target.handbrake > spec.input_deadzone || input_target.brake > spec.input_deadzone))
            {
                // A brake request cancels the powered blip. Keep the clutch
                // open while the cone finishes matching the input rotor.
                // Engaging it immediately sends the mismatch through the tires.
                // The new ratio has not engaged. Prefer the closest viable
                // ratio to avoid making the wheels supply the remaining blip.
                // A locked axle cannot be used as a road speed reference.
                const float road = PxMax(forward_speed_ms, 0.0f) / get_driven_wheel_radius();
                const float output = road * spec.output_ratio(current_gear);
                float mismatch = fabsf(output * spec.gear_ratios[current_gear] - gearbox_input_angular_velocity);
                for (int g = current_gear + 1; g < spec.gear_count; ++g)
                {
                    const float speed = road * spec.output_ratio(g) * spec.gear_ratios[g];
                    if (angular_velocity_to_rpm(speed) < spec.engine_idle_rpm) break;
                    const float delta = fabsf(speed - gearbox_input_angular_velocity);
                    if (delta < mismatch)
                    {
                        mismatch = delta;
                        current_gear = g;
                    }
                }
                const float impulse = spec.driveline_inertia * mismatch;
                shift_timer = PxMax(shift_timer, impulse / synchronizer_capacity(spec));
                matching_downshift = false;
                power_shift = false;
                is_shifting = true;
                downshift_blip_timer = 0.0f;
            }
            if (is_shifting && !power_shift)
            {
                clutch = 0.0f;
            }
            else if (is_in_neutral() || parked ||
                (current_gear == 2 && input.brake > 0.5f && !burnout_active && body->getLinearVelocity().magnitudeSquared() < 1.0f) ||
                (is_driven(rear_left) && input.handbrake > spec.input_deadzone && input_target.throttle <= spec.input_deadzone))
            {
                // At a brake-held start the driver can bring the engine up
                // before releasing the clutch. Also clutch in during a lift
                // and handbrake turn to avoid stalling on the locked axle.
                clutch = 0.0f;
            }
            else
            {
                float drive_input = is_brake_reverse_throttle() ? input.brake : input.throttle;
                float clutch_target = fabsf(forward_speed_ms) < 2.0f && drive_input <= spec.input_deadzone ? 0.0f : 1.0f;
                clutch = lerp(clutch, clutch_target, exp_decay(spec.clutch_engagement_rate, dt));
            }

            // ABS must also release engine drag through the clutch. Caliper
            // modulation alone cannot unlock an axle braked by the engine.
            if (input.brake > 0.05f && input.throttle <= spec.input_deadzone)
                for (int i = 0; i < wheel_count; ++i) if (is_driven(i) && abs_active[i]) clutch = 0;
            if (clutch_open && current_gear == 2 && fabsf(get_average_driven_angular_velocity(false)) < 1.0f)
                launching = true;
            integrate_powertrain(dt);
            apply_service_brakes(forward_speed_ms, dt);
            for (int i = 0; i < wheel_count; ++i)
            {
                float& torque = assisted_actuators.stability_brake_torque[i];
                torque = PxMax(torque * assisted_actuators.brake_torque_scale[i], -wheels[i].brake_torque);
                if (fabsf(torque) > 0.01f) assisted_actuators.stability_active = true;
                wheels[i].brake_torque += torque;
                wheels[i].net_torque += brake_torque_sign(i) * torque;
            }
    }


    float Simulation::get_effective_wheel_radius(int wheel_index, float tire_load)
    {
            float raw_radius = cfg.wheel_radius_for(wheel_index);
            float radius = std::isfinite(raw_radius) && raw_radius > 0.0f ? PxMax(raw_radius, 0.05f) : 0.34f;
            radius -= tread_loss(wheels[wheel_index].wear_at(wheels[wheel_index].tread_phase));
            const float stiffness = loaded_tire_stiffness(spec, wheels[wheel_index].pressure_bar);
            return tire_rolling_radius(radius, tire_load, spec.load_reference, stiffness, spec.tire_vertical_stiffness, spec.tire_rim_radius);
    }


    void Simulation::update_handbrake()
    {
            // The wheel bearing receives the combined caliper capacity
            // once in apply_tire_forces, after both brake requests.
            // Empty cars hold every wheel without using the brake pedal, which
            // doubles as reverse throttle. Driven cars retain rear-only handbraking.
            for (int i = 0; i < wheel_count; ++i)
            {
                if (!parked && is_front(i)) continue;
                wheels[i].brake_torque += spec.handbrake_torque * input.handbrake;
            }
    }


    void Simulation::update_tire_condition()
    {
            for (int i = 0; i < wheel_count; i++)
            {
                wheel& w = wheels[i];
                w.pressure_bar = hot_tire_pressure(spec, i, w.thermal.core, w.damage, ambient_pressure / 100000.0f);
                const auto condition = get_tire_condition_modifiers(w.thermal.contact_average(w.tread_phase), w.thermal.core, w.wear_at(w.tread_phase), w.tire_load, w.pressure_bar);
                w.condition_grip = condition.peak_grip * (1.0f - 0.8f * w.damage);
                w.condition_stiffness = condition.stiffness;
                w.condition_relaxation = condition.relaxation;
                w.temperature_grip = condition.temperature_grip;
                w.wear_grip = condition.wear_grip;
                if (!multibody.corners[i].wheel_body || !w.grounded || w.tire_load <= 0.0f)
                {
                    w.slip_ratio = 0.0f;
                    w.slip_angle = 0.0f;
                    w.tire_saturation = 0.0f;
                    w.longitudinal_fraction = 0.0f;
                    w.friction_use = 0.0f;
                    w.slip_power = 0.0f;
                    w.peak_force_lat = 0.0f;
                    w.peak_force_long = 0.0f;
                    w.turn_moment = 0.0f;
                    w.lateral_response_m = 0.0f;
                    w.contact_patch_length = w.contact_patch_width = 0.0f;
                    w.stiction_long = 0.0f;
                    w.stiction_lat = 0.0f;
                }
            }
    }


    void Simulation::relax_tire_slip(wheel& w, float raw_slip_ratio, float raw_slip_angle, float ground_speed, float surface_speed, float dt,
        float forward_speed, const brush_tire_params& brush, float saturation)
    {
            float relaxation_length = PxMax(spec.tire_relaxation_length * w.condition_relaxation, 0.05f);
            // Limit the speed term to the upper end of the measured range. Sideways
            // travel renews the patch but does not increase the rolling delay.
            const float roll = brush.patch_half_length > 0 ? fabsf(surface_speed) : fabsf(forward_speed);
            const float speed_length = spec.tire_lateral_response_time * PxMin(roll, 70.0f / 3.6f);
            const float rolling_speed = PxMax(ground_speed, fabsf(surface_speed));
            if (brush.patch_half_length > 0)
            {
                const float scale_ratio = (PxMax(brush.stiffness_lat, 1.0f) * PxMax(w.peak_force_long, 1.0f))
                    / (PxMax(brush.stiffness_long, 1.0f) * PxMax(w.peak_force_lat, 1.0f));
                const auto lengths = brush_relaxation(brush, brush.lateral_length, saturation, w.longitudinal_fraction,
                    w.slip_ratio * w.slip_angle, scale_ratio, speed_length);
                w.lateral_response_m = lengths.lateral;
                // Relax the two slip velocities in the same units. The
                // ratio uses max(|vx|, |tread|), the tangent uses |vx|. In
                // drive their conversion is 1 - k, in braking it is unity.
                // Dividing both by the same speed preserves the brush's
                // radial direction without dividing by a locked wheel's speed.
                const float direction = fabsf(forward_speed) > 0.01f ? copysignf(1.0f, forward_speed) : copysignf(1.0f, surface_speed);
                // Match the slip angle's speed floor at standstill.
                const float min_scale = slip_angle_speed_floor / PxMax(PxMax(fabsf(forward_speed), roll), slip_angle_speed_floor);
                const auto lateral_scale = [&](float ratio)
                {
                    return PxClamp(1.0f - direction * ratio, min_scale, 1.0f);
                };
                float lateral = tanf(w.slip_angle) * lateral_scale(w.slip_ratio);
                const float target = tanf(raw_slip_angle) * lateral_scale(raw_slip_ratio);
                lengths.advance(rolling_speed * dt, raw_slip_ratio - w.slip_ratio, target - lateral,
                    w.slip_ratio, lateral);
                w.slip_ratio = PxClamp(w.slip_ratio, -1.0f, 1.0f);
                w.slip_angle = atan2f(lateral, lateral_scale(w.slip_ratio));
            }
            else
            {
                w.slip_ratio = lerp(w.slip_ratio, raw_slip_ratio, 1.0f - expf(-rolling_speed * dt / relaxation_length));
                w.lateral_response_m = relaxation_length + speed_length;
                w.slip_angle = lerp(w.slip_angle, raw_slip_angle, 1.0f - expf(-ground_speed * dt / w.lateral_response_m));
            }

            if (rolling_speed < spec.min_slip_speed && input.throttle <= spec.input_deadzone)
            {
                float rest_factor = 1.0f - rolling_speed / PxMax(spec.min_slip_speed, 0.01f);
                float rest_decay = exp_decay(24.0f * rest_factor, dt);
                w.slip_ratio = lerp(w.slip_ratio, 0.0f, rest_decay);
                w.slip_angle = lerp(w.slip_angle, 0.0f, rest_decay);
                if (rolling_speed < 0.03f)
                {
                    w.slip_ratio = 0.0f;
                    w.slip_angle = 0.0f;
                }
            }
    }


    // share of the patch load carried by each of the three tread zones
    static void compute_zone_share(const wheel& w, bool left_side, float zone_share[3])
    {
        float zone_load[3] = { 0.0f, 0.0f, 0.0f };
        int zone_rows[3] = { 0, 0, 0 };
        int probe_rows = PxClamp(w.row_count, 1, max_tire_probe_rows);
        // row zero sits at negative offset along the spin axis, which is the outboard shoulder
        // on the left of the car and the inboard one on the right
        float side_sign = left_side ? 1.0f : -1.0f;
        for (int r = 0; r < probe_rows; r++)
        {
            float offset = ((static_cast<float>(r) + 0.5f) / static_cast<float>(probe_rows) - 0.5f) * side_sign;
            int zone = PxClamp(static_cast<int>((0.5f - offset) * 3.0f), 0, 2);
            zone_load[zone] += w.row_load[r];
            zone_rows[zone]++;
        }

        float load_total = 0.0f;
        int counted = 0;
        for (int z = 0; z < 3; z++)
        {
            if (zone_rows[z] > 0)
            {
                zone_load[z] /= static_cast<float>(zone_rows[z]);
                load_total += zone_load[z];
                counted++;
            }
        }
        // fewer rows than zones cannot resolve a shoulder, so the gaps take the mean
        float mean_load = counted > 0 ? load_total / static_cast<float>(counted) : 0.0f;
        for (int z = 0; z < 3; z++)
        {
            if (zone_rows[z] == 0)
            {
                zone_load[z] = mean_load;
            }
        }
        float share_total = zone_load[0] + zone_load[1] + zone_load[2];
        for (int z = 0; z < 3; z++)
        {
            zone_share[z] = share_total > 1e-6f ? zone_load[z] / share_total : 1.0f / 3.0f;
        }
    }

    void Simulation::apply_tire_forces(float dt)
    {
            // --- setup ---
            PxTransform pose = body->getGlobalPose();
            PxVec3 chassis_right = pose.q.rotate(PxVec3(1, 0, 0));
            PxVec3 chassis_forward = pose.q.rotate(PxVec3(0, 0, 1));

            if (log_pacejka)
            {
                SP_LOG_INFO("=== tire forces: speed=%.1f m/s ===", body->getLinearVelocity().magnitude());
            }

            // Wheel states are local to one physics tick. All contacts see the
            // same chassis pose while both sides of each axle advance together.
            struct tire_step
            {
                PxRigidDynamic* wheel_actor = nullptr;
                PxVec3 wheel_axis, world_pos, force_point, wheel_lat, wheel_fwd, mass_center;
                brush_tire_params brush;
                bool loaded = false;
                float wmoi, wr_eff, dyn_camb, vx, vy, ground_speed;
                float peak_force_long, peak_force_lat, camber_thrust_sign, lateral_speed_scale;
                float spring_x, spring_y, damper_x, damper_y, carrier_spin, omega;
                float rolling_direction, longitudinal_lever, lateral_lever;
                float bearing_moment, rolling_moment, pressure_shift, normal_torque, rolling_ground_spin, rolling_load;
                float substep_long, substep_lat, rolling_torque, free_torque;
                float sum_long, sum_lat, sum_camber, sum_moment, sum_slip_power;
                float sum_weight, sum_brake, sum_bearing, sum_rolling, sum_transfer;
                float rolling_work, brake_work, sector_power[tire_thermal::sectors];
            };
            tire_step tires[wheel_count] = {};
            const int substep_count = integration_steps(dt);
            const float substep = dt / static_cast<float>(substep_count);
            const float substep_inverse = 1.0f / static_cast<float>(substep_count);
            const bool use_brush = spec.tire_model_type == static_cast<int>(tire_model::brush);
            const float blend_lo = 0.5f;
            const float blend_hi = PxMax(spec.min_slip_speed * 2.0f, 1.0f);
            const float angle_limit = PxClamp(spec.max_slip_angle, 0.01f, 1.4f);

            for (int i = 0; i < wheel_count; ++i)
            {
                auto& t = tires[i];
                wheel& w = wheels[i];
                w.brake_efficiency = get_brake_efficiency(w.brake_temp);
                w.force_debug.longitudinal = w.force_debug.lateral = PxVec3(0);
                w.force_debug.brake_torque = 0;
                w.force_debug.rolling = PxVec3(0);
                w.force_debug.rolling_torque = PxVec3(0);
                const char* wheel_name = wheel_names[i];
                t.wheel_actor = multibody.corners[i].wheel_body;
                t.wheel_axis = t.wheel_actor ? t.wheel_actor->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f)) : chassis_right;
                if (t.wheel_actor)
                {
                    w.angular_velocity = t.wheel_actor->getAngularVelocity().dot(t.wheel_axis);
                }
                t.wmoi    = (std::isfinite(wheel_moi[i]) && wheel_moi[i] > 0.0f) ? wheel_moi[i] : 1.0f;
                t.wr_eff = get_effective_wheel_radius(i, w.tire_load);

                t.dyn_camb = is_front(i) ? spec.front_camber : spec.rear_camber;
                if (t.wheel_actor)
                {
                    PxVec3 chassis_up = pose.q.rotate(PxVec3(0.0f, 1.0f, 0.0f));
                    // camber is an angle to the road, not to the body, measuring it against the chassis
                    // hid body roll from the tire so grip never faded as the car leaned over
                    PxVec3 camber_reference = w.grounded ? w.contact_normal : chassis_up;
                    float measured_camber = asinf(PxClamp(t.wheel_axis.dot(camber_reference), -1.0f, 1.0f));
                    t.dyn_camb = i == front_left || i == rear_left ? measured_camber : -measured_camber;
                    PxVec3 alignment_forward = t.wheel_axis.cross(chassis_up);
                    if (alignment_forward.normalize() > 1e-4f)
                    {
                        w.dynamic_toe = atan2f(alignment_forward.dot(chassis_right), alignment_forward.dot(chassis_forward));
                    }
                }

                w.effective_radius = t.wr_eff;
                w.dynamic_camber   = t.dyn_camb;

                // The caliper and bearing rotate with the upright. Slip at the
                // road still uses wheel spin in the world frame.
                const auto* upright = multibody.corners[i].upright;
                t.carrier_spin = upright ? upright->getAngularVelocity().dot(t.wheel_axis) : 0.0f;
                t.omega = w.angular_velocity;
                t.loaded = w.grounded && w.tire_load > 0;
                if (!t.loaded) continue;

                t.world_pos = t.wheel_actor ? t.wheel_actor->getGlobalPose().p : pose.transform(wheel_offsets[i]);
                PxVec3 wheel_vel = tire_road_velocity(i, &t.force_point);
                wheel_vel -= w.contact_normal * wheel_vel.dot(w.contact_normal);

                t.wheel_lat = t.wheel_axis;
                t.wheel_fwd = t.wheel_lat.cross(w.contact_normal);

                // keep tire forces in the contact plane so body roll cannot turn lateral grip into lift
                t.wheel_fwd -= w.contact_normal * t.wheel_fwd.dot(w.contact_normal);
                t.wheel_lat -= w.contact_normal * t.wheel_lat.dot(w.contact_normal);
                if (t.wheel_fwd.magnitudeSquared() > 1e-6f)
                {
                    t.wheel_fwd.normalize();
                }
                if (t.wheel_lat.magnitudeSquared() > 1e-6f)
                {
                    t.wheel_lat.normalize();
                }
                // re-orthogonalise after projection
                t.wheel_lat = w.contact_normal.cross(t.wheel_fwd);
                if (t.wheel_lat.magnitudeSquared() > 1e-6f)
                {
                    t.wheel_lat.normalize();
                }
                t.wheel_fwd = t.wheel_lat.cross(w.contact_normal);
                if (t.wheel_fwd.magnitudeSquared() > 1e-6f)
                {
                    t.wheel_fwd.normalize();
                }

                t.vx = wheel_vel.dot(t.wheel_fwd);
                t.vy = wheel_vel.dot(t.wheel_lat);
                t.ground_speed = sqrtf(t.vx * t.vx + t.vy * t.vy);

                if (log_pacejka)
                {
                    SP_LOG_INFO("[%s] vx=%.3f, vy=%.3f, ws=%.3f", wheel_name, t.vx, t.vy, w.angular_velocity * t.wr_eff);
                }

                float base_grip      = spec.tire_friction * load_sensitive_grip(PxMax(w.tire_load, 0.0f));
                float camber_factor  = get_camber_grip_factor(t.dyn_camb);
                float surface_factor = 0, contact_load = 0;
                for (int r = 0; r < w.row_count; ++r) { surface_factor += w.contacts[r].load * w.contacts[r].friction_scale; contact_load += w.contacts[r].load; }
                surface_factor = contact_load > 0 ? surface_factor / contact_load : get_surface_friction(w.road_surface);
                // rear grip ratio represents compound differences between axles
                float axle_grip_scale = is_rear(i) ? spec.rear_grip_ratio : 1.0f;
                // camber modifies lateral grip only
                float shared_grip     = base_grip * surface_factor * axle_grip_scale * water_grip(spec, t.ground_speed, w.pressure_bar, w.water_depth, w.wear_at(w.tread_phase));
                float long_grip_scale = w.condition_grip;
                t.lateral_speed_scale = lateral_speed_factor(t.ground_speed);
                float lat_grip_scale  = w.condition_grip * camber_factor * t.lateral_speed_scale;
                t.peak_force_long = shared_grip * long_grip_scale * fabsf(spec.long_D) * longitudinal_speed_factor(t.ground_speed);
                t.peak_force_lat  = shared_grip * lat_grip_scale * fabsf(spec.lat_D);
                w.peak_force_lat      = t.peak_force_lat;
                w.peak_force_long     = t.peak_force_long;
                float pressure_ratio = w.pressure_bar / PxMax(spec.tire_pressure_optimal, 0.1f);

                if (log_pacejka)
                {
                    SP_LOG_INFO("[%s] load=%.0f, peak_long=%.0f, peak_lat=%.0f", wheel_name, w.tire_load, t.peak_force_long, t.peak_force_lat);
                }
                const float tread_width = PxMax(cfg.wheel_width_for(i), 0.05f);
                t.camber_thrust_sign = (i == front_left || i == rear_left) ? -1.0f : 1.0f;
                // Near sideways travel the clamped slip angle no longer encodes
                // patch direction. Blend to the measured velocity as the *relaxed*
                // angle approaches its limit, away from launch and lock-up chatter.
                t.rolling_direction = fabsf(t.vx) > 0.01f ? copysignf(1.0f, t.vx) : copysignf(1.0f, t.omega);
                // Match the torque PhysX receives from the actual contact point,
                // including camber and off-centre contact. Effective rolling radius
                // describes slip; it is not necessarily the contact force lever arm.
                t.mass_center = t.wheel_actor ? t.wheel_actor->getGlobalPose().transform(t.wheel_actor->getCMassLocalPose().p) : t.world_pos;
                PxVec3 contact_arm = t.force_point - t.mass_center;
                t.longitudinal_lever = contact_arm.cross(t.wheel_fwd).dot(t.wheel_axis);
                t.lateral_lever = contact_arm.cross(t.wheel_lat).dot(t.wheel_axis);
                // JTEKT running moment M = mu P d / 2 plus seal drag.
                // Approximate equivalent radial load by the normal reaction.
                t.bearing_moment = spec.hub_seal_torque + 0.5f * spec.hub_bearing_mu * spec.hub_bearing_bore * w.tire_load;
                // Normal reactions already act at each row in PhysX. Include their
                // axle moment in the spin prediction only, even on frictionless rows.
                for (int r = 0; r < w.row_count; ++r)
                {
                    const auto& row = w.contacts[r];
                    if (row.hit && row.load > 0.0f)
                        t.normal_torque += (row.point - t.mass_center).cross(row.normal).dot(t.wheel_axis) * row.load;
                    const float weight = row.load * row.rolling_scale;
                    if (!w.contacts[r].hit || weight <= 0.0f)
                    {
                        continue;
                    }
                    t.rolling_load += weight;
                    if (const auto* ground = w.contacts[r].actor ? w.contacts[r].actor->is<PxRigidDynamic>() : nullptr)
                    {
                        t.rolling_ground_spin += weight * ground->getAngularVelocity().dot(t.wheel_axis);
                    }
                }
                t.rolling_ground_spin /= PxMax(t.rolling_load, 1e-6f);
                // Hysteresis follows tread rotation relative to the road.
                // Soil bulldozing does not shift the normal pressure centre.
#ifdef SPARTAN_VALIDATION_CONSTANT_ROLLING
                t.pressure_shift = spec.rolling_resistance * t.wr_eff * PxMax(1.0f + (1.0f - pressure_ratio) * 0.3f, 0.0f);
#else
                const float rolling_speed = (t.omega - t.rolling_ground_spin) * t.wr_eff;
                t.pressure_shift = rolling_coefficient(spec.rolling_resistance, rolling_speed, pressure_ratio) * t.wr_eff;
#endif
                t.rolling_moment = t.pressure_shift * w.tire_load * w.surface_rolling + PxMax(w.soil_resistance, 0.0f) * t.wr_eff;
                t.brush = use_brush
                    ? evaluate_brush_params(spec, cfg.wheel_radius_for(i), tread_width, w.tire_load, w.condition_stiffness, w.pressure_bar)
                    : brush_tire_params{};

                if (use_brush)
                    w.condition_relaxation = t.brush.lateral_length / PxMax(spec.tire_relaxation_length, 0.01f);

                // A rolling contact never uses the static branch.
                if (t.ground_speed >= blend_hi) continue;

                // In the linear range the slip slope divided by relaxation
                // length gives force per metre of stored patch deflection.
                // Use the same zero-speed length as relax_tire_slip.
                const float corner = t.wheel_actor ? t.wheel_actor->getMass() : PxMax(w.tire_load / 9.81f, 1.0f);
                const float longitudinal_mass = 1.0f / (1.0f / corner + t.wr_eff * t.wr_eff / t.wmoi);
                const float length = PxMax(spec.tire_relaxation_length * w.condition_relaxation, 0.05f);
                if (use_brush)
                {
                    t.spring_x = t.brush.stiffness_long / (t.brush.carcass_length + t.brush.patch_half_length);
                    t.spring_y = t.brush.stiffness_lat / t.brush.lateral_length;
                }
                else
                {
                    const float load = PxClamp(w.tire_load / PxMax(spec.load_reference, 1.0f), 0.25f, 3.0f);
                    const float scale = powf(1.0f / PxMax(load, spec.load_B_scale_min), 0.4f) * w.condition_stiffness / length;
                    t.spring_x = spec.long_B * spec.long_C * t.peak_force_long * scale;
                    t.spring_y = spec.lat_B * spec.lat_C * t.peak_force_lat * scale / t.lateral_speed_scale;
                }
                // Limit natural frequency only when it exceeds the update
                // rate. PhysX advances hub translation once per frame, but
                // wheel spin and longitudinal slip evolve every substep.
                // A clamped rotor follows the upright, which only moves
                // at the outer rate. Limit the patch damper impulse to
                // closing the slip, including the spring's mean increment.
                const float spin_step = w.brake_torque > 0 ? dt : substep;
                t.spring_x = PxClamp(t.spring_x, 1.0f, PxMin(corner / (dt * dt), longitudinal_mass / (spin_step * spin_step)));
                t.spring_y = PxClamp(t.spring_y, 1.0f, corner / (dt * dt));
                t.damper_x = PxMin(2.0f * sqrtf(t.spring_x * longitudinal_mass),
                    longitudinal_mass / spin_step - 0.5f * t.spring_x * spin_step);
                // Lateral hub speed is held for the whole frame. Remove
                // the damping already present in the mean spring force
                // from sampling deflection at each substep's end.
                t.damper_y = 2.0f * sqrtf(t.spring_y * corner) - 0.5f * t.spring_y * (dt + substep);
            }

            for (int step = 0; step < substep_count; step++)
            {
                for (int i = 0; i < wheel_count; ++i)
                {
                    auto& t = tires[i];
                    wheel& w = wheels[i];
                    if (!t.loaded)
                    {
                        const float drag = -PxClamp(t.omega - t.carrier_spin, -1.0f, 1.0f) * spec.hub_seal_torque;
                        t.sum_bearing += drag;
                        t.free_torque = w.drive_torque + drag;
                        continue;
                    }
                    float wheel_speed = t.omega * t.wr_eff;
                    const float rolling = PxClamp((t.omega - t.rolling_ground_spin) * t.wr_eff / 0.5f, -1.0f, 1.0f);
                    float max_v = PxMax(fabsf(wheel_speed), t.ground_speed);

                    float slip_denominator = PxMax(PxMax(fabsf(t.vx), fabsf(wheel_speed)), 0.01f);
                    float raw_slip_ratio = PxClamp((wheel_speed - t.vx) / slip_denominator, -1.0f, 1.0f);
                    float raw_slip_angle = atan2f(t.vy, PxMax(fabsf(t.vx), slip_angle_speed_floor));
                    w.wheel_speed_slip = raw_slip_ratio;
                    relax_tire_slip(w, raw_slip_ratio, raw_slip_angle, t.ground_speed, wheel_speed, substep,
                        t.vx, t.brush, w.tire_saturation);

                    // smoothstep blend: 0 at rest, 1 at full speed, smooth transition in between
                    float blend_t = PxClamp((max_v - blend_lo) / PxMax(blend_hi - blend_lo, 0.01f), 0.0f, 1.0f);
                    float substep_weight = blend_t * blend_t * (3.0f - 2.0f * blend_t);

                    // The static patch can support a slope without creep.
                    if (substep_weight >= 1.0f)
                    {
                        w.stiction_long = 0.0f;
                        w.stiction_lat = 0.0f;
                    }
                    else
                    {
                        const float limit_long = t.peak_force_long * 0.8f / t.spring_x;
                        const float limit_lat = t.peak_force_lat * 0.8f / t.spring_y;
                        w.stiction_long = PxClamp(w.stiction_long + (wheel_speed - t.vx) * substep, -limit_long, limit_long);
                        w.stiction_lat = PxClamp(w.stiction_lat + t.vy * substep, -limit_lat, limit_lat);
                    }
                    float static_lat_f = PxClamp(-t.damper_y * t.vy - w.stiction_lat * t.spring_y, -t.peak_force_lat * 0.8f, t.peak_force_lat * 0.8f);
                    float static_long_f = PxClamp(t.damper_x * (wheel_speed - t.vx) + w.stiction_long * t.spring_x, -t.peak_force_long * 0.8f, t.peak_force_long * 0.8f);
                    float static_x = static_long_f / PxMax(t.peak_force_long * 0.8f, 1.0f);
                    float static_y = static_lat_f / PxMax(t.peak_force_lat * 0.8f, 1.0f);
                    float static_magnitude = sqrtf(static_x * static_x + static_y * static_y);
                    if (static_magnitude > 1.0f)
                    {
                        static_long_f /= static_magnitude;
                        static_lat_f /= static_magnitude;
                    }

                    // A tire has its full cornering stiffness at zero slip, that slope is what holds a
                    // car straight. The old dead band cubed the force away inside half a degree, so
                    // nothing resisted a small yaw at speed until the car was already wandering.
                    float curve_slip_angle = PxClamp(w.slip_angle, -spec.max_slip_angle, spec.max_slip_angle);

                    tire_force_result dynamic_force;
                    float saturation = 0.0f;
                    if (use_brush)
                    {
                        float slide_long, slide_lat;
                        brush_slide_velocity(t.vx, t.vy, wheel_speed, slip_denominator, w.slip_ratio,
                            w.slip_angle, angle_limit, slide_long, slide_lat);
                        dynamic_force = evaluate_brush_contact(spec, t.brush, w.slip_ratio, curve_slip_angle, t.dyn_camb, w.tire_load,
                            t.peak_force_long, t.peak_force_lat, t.camber_thrust_sign, saturation, t.rolling_direction, slide_long, slide_lat,
                            t.pressure_shift * rolling * t.rolling_direction,
                            longitudinal_slide_factor(wheel_speed - t.vx, w.road_surface, w.water_depth), fabsf(t.vx));
                        w.longitudinal_fraction = dynamic_force.longitudinal_fraction;
                    }
                    else
                    {
                        dynamic_force = evaluate_magic_formula(spec, w.slip_ratio, curve_slip_angle, t.dyn_camb, w.tire_load, t.peak_force_long, t.peak_force_lat,
                            w.condition_stiffness, t.camber_thrust_sign, t.rolling_direction, t.lateral_speed_scale);
                    }

                    // blend between static friction and the tire curve
                    t.substep_lat = static_lat_f * (1.0f - substep_weight) + dynamic_force.lateral * substep_weight;
                    t.substep_long = static_long_f * (1.0f - substep_weight) + dynamic_force.longitudinal * substep_weight;
                    float substep_camber = dynamic_force.camber * substep_weight;

                    // reclamp after blend, static and curve peaks can otherwise stack past mu n
                    float ellipse_x = t.substep_long / PxMax(t.peak_force_long, 1.0f);
                    float ellipse_y = t.substep_lat / PxMax(t.peak_force_lat, 1.0f);
                    float ellipse = sqrtf(ellipse_x * ellipse_x + ellipse_y * ellipse_y);
                    if (ellipse > 1.0f)
                    {
                        t.substep_long /= ellipse;
                        t.substep_lat /= ellipse;
                        substep_camber /= ellipse;
                    }

                    t.sum_long += t.substep_long;
                    t.sum_lat += t.substep_lat;
                    t.sum_camber += substep_camber;
                    // Static stiction and camber thrust act at the patch centre.
                    // The ellipse scales the force and its moment together.
                    t.sum_moment += dynamic_force.aligning_moment * substep_weight / PxMax(ellipse, 1.0f);
                    t.sum_weight += substep_weight;
                    // The next substep needs magnitude and direction from the same instant.
                    w.tire_saturation = saturation;

                    // everything acting on the spin except the caliper, the patch torque included because
                    // the next substep reads its slip from this integration
                    const float bearing_torque = -PxClamp(t.omega - t.carrier_spin, -1.0f, 1.0f) * t.bearing_moment;
                    t.sum_bearing += bearing_torque;
                    // The displaced normal-pressure resultant opposes rolling.
                    // Fade through zero so resistance cannot start a resting wheel.
                    t.rolling_torque = -rolling * t.rolling_moment;
                    t.sum_rolling += t.rolling_torque;
                    t.free_torque = w.drive_torque + t.normal_torque + t.substep_long * t.longitudinal_lever + t.substep_lat * t.lateral_lever + bearing_torque + t.rolling_torque;
                }

                if (spec.diff_type == 2)
                {
                    for (int left : {front_left, rear_left})
                    {
                        if (!is_driven(left) || (left == rear_left && spec.rear_spool)) continue;
                        const int right = left + 1;
                        auto& a = tires[left];
                        auto& b = tires[right];
                        const float axle = wheels[left].drive_torque + wheels[right].drive_torque;
                        const float spin_a = a.omega - a.carrier_spin;
                        const float spin_b = b.omega - b.carrier_spin;
                        const float speed = (spin_a + spin_b) * 0.5f;
                        const float direction = fabsf(speed) > 0.1f ? speed : (is_in_reverse() ? -1.0f : 1.0f);
                        const float ratio = axle * direction >= 0 ? spec.lsd_lock_ratio_accel : spec.lsd_lock_ratio_decel;
                        // Lock is the difference between output torques divided
                        // by input torque. Moving T across the axle changes
                        // that difference by 2T. Preload uses the same basis.
                        const float capacity = 0.5f * (spec.lsd_preload + ratio * fabsf(axle));
                        const float step_a = substep / a.wmoi, step_b = substep / b.wmoi;
                        const float transfer = differential_transfer(spin_a + step_a * a.free_torque, spin_b + step_b * b.free_torque,
                            step_a, step_b, wheels[left].brake_torque, wheels[right].brake_torque, capacity, 0.5f * spec.lsd_viscous);
                        a.free_torque -= transfer;
                        b.free_torque += transfer;
                        a.sum_transfer -= transfer;
                        b.sum_transfer += transfer;
                    }
                }

                for (int i = 0; i < wheel_count; ++i)
                {
                    auto& t = tires[i];
                    wheel& w = wheels[i];
                    // a caliper stops a wheel, it never drives one backwards, so it is capped at the torque
                    // that brings the spin to exactly zero. this is what removes lockup chatter
                    float stopping = -((t.omega - t.carrier_spin) * t.wmoi / substep + t.free_torque);
                    float brake_signed = PxClamp(stopping, -w.brake_torque, w.brake_torque);
                    t.sum_brake += brake_signed;

                    float previous_omega = t.omega;
                    t.omega += (t.free_torque + brake_signed) / t.wmoi * substep;
                    t.brake_work += fabsf(brake_signed * ((previous_omega + t.omega) * 0.5f - t.carrier_spin)) * substep;
                    t.rolling_work += PxMax(-t.rolling_torque * ((previous_omega + t.omega) * 0.5f - t.rolling_ground_spin), 0.0f) * substep;
                    // Integrate slip work and tread position at the same midpoint
                    // as brake and rolling work, including during wheel lock.
                    const float mean_spin = (previous_omega + t.omega) * 0.5f;
                    const float slip_velocity = mean_spin * t.wr_eff - t.vx;
                    const float power = PxMax(t.substep_long * slip_velocity - t.substep_lat * t.vy, 0.0f);
                    t.sum_slip_power += power;
                    const tire_thermal::footprint patch(w.tread_phase + 0.5f * mean_spin * substep);
                    t.sector_power[patch.first] += power * substep_inverse * (1.0f - patch.fraction);
                    t.sector_power[patch.second] += power * substep_inverse * patch.fraction;
                    w.tread_phase += mean_spin * substep;
                    w.rotation += mean_spin * substep;
                }
            }

            for (int i = 0; i < wheel_count; ++i)
            {
                auto& t = tires[i];
                wheel& w = wheels[i];
                const char* wheel_name = wheel_names[i];
                w.drive_torque += t.sum_transfer * substep_inverse;
                const float drive_torque = w.drive_torque;
                if (!t.loaded)
                {
                    w.force_debug.tire_point = PxVec3(0);
                    w.slip_angle = w.slip_ratio = w.wheel_speed_slip = 0;
                    w.lateral_force = w.camber_force = w.longitudinal_force = 0;
                    w.friction_use = w.slip_power = w.peak_force_lat = w.peak_force_long = 0;
                    w.turn_moment = 0.0f;
                    w.stiction_long = w.stiction_lat = w.contact_patch_length = w.contact_patch_width = 0;
                    const float shares[3] = { 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f };
                    const float capacity = tread_heat_capacity(spec, cfg.wheel_radius_for(i), cfg.wheel_width_for(i));
                    integrate_tire_thermal(w.thermal, spec, capacity, shares, w.tread_phase, nullptr, 0.0f,
                        (body->getLinearVelocity() - wind_velocity).magnitude(), dt, environment_enabled ? ambient_temperature : NAN);
                }
                float long_f = t.sum_long * substep_inverse;
                float lat_f = t.sum_lat * substep_inverse;
                float pacejka_weight = t.sum_weight * substep_inverse;
                float mean_brake = t.sum_brake * substep_inverse;
                w.force_debug.brake_torque = mean_brake;
                w.brush_moment = t.sum_moment * substep_inverse;
                w.trail_direction = t.loaded ? PxClamp(t.vx / slip_angle_speed_floor, -1.0f, 1.0f) : 0.0f;
                w.friction_use = PxMin(sqrtf(PxSqr(long_f / PxMax(t.peak_force_long, 1.0f)) + PxSqr(lat_f / PxMax(t.peak_force_lat, 1.0f))), 1.0f);
                w.slip_power = t.sum_slip_power * substep_inverse;
                w.contact_patch_length = t.loaded ? 2.0f * (use_brush ? t.brush.patch_half_length
                    : patch_half_length(spec, cfg.wheel_radius_for(i), w.tire_load, loaded_tire_stiffness(spec, w.pressure_bar))) : 0.0f;
                if (t.loaded)
                {
                    w.contact_patch_width = use_brush ? t.brush.patch_width
                        : tire_patch_width(spec, cfg.wheel_width_for(i), w.tire_load, w.pressure_bar);
                    // Rim yaw excludes wheel spin. A rotating support carries
                    // the footprint with it, weighted like the reaction below.
                    const auto* carrier = multibody.corners[i].upright;
                    float rate = (carrier ? carrier : body)->getAngularVelocity().dot(w.contact_normal);
                    // The spinning rim also twists the footprint when the
                    // axle is inclined to the road. Only relative bearing
                    // rotation contributes beyond the carrier's own yaw.
                    if (t.wheel_actor && carrier)
                    {
                        const float spin = w.angular_velocity - t.carrier_spin;
                        rate += camber_spin_projection(t.wheel_axis.dot(w.contact_normal), spec.tire_camber_reduction_moment) * spin;
                    }
                    float total = 0, road = 0;
                    for (int r = 0; r < w.row_count; ++r)
                    {
                        const auto& row = w.contacts[r];
                        const float weight = row.load * row.friction_scale;
                        total += weight;
                        if (const auto* ground = row.actor ? row.actor->is<PxRigidDynamic>() : nullptr)
                            road += weight * ground->getAngularVelocity().dot(w.contact_normal);
                    }
                    if (total > 0) rate -= road / total;
                    float cx = t.brush.stiffness_long, cy = t.brush.stiffness_lat;
                    if (!use_brush)
                    {
                        const float load = PxClamp(w.tire_load / PxMax(spec.load_reference, 1.0f), 0.25f, 3.0f);
                        const float scale = powf(1.0f / PxMax(load, spec.load_B_scale_min), 0.4f) * w.condition_stiffness;
                        cx = spec.long_B * spec.long_C * t.peak_force_long * scale;
                        cy = spec.lat_B * spec.lat_C * t.peak_force_lat * scale / t.lateral_speed_scale;
                    }
                    const float speed = PxMax(t.ground_speed, fabsf(t.omega - t.rolling_ground_spin) * t.wr_eff);
                    const auto turn = tire_turn_moment(w.turn_moment, rate, speed, dt, w.contact_patch_length,
                        w.contact_patch_width, cx, cy, PxMin(t.peak_force_long, t.peak_force_lat), w.friction_use);
                    w.turn_moment = turn.moment;
                    const float scrub = turn.sliding_power * spec.self_align_gain;
                    w.slip_power += scrub;
                    const tire_thermal::footprint patch(w.tread_phase);
                    t.sector_power[patch.first] += scrub * (1.0f - patch.fraction);
                    t.sector_power[patch.second] += scrub * patch.fraction;
                }
                // Predicted brake torque for telemetry and thermal work. The bearing solves the final impulse.
                const float mean_rolling = t.sum_rolling * substep_inverse;
                w.net_torque = drive_torque + mean_brake + t.sum_bearing * substep_inverse + mean_rolling;
                w.force_debug.rolling_torque = t.wheel_axis * mean_rolling;
                // Equivalent force for the existing skeleton arrow; the applied
                // wrench is the torque above, not a tangential contact force.
                w.force_debug.rolling = t.loaded ? t.wheel_fwd * (mean_rolling / t.wr_eff) : PxVec3(0);
                w.force_debug.rolling_point = t.loaded ? t.mass_center : PxVec3(0);
                if (t.rolling_load > 0)
                {
                    for (int r = 0; r < w.row_count; ++r)
                    {
                        const float weight = w.contacts[r].load * w.contacts[r].rolling_scale;
                        if (!w.contacts[r].hit || weight <= 0.0f)
                        {
                            continue;
                        }
                        if (auto* ground = w.contacts[r].actor ? w.contacts[r].actor->is<PxRigidDynamic>() : nullptr)
                        {
                            safe_add_torque(ground, -w.force_debug.rolling_torque * (weight / t.rolling_load));
                        }
                    }
                }
                w.brake_temp = PxMin(w.brake_temp + 0.9f * t.brake_work / PxMax(spec.brake_thermal_mass * spec.brake_specific_heat, 1.0f), spec.brake_max_temp);

                if (t.loaded)
                {
                    if (log_pacejka)
                    {
                        SP_LOG_INFO("[%s] blend=%.2f, lat_f=%.1f, long_f=%.1f", wheel_name, pacejka_weight, lat_f, long_f);
                    }

                    float rolling_power = t.rolling_work / PxMax(dt, 1e-6f);

                    // zone load comes from the tread rows the contact probes actually loaded, so where a tire
                    // cooks follows the measured patch rather than an estimate made from camber alone
                    float zone_share[3];
                    compute_zone_share(w, i == front_left || i == rear_left, zone_share);

                    float slip_energy = w.slip_power * dt;
                    w.dissipated_energy_j += slip_energy;
                    if (w.thermal.contact_average(w.tread_phase) > spec.tire_damage_temp)
                        w.damage = PxClamp(w.damage + slip_energy / spec.tire_damage_energy, 0.0f, 1.0f);
                    const float width = cfg.wheel_width_for(i);
                    const float capacity = tread_heat_capacity(spec, cfg.wheel_radius_for(i), width);
                    integrate_tire_thermal(w.thermal, spec, capacity, zone_share, w.tread_phase, t.sector_power, rolling_power,
                        environment_enabled ? (body->getLinearVelocity() - wind_velocity).magnitude() : t.ground_speed, dt,
                        environment_enabled ? ambient_temperature : NAN, environment_enabled ? road_temperature : NAN,
                        w.contact_patch_length * w.contact_patch_width, PxClamp(w.water_depth / 0.0005f, 0.0f, 1.0f));

                    integrate_tread_wear(w, spec, zone_share, t.sector_power, dt);

                    w.lateral_force = lat_f;
                    w.camber_force = t.sum_camber * substep_inverse;
                    w.longitudinal_force = long_f;

                    PxVec3 fpos = w.grounded ? w.contact_point : t.world_pos;
                    PxVec3 tire_force = t.wheel_lat * lat_f + t.wheel_fwd * long_f;
                    w.force_debug.tire_point = t.force_point;
                    w.force_debug.longitudinal = t.wheel_fwd * long_f;
                    w.force_debug.lateral = t.wheel_lat * lat_f;
                    // same body as the normal force (wheel), so the suspension carries the wrench
                    // chassis-at-patch skipped anti-squat and invented wheelie pitch / yaw couples
                    PxRigidDynamic* force_body = t.wheel_actor ? t.wheel_actor : body;
                    float friction_load = 0;
                    for (int r = 0; r < w.row_count; ++r) friction_load += w.contacts[r].load * w.contacts[r].friction_scale;
                    if (friction_load > 0)
                    {
                        for (int r = 0; r < w.row_count; ++r)
                        {
                            const auto& row = w.contacts[r];
                            float weight = row.load * row.friction_scale / friction_load;
                            if (weight <= 0) continue;
                            PxVec3 force = tire_force * weight;
                            safe_add_force_at_pos(force_body, force, row.point);
                            if (auto* ground = row.actor ? row.actor->is<PxRigidDynamic>() : nullptr)
                                safe_add_force_at_pos(ground, -force, row.point);
                        }
                    }
                    else safe_add_force_at_pos(force_body, tire_force, fpos);

                    // the tread ploughs the standing water ahead of it, a bow wave that drags on the car even once the
                    // patch has no grip left, so a puddle under one side tugs the steering toward it
                    const float plough_depth = PxMin(PxMax(w.water_depth - 0.0005f, 0.0f), 0.05f);
                    if (w.grounded && plough_depth > 0.0f && t.ground_speed > 0.5f)
                    {
                        const float plough_drag = 0.5f * 1000.0f * 0.7f * cfg.wheel_width_for(i) * plough_depth * t.ground_speed * t.ground_speed;
                        safe_add_force_at_pos(force_body, -(t.wheel_fwd * t.vx + t.wheel_lat * t.vy) * (plough_drag / t.ground_speed), fpos);
                    }

                }

                if (t.wheel_actor)
                {
                    // Drive, brake, bearing and rolling moments; patch force already spins the wheel down
                    // through its contact offset so adding long_f times radius here counted it twice
                    // Seals, bearing friction and the caliper all resist the
                    // same wheel-to-upright motion. Solve their combined dry
                    // friction on the hinge, including stiction through zero.
                    // The substep estimates above only predict slip and heat.
                    auto* hinge = multibody.corners[i].wheel_joint;
                    if (hinge)
                    {
                        const float limit = w.brake_torque + (t.loaded ? t.bearing_moment : spec.hub_seal_torque);
                        if (limit > 0 && hinge->getDriveForceLimit() != limit)
                            hinge->setDriveForceLimit(limit);
                        if (hinge->getRevoluteJointFlags().isSet(PxRevoluteJointFlag::eDRIVE_ENABLED) != (limit > 0))
                            hinge->setRevoluteJointFlag(PxRevoluteJointFlag::eDRIVE_ENABLED, limit > 0);
                    }
                    const float explicit_drag = hinge ? 0.0f : mean_brake + t.sum_bearing * substep_inverse;
                    safe_add_torque(t.wheel_actor, t.wheel_axis * (drive_torque + explicit_drag + mean_rolling));
                    if (!hinge && multibody.corners[i].upright)
                    {
                        safe_add_torque(multibody.corners[i].upright, -t.wheel_axis * explicit_drag);
                    }
                }

                // no rotation integration here, the substep loop already did it against the evolving spin

                if (log_pacejka)
                {
                    SP_LOG_INFO("[%s] ang_vel=%.4f, lat_f=%.1f, long_f=%.1f", wheel_name, w.angular_velocity, lat_f, long_f);
                }
            }
            float front_steering_angle = (wheels[front_left].dynamic_toe + wheels[front_right].dynamic_toe) * 0.5f;
            wheels[front_left].bump_steer = wheels[front_left].dynamic_toe - front_steering_angle - spec.front_toe;
            wheels[front_right].bump_steer = wheels[front_right].dynamic_toe - front_steering_angle + spec.front_toe;
            wheels[rear_left].bump_steer = wheels[rear_left].dynamic_toe - spec.rear_toe;
            wheels[rear_right].bump_steer = wheels[rear_right].dynamic_toe + spec.rear_toe;
            if (log_pacejka)
            {
                SP_LOG_INFO("=== pacejka tick end ===\n");
            }
    }


    void Simulation::apply_self_aligning_torque()
    {
            for (int i = 0; i < wheel_count; i++)
            {
                if (!wheels[i].grounded)
                {
                    continue;
                }

                PxVec3 torque = wheels[i].contact_normal * get_wheel_self_aligning_torque(i);
                auto& w = wheels[i];
                const auto& corner = multibody.corners[i];
                PxVec3 bearing(0);
                if (corner.wheel_body && corner.upright)
                {
                    // Conjugate of the bearing contribution to the twist
                    // rate. Split the same road couple across the joint.
                    const PxVec3 axis = corner.wheel_body->getGlobalPose().q.rotate(PxVec3(1, 0, 0));
                    const float projection = camber_spin_projection(axis.dot(w.contact_normal), spec.tire_camber_reduction_moment);
                    const float moment = projection * w.turn_moment * spec.self_align_gain;
                    w.net_torque += moment;
                    bearing = axis * moment;
                    safe_add_torque(corner.wheel_body, bearing);
                }
                safe_add_torque(corner.upright, torque - bearing);
                float total = 0;
                for (int r = 0; r < w.row_count; ++r)
                    total += w.contacts[r].load * w.contacts[r].friction_scale;
                if (total <= 0) continue;
                for (int r = 0; r < w.row_count; ++r)
                {
                    const auto& row = w.contacts[r];
                    if (auto* ground = row.actor ? row.actor->is<PxRigidDynamic>() : nullptr)
                        safe_add_torque(ground, -torque * (row.load * row.friction_scale / total));
                }
            }
    }


    void Simulation::refresh_geometry_cache()
    {
            cfg.wheelbase   = wheel_offsets[front_left].z - wheel_offsets[rear_left].z;
            cfg.track_front = wheel_offsets[front_right].x - wheel_offsets[front_left].x;
            cfg.track_rear  = wheel_offsets[rear_right].x  - wheel_offsets[rear_left].x;
    }


    void Simulation::apply_positive_override(float& target, float value)
    {
            if (value > 0.0f)
            {
                target = value;
            }
    }


    void Simulation::apply_preset_geometry(const car_preset& spec)
    {
            apply_positive_override(cfg.mass, spec.mass);
            apply_positive_override(cfg.wheelbase, spec.wheelbase);
            apply_positive_override(cfg.track_front, spec.track_front);
            apply_positive_override(cfg.track_rear, spec.track_rear);
            apply_positive_override(cfg.length, spec.length);
            apply_positive_override(cfg.width, spec.width);
            apply_positive_override(cfg.height, spec.height);
            apply_positive_override(cfg.suspension_height, spec.suspension_height);
            apply_positive_override(cfg.suspension_travel, spec.suspension_travel);
            apply_positive_override(cfg.front_wheel_radius, spec.front_wheel_radius);
            apply_positive_override(cfg.rear_wheel_radius, spec.rear_wheel_radius);
            apply_positive_override(cfg.front_wheel_width, spec.front_wheel_width);
            apply_positive_override(cfg.rear_wheel_width, spec.rear_wheel_width);
            apply_positive_override(cfg.wheel_mass, spec.wheel_mass);
    }


    void Simulation::compute_constants()
    {
            engine.configure(spec);
            // geometry floors keep wheel placement and force math finite
            float wb_safe = PxMax(cfg.wheelbase,   0.5f);
            float tf_safe = PxMax(cfg.track_front, 0.5f);
            float tr_safe = PxMax(cfg.track_rear,  0.5f);

            float front_z = wb_safe * 0.5f;
            float rear_z  = -wb_safe * 0.5f;
            float half_tf = tf_safe * 0.5f;
            float half_tr = tr_safe * 0.5f;
            float y       = -cfg.suspension_height;

            wheel_offsets[front_left]  = PxVec3(-half_tf, y - spec.ride_offset_front, front_z);
            wheel_offsets[front_right] = PxVec3( half_tf, y - spec.ride_offset_front, front_z);
            wheel_offsets[rear_left]   = PxVec3(-half_tr, y - spec.ride_offset_rear, rear_z);
            wheel_offsets[rear_right]  = PxVec3( half_tr, y - spec.ride_offset_rear, rear_z);

            refresh_geometry_cache();

            // The catalogue quotes pressure-centre height above the road.
            // Anchor it to the body at design load and nominal inflation so
            // tire wear, cornering and jumps move the point with the car.
            aero_road_y = -0.5f * (design_ride_height(front_left, spec.tire_pressure) +
                                  design_ride_height(rear_left, reference_tire_pressure(spec, rear_left)));

            // finite wheel inertia is required before torque integration
            float wheel_mass_safe = (std::isfinite(cfg.wheel_mass) && cfg.wheel_mass > 0.0f) ? cfg.wheel_mass : 20.0f;

            float freq[2]      = { spec.front_spring_freq, spec.rear_spring_freq };

            for (int i = 0; i < wheel_count; i++)
            {
                int axle   = is_front(i) ? 0 : 1;
                float mass = supported_corner_mass(i);
                float omega = 2.0f * PxPi * freq[axle];

                float r_raw  = cfg.wheel_radius_for(i);
                float r      = (std::isfinite(r_raw) && r_raw > 0.0f) ? r_raw : 0.34f;
                float r_safe = PxMax(r, 0.05f);

                wheel_moi[i]        = 0.7f * wheel_mass_safe * r_safe * r_safe;
                spring_stiffness[i] = mass * omega * omega;
                float dr = is_front(i) ? spec.front_damping_ratio : spec.rear_damping_ratio;
                spring_damping[i]   = 2.0f * dr * sqrtf(spring_stiffness[i] * mass);
            }
    }


    void Simulation::destroy()
    {
            destroy_multibody();
            if (body)             { body->release();             body = nullptr; }
            if (material)         { material->release();         material = nullptr; }
            parking_locks = PxRigidDynamicLockFlags();
            fallback_chassis = false;
    }


    bool Simulation::setup(const setup_params& params)
    {
            if (!params.physics || !params.scene)
            {
                return false;
            }
            if (body)
            {
                SP_LOG_ERROR("car setup supports one active vehicle");
                return false;
            }

            cfg = params.car_config;
            simulation_enabled = true;
            mechanism_simulation_enabled = params.create_mechanisms;
            // preset geometry must be applied before deriving body suspension and wheel constants
            apply_car_spec(spec, true);

            for (int i = 0; i < wheel_count; i++)
            {
                wheels[i] = wheel();
                abs_active[i] = false;
                wheels[i].effective_radius = cfg.wheel_radius_for(i);
            }
            input = input_state();
            input_target = input_state();
            reset_drivetrain_transients();
            reset_wheel_thermals();

            // chassis material uses friction without restitution
            material = params.physics->createMaterial(0.8f, 0.7f, 0.0f);
            if (!material)
            {
                return false;
            }
            material->setRestitutionCombineMode(PxCombineMode::eMIN);
            const auto ride = design_ride_pose();
            body = params.physics->createRigidDynamic(PxTransform(PxVec3(0, ride.height, 0), PxQuat(ride.pitch, PxVec3(1, 0, 0))));
            if (!body)
            {
                material->release();
                material = nullptr;
                return false;
            }

            // attach chassis shape
            if (params.chassis_mesh)
            {
                PxConvexMeshGeometry geometry(params.chassis_mesh);
                PxShape* shape = params.physics->createShape(geometry, *material, true);
                if (shape)
                {
                    shape->setFlag(PxShapeFlag::eVISUALIZATION, true);
                    body->attachShape(*shape);
                    shape->release();
                }
            }
            else if (!use_preset_chassis(*params.physics))
            {
                destroy();
                return false;
            }

            PxVec3 com(spec.center_of_mass_x, spec.center_of_mass_y, spec.center_of_mass_z);
            apply_chassis_mass_properties(chassis_mass(), com);
            body->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, false);
            body->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_CCD, true);
            body->setLinearDamping(spec.linear_damping);
            body->setAngularDamping(spec.angular_damping);

            PxShape* chassis_shapes[16]; PxU32 shape_count = body->getShapes(chassis_shapes, 16);
            for (PxU32 i = 0; i < shape_count; ++i)
            {
                chassis_shapes[i]->setSimulationFilterData(PxFilterData(0, 0, 2, multibody_collision_group()));
                chassis_shapes[i]->userData = &give;
            }
            params.scene->addActor(*body);

            if (!params.vertices.empty())
            {
                compute_aero_from_shape(params.vertices);
            }

            if (params.create_mechanisms)
            {
                if (!create_multibody(params.physics, params.scene))
                {
                    SP_LOG_ERROR("failed to create car suspension assembly");
                    destroy();
                    return false;
                }
            }

            SP_LOG_INFO(
                "car setup complete: mass=%.0f kg mechanisms=%d",
                cfg.mass,
                params.create_mechanisms ? 1 : 0
            );
            return true;
    }


    bool Simulation::set_chassis(
        const std::vector<PxConvexMesh*>& meshes,
        const std::vector<PxVec3>& vertices,
        PxPhysics* physics
    )
    {
            if (!body || !physics)
            {
                return false;
            }

            // Keep the complete previous collider until all replacement
            // shapes have attached. Never leave a partial mass distribution.
            if (!material || meshes.empty()) return false;
            std::vector<PxShape*> previous(body->getNbShapes());
            body->getShapes(previous.data(), static_cast<PxU32>(previous.size()));
            std::vector<PxShape*> attached;
            for (PxConvexMesh* mesh : meshes)
            {
                auto* shape = mesh ? physics->createShape(PxConvexMeshGeometry(mesh), *material, true) : nullptr;
                if (!shape || !body->attachShape(*shape))
                {
                    if (shape) shape->release();
                    for (auto* pending : attached) body->detachShape(*pending);
                    return false;
                }
                shape->setFlag(PxShapeFlag::eVISUALIZATION, true);
                shape->setSimulationFilterData(PxFilterData(0, 0, 2, multibody_collision_group()));
                shape->userData = &give;
                attached.push_back(shape);
                shape->release();
            }
            for (auto* shape : previous) body->detachShape(*shape);
            fallback_chassis = false;
            if (auto* scene = body->getScene()) scene->flushQueryUpdates();
            update_mass_properties();

            if (!vertices.empty())
            {
                compute_aero_from_shape(vertices);
            }

            return true;
    }


    void Simulation::update_mass_properties()
    {
            if (!body)
            {
                return;
            }

            PxVec3 com(spec.center_of_mass_x, spec.center_of_mass_y, spec.center_of_mass_z);
            apply_chassis_mass_properties(chassis_mass(), com);
            if (multibody.initialized)
            {
                update_assembled_center_of_mass();
            }

            SP_LOG_INFO("car center of mass set to (%.2f, %.2f, %.2f)", com.x, com.y, com.z);
    }


    void Simulation::apply_car_spec(const car_preset& preset, bool set_as_base)
    {
            spec = preset;
            if (set_as_base)
            {
                base_spec = spec;
            }
            apply_preset_geometry(spec);
            compute_constants();
    }


    bool Simulation::rebuild_vehicle_geometry()
    {
            compute_constants();
            update_fallback_chassis();
            // The old suspension belongs to the previous spec. create_multibody
            // computes assembled inertia once the new actors are in place.
            if (multibody.initialized)
            {
                return rebuild_multibody();
            }
            update_mass_properties();
            return true;
    }

    bool Simulation::use_preset_chassis(PxPhysics& physics)
    {
        if (!body || !material) return false;
        if (fallback_chassis) return true;

        std::vector<PxShape*> previous(body->getNbShapes());
        if (!previous.empty()) body->getShapes(previous.data(), static_cast<PxU32>(previous.size()));
        auto* chassis = physics.createShape(PxBoxGeometry(cfg.width * 0.5f, cfg.height * 0.5f, cfg.length * 0.5f), *material, true);
        if (!chassis) return false;
        chassis->setSimulationFilterData(PxFilterData(0, 0, 2, multibody_collision_group()));
        chassis->userData = &give;
        const bool attached = body->attachShape(*chassis);
        chassis->release();
        if (!attached) return false;
        for (auto* shape : previous) body->detachShape(*shape);
        fallback_chassis = true;
        update_fallback_chassis();
        if (auto* scene = body->getScene())
        {
            scene->flushQueryUpdates();
            update_mass_properties();
        }
        return true;
    }


    void Simulation::update_fallback_chassis()
    {
        if (!body || !fallback_chassis) return;
        // Overall vehicle height is measured from the road, not about the
        // suspension origin. Use the same underfloor clearance as mesh hulls.
        const float floor = -(cfg.suspension_height + 0.18f);
        const float roof = cfg.height - cfg.suspension_height
            - (cfg.front_wheel_radius + cfg.rear_wheel_radius) * 0.5f;
        PxShape* shape = nullptr;
        if (body->getShapes(&shape, 1) == 1)
        {
            shape->setGeometry(PxBoxGeometry(cfg.width * 0.5f,
                PxMax((roof - floor) * 0.5f, 0.01f), cfg.length * 0.5f));
            shape->setLocalPose(PxTransform(PxVec3(0, (roof + floor) * 0.5f, 0)));
        }
    }


    void Simulation::reset_drivetrain_transients()
    {
            record_reset();
#ifdef SPARTAN_VALIDATION_SHAFT_WORK
            shaft_output_work = shaft_output_impulse = 0;
#endif
            previous_axle_dt = 0;
            previous_axle_speed = 0;
            frame_twist = {};
            for (wheel& w : wheels) w.contact_history = false;
            braking_to_stop = false;
            staged_speed = 0;
            launch_control_active = false;
            launching = false;
            battery.energy_j = spec.battery_capacity_kwh * 3600000.0f * spec.battery_initial_soc;
            battery.temperature = (environment_enabled ? ambient_temperature : spec.brake_ambient_temp);
            engine_running = true;
            starter_engaged = false;
            regen_axle_torque = 0;
            engine_rpm = spec.engine_idle_rpm;
            crank_cycle = 0.0f;
            previous_clutch_torque = 0.0f;
            cylinder_torque = cylinder_pressure = piston_friction_torque = piston_side_load = 0.0f;
            visual_rotations = {};
            current_gear = (spec.gear_count > 2) ? 2 : 1;
            shift_timer = 0.0f;
            is_shifting = false;
            power_shift = false;
            matching_upshift = false;
            matching_downshift = false;
            clutch = 0.0f;
            shift_cooldown = 0.0f;
            last_shift_direction = 0;
            kickdown_armed = true;
            kickdown_wait = 0;
            shift_lateral_load = 0;
            boost_pressure = 0.0f;
            nitrous_requested = false;
            nitrous_delivery = 0.0f;
            motor_torque = 0.0f;
            engine_output_torque = 0.0f;
            engine_net_output_torque = 0.0f;
            engine_demand = engine_drag_torque = engine_pumping_torque = exhaust_load = 0.0f;
            center_slip_rad_s = center_transfer_nm = 0;
            axle_drive_torque = 0.0f;
            rev_limiter_active = false;
            downshift_blip_timer = 0.0f;
            driveshaft_twist = 0.0f;
            driveshaft_torque = 0.0f;
            gearbox_input_angular_velocity = 0.0f;
            tc_feedback = tc_reduction = 0.0f;
            assisted_actuators = {};
            stability_target_yaw = stability_authority = 0.0f;
            steering_assist_active = false;
            tc_active = false;
            burnout_active = false;
            reverse_request_timer = 0.0f;
            abs_phase = 0.0f;
            clear_abs_state();
            longitudinal_accel = 0.0f;
            lateral_accel = 0.0f;
            prev_velocity = PxVec3(0);
            vehicle_sleep_timer = 0.0f;
            vehicle_sleeping = false;
            drs_active = false;
            engine_brake_torque = 0.0f;
    }


    void Simulation::reset_wheel_thermals()
    {
            for (int i = 0; i < wheel_count; i++)
            {
                wheels[i].brake_temp = environment_enabled ? ambient_temperature : PxMax(spec.brake_ambient_temp, 0.0f);
                wheels[i].damage = 0; // the wear stays, moving a car does not buy it new tyres
                wheels[i].dissipated_energy_j = 0;
                wheels[i].thermal.reset_temperature(environment_enabled ? ambient_temperature : PxMax(spec.tire_ambient_temp, 0.0f));
                wheels[i].effective_radius = cfg.wheel_radius_for(i);
                wheels[i].dynamic_camber = 0.0f;
                wheels[i].dynamic_toe = 0.0f;
                wheels[i].bump_steer = 0.0f;
                wheels[i].motion_ratio = multibody.corners[i].design_motion_ratio;
                wheels[i].condition_grip = 1.0f;
                wheels[i].condition_stiffness = 1.0f;
                wheels[i].condition_relaxation = 1.0f;
                wheels[i].lateral_response_m = 0.0f;
                wheels[i].temperature_grip = 1.0f;
                wheels[i].wear_grip = 1.0f;
                wheels[i].brake_efficiency = 1.0f;
            }
    }


    void Simulation::load_car(const car_preset& new_spec)
    {
            car_preset previous_base = base_spec;
            car_preset previous_spec = spec;
            config previous_config = cfg;
            apply_car_spec(new_spec, true);

            if (!rebuild_vehicle_geometry())
            {
                SP_LOG_ERROR("failed to rebuild suspension for car preset");
                base_spec = previous_base;
                spec = previous_spec;
                cfg = previous_config;
                compute_constants();
                update_fallback_chassis();
                update_mass_properties();
                return;
            }
            upgrades = {};
            effects = {};
            profile = {};
            four_wheel_drive = false;
            condition = vehicle_condition{};
            oil_wear_pending = chassis_wear_pending = engine_wear_pending = 0.0;
            reset_drivetrain_transients();
            prev_velocity = body ? body->getLinearVelocity() : PxVec3(0.0f);
            reset_wheel_thermals();
            reset_tire_wear();

            SP_LOG_INFO("loaded car preset: %s (mass=%.0f kg, wheelbase=%.3f m, track f/r=%.3f/%.3f m, drivetrain=%s)",
                new_spec.name ? new_spec.name : "?",
                cfg.mass, cfg.wheelbase, cfg.track_front, cfg.track_rear,
                new_spec.drivetrain_type == 0 ? "rwd" : new_spec.drivetrain_type == 1 ? "fwd" : "awd");
    }


    float Simulation::engine_oil_loss(float speed, const car_preset& engine) const
    {
        // Additional shaft losses, never folded back into the published net torque curve.
        const float hot = PxMax(condition.oil_temperature - 120.0f, 0.0f) / 80.0f;
        const float oil = (1.0f - condition.oil_quality) * 0.06f + hot * 0.015f;
        const float worn = (1.0f - condition.engine_quality) * 0.12f;
        const float belt = engine.turbo_enabled && engine.forced_induction > 0 &&
            (!base_spec.turbo_enabled || base_spec.forced_induction == 0) ? 0.04f : 0.0f;
        return engine.engine_peak_torque * (oil + worn + belt) *
            PxClamp(speed / PxMax(engine.engine_redline_rpm * PxTwoPi / 60.0f, 1.0f), 0.0f, 1.5f);
    }

    bool Simulation::set_condition(const vehicle_condition& value)
    {
        if (!std::isfinite(value.oil_quality) || !std::isfinite(value.oil_temperature) ||
            !std::isfinite(value.chassis_quality) || !std::isfinite(value.engine_quality) || !std::isfinite(value.distance_km) ||
            !std::isfinite(value.oil_distance_km) || !std::isfinite(value.nitrous_kg)) return false;
        condition = value;
        oil_wear_pending = chassis_wear_pending = engine_wear_pending = 0.0;
        condition.oil_quality = PxClamp(value.oil_quality, 0.0f, 1.0f);
        condition.engine_quality = PxClamp(value.engine_quality, 0.0f, 1.0f);
        condition.chassis_quality = PxClamp(value.chassis_quality, 0.0f, 1.0f);
        condition.oil_temperature = PxClamp(value.oil_temperature, -40.0f, 200.0f);
        condition.distance_km = PxClamp(value.distance_km, 0.0, 10000000.0);
        condition.oil_distance_km = PxClamp(value.oil_distance_km, 0.0, condition.distance_km);
        condition.nitrous_kg = PxClamp(value.nitrous_kg, 0.0f, profile.nitrous_capacity);
        return true;
    }

    bool Simulation::service_vehicle(const std::string& service)
    {
        if (body && body->getLinearVelocity().magnitude() > 0.5f) return false;
        if ((service == "oil" || service == "engine") && base_spec.engine_peak_torque > 0.0f)
        {
            // A rebuilt engine is filled with fresh oil.
            if (service == "engine")
            {
                condition.engine_quality = 1.0f;
                engine_wear_pending = 0.0;
            }
            condition.oil_quality = 1.0f;
            oil_wear_pending = 0.0;
            condition.oil_distance_km = 0.0f;
        }
        else if (service == "chassis") { condition.chassis_quality = 1.0f; chassis_wear_pending = 0.0; }
        else if (service == "nitrous_refill" && effects.nitrous_flow > 0.0f) condition.nitrous_kg = profile.nitrous_capacity;
        else return false;
        return true;
    }

    void Simulation::update_vehicle_condition(float dt)
    {
        if (!(dt > 0.0f) || !std::isfinite(dt)) return;
        const float speed = body ? body->getLinearVelocity().magnitude() : 0.0f;
        const float km = speed * dt / 1000.0f;
        condition.distance_km += km;
        if (engine_running && spec.engine_peak_torque > 0)
        {
            const float rpm_load = PxClamp(engine_rpm / PxMax(spec.engine_redline_rpm, 1000.0f), 0.0f, 1.2f);
            const float target = ambient_temperature + 65.0f + input.throttle * rpm_load * 55.0f;
            condition.oil_temperature += (target - condition.oil_temperature) * (1.0f - expf(-dt / 180.0f));
            const float stress = 1.0f + input.throttle * rpm_load * 2.0f +
                PxMax(condition.oil_temperature - 120.0f, 0.0f) * 0.08f;
            oil_wear_pending += stress * (static_cast<double>(km) / 10000.0 + dt / 360000.0);
            if (oil_wear_pending >= 0.00001)
            {
                condition.oil_quality = PxMax(0.0f, condition.oil_quality - static_cast<float>(oil_wear_pending));
                oil_wear_pending = 0.0;
            }
            condition.oil_distance_km += km;
            // Dirty oil wears the engine up to five times as fast.
            engine_wear_pending += stress * (5.0 - 4.0 * condition.oil_quality) * km / 400000.0;
            if (engine_wear_pending >= 0.00001)
            {
                condition.engine_quality = PxMax(0.0f, condition.engine_quality - static_cast<float>(engine_wear_pending));
                engine_wear_pending = 0.0;
            }
        }
        else
            condition.oil_temperature += (ambient_temperature - condition.oil_temperature) * (1.0f - expf(-dt / 600.0f));
        float roughness = 0.0f;
        for (const auto& wheel : wheels) roughness += fabsf(wheel.compression_velocity);
        chassis_wear_pending += static_cast<double>(km) * (1.0 + PxMin(roughness, 30.0f)) / 100000.0;
        if (chassis_wear_pending >= 0.00001)
        {
            condition.chassis_quality = PxMax(0.0f, condition.chassis_quality - static_cast<float>(chassis_wear_pending));
            chassis_wear_pending = 0.0;
        }
        nitrous_delivery = 0.0f;
    }


    namespace
    {
        void select_part(active_upgrades& selected, const tuning_profile::part& part, int stage)
        {
            selected.stages[part.key] = stage;
            if (stage > 0 && !part.excludes.empty()) selected.stages.erase(part.excludes);
        }
    }

    const tuning_profile::part* tuning_profile::find_part(const std::string& key) const
    {
        for (const auto& entry : parts)
            if (entry.key == key) return &entry;
        return nullptr;
    }

    const tuning_profile::setting* tuning_profile::find_setting(const std::string& key) const
    {
        for (const auto& entry : settings)
            if (entry.key == key) return &entry;
        return nullptr;
    }

    int Simulation::get_upgrade_stage(const std::string& part) const
    {
        return profile.find_part(part) ? upgrades.stage(part) : -1;
    }

    int Simulation::get_upgrade_stage_max(const std::string& part) const
    {
        const auto* entry = profile.find_part(part);
        return entry ? entry->maximum : 0;
    }

    bool Simulation::set_upgrade_stage(const std::string& part, int stage)
    {
        const auto* entry = profile.find_part(part);
        if (!entry || stage < 0 || stage > entry->maximum ||
            (body && body->getLinearVelocity().magnitude() > 0.5f)) return false;
        if (upgrades.stage(part) == stage) return true;

        active_upgrades candidate = upgrades;
        select_part(candidate, *entry, stage);
        if (!apply_tuning(candidate)) return false;
        if (entry->replace_tires) reset_tire_wear();
        return true;
    }

    float Simulation::get_upgrade_setting(const std::string& setting) const
    {
        const auto* entry = profile.find_setting(setting);
        if (!entry) return 0.0f;
        if (entry->field) return spec.*(entry->field);
        if (entry->gear >= 2 && entry->gear < spec.gear_count) return spec.gear_ratios[entry->gear];
        auto it = upgrades.settings.find(setting);
        return it == upgrades.settings.end() ? entry->fallback : it->second;
    }

    bool Simulation::set_upgrade_setting(const std::string& setting, float value)
    {
        const auto* entry = profile.find_setting(setting);
        if (!entry || !std::isfinite(value) || upgrades.stage(entry->part) < entry->min_stage ||
            (body && body->getLinearVelocity().magnitude() > 0.5f)) return false;

        active_upgrades candidate = upgrades;
        candidate.settings[setting] = PxClamp(value, entry->minimum, entry->maximum);
        return apply_tuning(candidate);
    }


    bool Simulation::save_tuning(const std::string& path) const
    {
        auto save = make_tuning_save(path);
        return save && save();
    }

    void Simulation::write_tuning(pugi::xml_document& doc) const
    {
        auto root = doc.append_child("garage");
        root.append_attribute("version") = 1;
        root.append_attribute("car") = base_spec.name ? base_spec.name : "";
        for (const auto& part : profile.parts)
        {
            auto node = root.append_child("part");
            node.append_attribute("key") = part.key.c_str();
            node.append_attribute("stage") = upgrades.stage(part.key);
        }
        // Save the driver's inputs. The profile may apply further modifiers to the resulting spec.
        for (const auto& [key, value] : upgrades.settings)
        {
            auto node = root.append_child("setting");
            node.append_attribute("key") = key.c_str();
            node.append_attribute("value") = value;
        }
        auto state = root.append_child("condition");
        state.append_attribute("oil") = condition.oil_quality;
        state.append_attribute("temperature") = condition.oil_temperature;
        state.append_attribute("chassis") = condition.chassis_quality;
        state.append_attribute("engine") = condition.engine_quality;
        state.append_attribute("tires") = get_tire_wear();
        state.append_attribute("km") = condition.distance_km;
        state.append_attribute("oil_km") = condition.oil_distance_km;
        state.append_attribute("nitrous") = condition.nitrous_kg;
    }

    std::function<bool()> Simulation::make_tuning_save(const std::string& path) const
    {
        if (path.empty()) return {};
        auto doc = std::make_shared<pugi::xml_document>();
        write_tuning(*doc);
        return [doc, path]()
        {
            const std::string temporary = path + ".tmp";
            if (!doc->save_file(temporary.c_str())) return false;
            // Replace atomically so a crash cannot truncate the last good garage.
#ifdef _WIN32
            const bool renamed = MoveFileExA(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
            std::error_code rename_error;
            std::filesystem::rename(temporary, path, rename_error);
            const bool renamed = !rename_error;
#endif
            if (!renamed)
            {
                std::error_code error;
                std::filesystem::remove(temporary, error);
                return false;
            }
            return true;
        };
    }

    bool Simulation::load_tuning(const std::string& path)
    {
        pugi::xml_document doc;
        return doc.load_file(path.c_str()) && read_tuning(doc);
    }

    bool Simulation::read_tuning(const pugi::xml_document& doc)
    {
        if (body && body->getLinearVelocity().magnitude() > 0.5f) return false;
        auto root = doc.child("garage");
        if (root.attribute("version").as_int() != 1 ||
            std::string(root.attribute("car").as_string()) != (base_spec.name ? base_spec.name : "")) return false;
        if (!has_tuning_profile() && root.child("part")) return false;
        const auto previous_condition = condition;
        active_upgrades loaded;
        for (auto node : root.children("part"))
        {
            if (const auto* part = profile.find_part(node.attribute("key").as_string()))
                select_part(loaded, *part, PxClamp(node.attribute("stage").as_int(), 0, part->maximum));
        }
        for (auto node : root.children("setting"))
        {
            const std::string key = node.attribute("key").as_string();
            const float value = node.attribute("value").as_float();
            if (!std::isfinite(value)) return false;
            if (const auto* setting = profile.find_setting(key))
                loaded.settings[key] = PxClamp(value, setting->minimum, setting->maximum);
        }
        vehicle_condition restored;
        auto state = root.child("condition");
        restored.oil_quality = state.attribute("oil").as_float(1.0f);
        restored.oil_temperature = state.attribute("temperature").as_float(20.0f);
        restored.chassis_quality = state.attribute("chassis").as_float(1.0f);
        restored.engine_quality = state.attribute("engine").as_float(1.0f);
        restored.distance_km = state.attribute("km").as_double();
        restored.oil_distance_km = state.attribute("oil_km").as_double();
        restored.nitrous_kg = state.attribute("nitrous").as_float();
        if (!set_condition(restored)) return false;
        if (apply_tuning(loaded))
        {
            set_tire_wear(state.attribute("tires").as_float()); // older saves did not keep the tyres, they load as new
            return true;
        }
        condition = previous_condition;
        return false;
    }


    car_preset Simulation::preview_upgrade_stage(const std::string& part, int stage)
    {
        active_upgrades candidate = upgrades;
        if (const auto* entry = profile.find_part(part))
            select_part(candidate, *entry, PxClamp(stage, 0, entry->maximum));
        car_preset result;
        tuning_effects preview;
        return build_tuning(candidate, result, preview) ? result : spec;
    }


    void Simulation::get_peak_output(float& power_kw, float& power_rpm, float& torque_nm, float& torque_rpm, const car_preset* candidate) const
    {
            const car_preset& engine = candidate ? *candidate : spec;
            power_kw = power_rpm = torque_nm = torque_rpm = 0.0f;
            const float top = PxMax(engine.engine_redline_rpm, engine.engine_idle_rpm + 100.0f);
            for (float rpm = PxMax(engine.engine_idle_rpm, 500.0f); rpm <= top; rpm += 50.0f)
            {
                // the same full load path the powertrain integrates, at steady boost
                const float omega    = rpm * PxTwoPi / 60.0f;
                const float friction = mechanical_loss(engine, omega);
                const float gross = gross_torque(engine, base_spec, rpm, friction);
                const float net = gross * charge_density_ratio(engine, get_boost_target(1.0f, rpm, &engine)) - friction - engine_oil_loss(omega, engine);
                if (net > torque_nm)
                {
                    torque_nm  = net;
                    torque_rpm = rpm;
                }
                const float kw = net * omega / 1000.0f;
                if (kw > power_kw)
                {
                    power_kw  = kw;
                    power_rpm = rpm;
                }
            }
    }


    bool Simulation::build_tuning(const active_upgrades& selected, car_preset& candidate, tuning_effects& result) const
    {
        candidate = base_spec;
        if (profile.apply && !profile.apply(profile, base_spec, selected, candidate, result)) return false;

        candidate.mass = PxMax(candidate.mass, 200.0f);
        candidate.engine_peak_torque = PxMax(candidate.engine_peak_torque, 0.0f);
        candidate.engine_redline_rpm = PxMax(candidate.engine_redline_rpm, candidate.engine_idle_rpm + 100.0f);
        candidate.tire_friction = PxMax(candidate.tire_friction, 0.1f);

        // Compare at the wheels. Different pinions can give identical gear pairs different road speeds.
        // Preserve shift RPM when the gear or the final drive changes.
        for (int g = 2; g < candidate.gear_count; ++g)
        {
            if (g > 2 && candidate.overall_ratio(g) >= candidate.overall_ratio(g - 1)) return false;
            const float up = fabsf(candidate.overall_ratio(g));
            if (up > 0.01f)
            {
                const float k = fabsf(base_spec.overall_ratio(g)) / up;
                candidate.upshift_speed_base[g] *= k;
                candidate.upshift_speed_sport[g] *= k;
            }
            const int below = g > 2 ? g - 1 : g;
            const float down = fabsf(candidate.overall_ratio(below));
            if (down > 0.01f)
                candidate.downshift_speeds[g] *= fabsf(base_spec.overall_ratio(below)) / down;
        }
        return true;
    }

    bool Simulation::apply_tuning(const active_upgrades& selected)
    {
        car_preset candidate;
        tuning_effects derived;
        if (!build_tuning(selected, candidate, derived)) return false;

        const car_preset previous = spec;
        const config previous_config = cfg;
        apply_car_spec(candidate, false);

        // Driver overrides survive a parts change. Removing a replacement differential restores the original.
        spec.abs_enabled = previous.abs_enabled;
        spec.tc_enabled = previous.tc_enabled;
        spec.yaw_control_enabled = previous.yaw_control_enabled;
        spec.drs_enabled = previous.drs_enabled;
        spec.assists = previous.assists;
        spec.abs_slip_threshold = previous.abs_slip_threshold;
        spec.abs_release_rate = previous.abs_release_rate;
        spec.abs_pulse_frequency = previous.abs_pulse_frequency;
        spec.tc_slip_threshold = previous.tc_slip_threshold;
        spec.tc_power_reduction = previous.tc_power_reduction;
        spec.tc_response_rate = previous.tc_response_rate;
        if (!derived.replaces_differential)
            spec.diff_type = effects.replaces_differential ? base_spec.diff_type : previous.diff_type;

        if (body && !rebuild_vehicle_geometry())
        {
            spec = previous;
            cfg = previous_config;
            compute_constants();
            update_fallback_chassis();
            update_mass_properties();
            SP_LOG_ERROR("failed to rebuild vehicle upgrades");
            return false;
        }
        upgrades = selected;
        effects = derived;
        return true;
    }

    bool Simulation::reset_upgrades()
    {
        return apply_tuning({});
    }


    void Simulation::set_throttle(float v)
    { input_target.throttle  = PxClamp(v, 0.0f, 1.0f); }


    void Simulation::set_brake(float v)
    { input_target.brake     = PxClamp(v, 0.0f, 1.0f); }


    void Simulation::set_steering(float v, bool direct_rack)
    {
        input_target.steering = PxClamp(v, -1.0f, 1.0f);
        input_target.direct_rack = direct_rack;
    }


    void Simulation::set_handbrake(float v)
    { input_target.handbrake = PxClamp(v, 0.0f, 1.0f); }


    bool Simulation::start_input_script(const std::vector<input_keyframe>& keyframes, bool record)
    {
        if (keyframes.empty())
        {
            return false;
        }
        for (size_t i = 0; i < keyframes.size(); i++)
        {
            const input_keyframe& keyframe = keyframes[i];
            bool finite = std::isfinite(keyframe.time) && std::isfinite(keyframe.throttle) && std::isfinite(keyframe.brake) && std::isfinite(keyframe.steering) && std::isfinite(keyframe.handbrake);
            if (!finite || keyframe.time < 0.0f || (i > 0 && keyframe.time < keyframes[i - 1].time))
            {
                return false;
            }
        }
        stop_input_script();
        input_script = keyframes;
        input_script_time = 0.0f;
        input_script_recording = record;
        if (record)
        {
            // a fresh file, so the csv clock starts with the script
            set_log_to_file(false);
            set_log_to_file(true);
            if (!open_telemetry_if_needed())
            {
                set_log_to_file(false);
                input_script.clear();
                return false;
            }
        }
        input_script_active = true;
        return true;
    }


    void Simulation::stop_input_script()
    {
        if (input_script_active && input_script_recording)
        {
            set_log_to_file(false);
        }
        input_script_active = false;
        input_script_recording = false;
    }


    void Simulation::advance_input_script(float dt)
    {
        const input_keyframe* current = &input_script.front();
        for (const input_keyframe& keyframe : input_script)
        {
            if (keyframe.time > input_script_time)
            {
                break;
            }
            current = &keyframe;
        }
        // nothing is applied before the first keyframe is due
        if (current->time <= input_script_time)
        {
            set_throttle(current->throttle);
            set_brake(current->brake);
            set_steering(current->steering);
            set_handbrake(current->handbrake);
        }
        if (input_script_time >= input_script.back().time)
        {
            stop_input_script();
            return;
        }
        input_script_time += dt;
    }


    void Simulation::set_parked(bool enabled)
    {
        if (parked == enabled) return;
        parked = enabled;
        if (parked)
        {
            input_target = {};
            input = {};
            input.handbrake = 1.0f;
            reverse_request_timer = 0.0f;
        }
        else
        {
            update_parking_hold();
        }
    }


    void Simulation::update_parking_hold()
    {
        if (!body) return;

        // Only unoccupied parked vehicles get a spawn hold. When driven,
        // the calipers and tire patches must carry the slope load.
        bool hold = parked && body->getLinearVelocity().magnitudeSquared() < 1.0f;
        for (int i = 0; i < wheel_count; ++i)
        {
            hold = hold && wheels[i].grounded
                && ground_point_velocity(wheels[i]).magnitudeSquared() < 0.0001f;
        }
        const PxRigidDynamicLockFlags original = body->getRigidDynamicLockFlags();
        PxRigidDynamicLockFlags locks = original & ~parking_locks;
        parking_locks = PxRigidDynamicLockFlags();
        if (hold)
        {
            const PxRigidDynamicLockFlags hold_locks = PxRigidDynamicLockFlag::eLOCK_LINEAR_X
                | PxRigidDynamicLockFlag::eLOCK_LINEAR_Z | PxRigidDynamicLockFlag::eLOCK_ANGULAR_Y;
            parking_locks = hold_locks & ~locks;
            locks |= hold_locks;
        }
        if (locks != original)
        {
            body->setRigidDynamicLockFlags(locks);
            if (hold)
            {
                const PxVec3 velocity = body->getLinearVelocity();
                const PxVec3 angular_velocity = body->getAngularVelocity();
                body->setLinearVelocity(PxVec3(0, velocity.y, 0));
                body->setAngularVelocity(PxVec3(angular_velocity.x, 0, angular_velocity.z));
            }
        }
    }


    void Simulation::update_input(float dt)
    {
            if (input_script_active)
            {
                advance_input_script(dt);
            }

            update_steering(dt);
            if (parked)
            {
                input.throttle = input.brake = 0;
                input.handbrake = 1;
                return;
            }

            // Limit the opening rate by the remaining pedal travel. A small
            // squeeze can reach the requested position without the long tail
            // of a full stroke. Full application and immediate lift are unchanged.
            const float opening = exp_decay(spec.throttle_smoothing, dt);
            input.throttle = PxMin(input_target.throttle, lerp(input.throttle, 1.0f, opening));

            // Automatic reverse maps the other pedal to the same throttle.
            // When braking, limit master-cylinder pressure rise before ABS.
            const float available = is_brake_reverse_throttle()
                ? lerp(input.brake, 1.0f, opening)
                : input.brake + spec.brake_smoothing * dt;
            input.brake = PxMin(input_target.brake, available);

            input.handbrake = input_target.handbrake;
    }


    void Simulation::mount_dyno(bool mounted)
    {
        if (dyno.mounted == mounted) return;
        if (!mounted) stop_dyno();
        dyno.mounted = mounted;
        set_simulation_enabled(!mounted);
        reset_drivetrain_transients();
        input = {}; input_target = {};
        for (auto& w : wheels) w.angular_velocity = 0;
        if (mounted)
        {
            dyno.start_rpm = PxMax(spec.engine_idle_rpm * 1.5f, 1500.0f);
            dyno.end_rpm = spec.engine_redline_rpm - 100;
            dyno.gear = PxMin(4, spec.gear_count - 1);
        }
    }

    bool Simulation::start_dyno()
    {
        if (!dyno.mounted || !body || dyno.running || dyno.gear < 2 || dyno.gear >= spec.gear_count
            || !std::isfinite(dyno.start_rpm) || !std::isfinite(dyno.end_rpm)
            || !std::isfinite(dyno.sweep_seconds) || !std::isfinite(dyno.throttle)
            || dyno.start_rpm < spec.engine_idle_rpm || dyno.end_rpm <= dyno.start_rpm
            || dyno.end_rpm >= spec.engine_redline_rpm || dyno.sweep_seconds < 1 || dyno.sweep_seconds > 120
            || dyno.throttle < 0 || dyno.throttle > 1)
        {
            dyno.status = "Invalid test settings (RPM range, forward gear, duration or throttle)";
            return false;
        }
        reset_drivetrain_transients();
        input = {}; input_target = {};
        current_gear = dyno.gear;
        clutch = 1;
        engine_rpm = dyno.start_rpm;
        gearbox_input_angular_velocity = engine_rpm * PxTwoPi / 60;
        dyno.car_name = spec.name;
        dyno.run_gear = dyno.gear;
        dyno.run_ratio = spec.gear_ratios[dyno.gear];
        dyno.run_final_drive = spec.output_ratio(dyno.gear);
        dyno.time = dyno.sample_clock = 0;
        dyno.samples.clear();
        dyno.samples.reserve(6200);
        dyno.export_path.clear();
        dyno.status = "Conditioning for 2 seconds";
        dyno.running = true;
        return true;
    }

    void Simulation::stop_dyno()
    {
        const bool was_running = dyno.running;
        dyno.running = false;
        input = {}; input_target = {};
        reset_drivetrain_transients();
        for (auto& w : wheels) { w.angular_velocity = 0; w.net_torque = w.drive_torque = 0; }
        if (was_running)
        {
            dyno.status = "Stopped; partial run retained";
            const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
            export_dyno("car_dyno_" + std::to_string(stamp) + ".csv");
        }
    }

    void Simulation::tick_dyno(float dt)
    {
        if (!dyno.running) return;
        const int steps = integration_steps(dt);
        const float h = dt / steps;
        for (int step = 0; step < steps && dyno.running; ++step)
        {
            dyno.time += h;
            const float progress = PxClamp((dyno.time - 2.0f) / dyno.sweep_seconds, 0.0f, 1.0f);
            const float target = dyno.start_rpm + (dyno.sweep ? progress : 0) * (dyno.end_rpm - dyno.start_rpm);
            const float omega = target * PxTwoPi / (60 * spec.overall_ratio(dyno.gear));
            input = {}; input.throttle = dyno.throttle;
            assisted_actuators = {}; assisted_actuators.engine_torque_scale = 1;
            for (int i = 0; i < wheel_count; ++i)
            {
                auto& w = wheels[i];
                // Both dyno rollers impose the same surface speed.
                w.angular_velocity = is_driven(i) ? omega * get_driven_wheel_radius() / cfg.wheel_radius_for(i) : 0;
                w.net_torque = w.drive_torque = 0;
                // Actors are disabled on the stand, but their poses drive wheel visuals.
                if (auto* actor = multibody.corners[i].wheel_body)
                {
                    auto pose = actor->getGlobalPose();
                    pose.q = (body->getGlobalPose().q * PxQuat(w.angular_velocity * h, PxVec3(1, 0, 0))
                        * body->getGlobalPose().q.getConjugate() * pose.q).getNormalized();
                    actor->setGlobalPose(pose);
                }
            }
            turn_shaft_poses(h);
            update_vehicle_condition(h);
            integrate_powertrain(h);
            advance_visual_rotations(h);
            dyno.sample_clock += h;
            if (dyno.sample_clock >= 0.02f)
            {
                dyno.sample_clock -= 0.02f;
                dyno_sample sample = {dyno.time, target, engine_rpm, omega * 60 / PxTwoPi, input.throttle,
                    engine_output_torque, engine_output_torque * engine_rpm * PxTwoPi / 60000,
                    axle_drive_torque, axle_drive_torque * omega / 1000, motor_torque,
                    motor_torque * omega * spec.final_drive / 1000, boost_pressure,
                    static_cast<float>(battery.energy_j / PxMax(spec.battery_capacity_kwh * 3600000.0f, 1.0f)),
                    engine_rpm - gearbox_input_angular_velocity * 60 / PxTwoPi,
                    engine_net_output_torque, engine_net_output_torque * engine_rpm * PxTwoPi / 60000};
                if (!std::isfinite(sample.rpm) || !std::isfinite(sample.axle_kw) || !std::isfinite(sample.combustion_kw))
                {
                    stop_dyno();
                    dyno.status = "Aborted: non-finite drivetrain output";
                    return;
                }
                dyno.samples.push_back(sample);
            }
            if (dyno.time >= 2) dyno.status = dyno.sweep ? "Sweeping" : "Holding shaft speed";
            if (dyno.time >= dyno.sweep_seconds + 2)
            {
                stop_dyno();
                if (!dyno.export_path.empty()) dyno.status = "Complete; CSV saved";
            }
        }
    }

    bool Simulation::export_dyno(const std::string& path)
    {
        FILE* output = nullptr;
        if (dyno.samples.empty() || fopen_s(&output, path.c_str(), "w") != 0 || !output)
        {
            dyno.status = "CSV export failed (empty run or unwritable path)";
            return false;
        }
        std::string quoted_name;
        for (char c : dyno.car_name) { quoted_name += c; if (c == '"') quoted_name += '"'; }
        fprintf(output, "car,fixture,gear,gear_ratio,final_drive,time_s,conditioning,target_rpm,engine_rpm,wheel_rpm,throttle,combustion_nm,combustion_kw,axle_nm,axle_kw,motor_nm,motor_kw,boost_bar,battery_soc,clutch_slip_rpm,engine_net_nm,engine_net_kw\n");
        for (const auto& s : dyno.samples)
            fprintf(output, "\"%s\",speed_controlled_hub,%d,%.6f,%.6f,%.4f,%d,%.3f,%.3f,%.3f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.5f,%.3f,%.4f,%.4f\n",
                quoted_name.c_str(), dyno.run_gear - 1, dyno.run_ratio, dyno.run_final_drive,
                s.time, s.time < 2 ? 1 : 0, s.target_rpm, s.rpm, s.wheel_rpm, s.throttle,
                s.combustion_nm, s.combustion_kw, s.axle_nm, s.axle_kw, s.motor_nm, s.motor_kw,
                s.boost_bar, s.battery_soc, s.clutch_slip_rpm, s.engine_net_nm, s.engine_net_kw);
        const bool written = ferror(output) == 0;
        const bool closed = fclose(output) == 0;
        if (written && closed) { dyno.export_path = path; return true; }
        dyno.status = "CSV write failed";
        return false;
    }

    void Simulation::update_contact_give(float dt)
    {
        const PxTransform pose = body->getGlobalPose();
        if (!pose.isFinite())
        {
            give.active = false;
            for (contact_give& rim : rim_give) rim.active = false;
            return;
        }
        const float radius = PxMin(cfg.front_wheel_radius, cfg.rear_wheel_radius);
        give.forward       = pose.q.getBasisVector2();
        give.body.normal   = pose.q.getBasisVector1();
        give.body.offset   = give.body.normal.dot(pose.transform(PxVec3(0.0f, aero_road_y, 0.0f)));
        for (int axle = 0; axle < 2; axle++)
        {
            // tires in the air say nothing about the ground, the body plane stands in
            give.axle[axle] = give.body;
            PxVec3 normal   = PxVec3(0.0f);
            PxVec3 point    = PxVec3(0.0f);
            int grounded    = 0;
            for (int i = axle * 2; i < axle * 2 + 2; i++)
            {
                if (wheels[i].grounded && is_finite_vec(wheels[i].contact_normal) && is_finite_vec(wheels[i].contact_point))
                {
                    normal += wheels[i].contact_normal;
                    point  += wheels[i].contact_point;
                    grounded++;
                }
            }
            if (grounded > 0 && normal.normalize() > 0.5f)
            {
                give.axle[axle].normal = normal;
                give.axle[axle].offset = normal.dot(point / static_cast<float>(grounded));
            }
        }
        const float clearance = -(cfg.suspension_height + 0.18f) - aero_road_y; // the floor of the chassis hulls
        give.step_height   = PxClamp(PxMax(radius * contact_give_tuning::step_radius_ratio, clearance + contact_give_tuning::nose_rise), contact_give_tuning::step_height_min, contact_give_tuning::step_height_max);
        give.lift_force    = cfg.mass * 9.81f * contact_give_tuning::lift_g;
        give.dt            = dt;
        give.active        = true;
        for (int i = 0; i < wheel_count; i++)
        {
            rim_give[i]            = give;
            rim_give[i].soil_depth = wheels[i].grounded ? wheels[i].soil_sink : 0.0f;
        }
    }

    void Simulation::tick(float dt)
    {
#ifdef SPARTAN_VALIDATION_SHAFT_WORK
            // Sleeping and disabled vehicles can skip the drivetrain entirely.
            shaft_output_work = shaft_output_impulse = 0;
#endif
            for (auto& corner : multibody.corners) corner.forces = {};
            for (auto& wheel : wheels) wheel.force_debug = {};
            if (!body || !std::isfinite(dt) || dt <= 0.0f)
            {
                return;
            }

            if (dyno.mounted)
            {
                tick_dyno(dt);
                return;
            }

            update_contact_give(dt);
            PxVec3 position = body->getGlobalPose().p;
            if (position_valid && position.isFinite())
            {
                float distance = (position - previous_position).magnitude();
                if (distance > PxMax(2.0f, body->getLinearVelocity().magnitude() * dt * 3)) event_flags |= 16;
                else distance_m += distance;
            }
            previous_position = position; position_valid = true;
            for (int i = 0; i < wheel_count; ++i)
                if (multibody.corners[i].wheel_body) multibody.corners[i].wheel_body->userData = body->userData;
            // sanitize wheel state before it contaminates physx actors
            for (int i = 0; i < wheel_count; i++)
            {
                if (sanitize_wheel_state(i))
                {
                    event_flags |= 8;
                    if (!suspension_recovery_latched)
                    {
                        SP_LOG_WARNING("car::tick: scrubbed non finite state from wheel %d before tick", i);
                    }
                }
            }

            // reset invalid body state before it contaminates every wheel
            {
                PxTransform pose = body->getGlobalPose();
                PxVec3 lin = body->getLinearVelocity();
                PxVec3 ang = body->getAngularVelocity();
                bool pose_bad = !is_finite_vec(pose.p) || !std::isfinite(pose.q.x) || !std::isfinite(pose.q.y) || !std::isfinite(pose.q.z) || !std::isfinite(pose.q.w);
                bool lin_bad  = !is_finite_vec(lin);
                bool ang_bad  = !is_finite_vec(ang);
                bool mechanism_bad = false;
                for (int i = 0; i < multibody.actor_count && !mechanism_bad; i++)
                {
                    if (PxRigidDynamic* actor = multibody.actors[i])
                    {
                        mechanism_bad = !actor->getGlobalPose().isFinite() || !is_finite_vec(actor->getLinearVelocity()) || !is_finite_vec(actor->getAngularVelocity());
                    }
                }
                if (!pose_bad && !mechanism_bad)
                {
                    last_finite_chassis_pose = pose;
                    last_finite_chassis_pose_valid = true;
                    suspension_recovery_latched = false;
                }
                else
                {
                    invalidate_precomputed_probes();
                    const PxTransform recovered = last_finite_chassis_pose_valid ? last_finite_chassis_pose : PxTransform(PxVec3(0.0f, 1.0f, 0.0f));
                    if (pose_bad)
                    {
                        body->setGlobalPose(recovered);
                    }
                    if (!suspension_recovery_latched)
                    {
                        SP_LOG_WARNING("car::tick: chassis state is non finite, restoring the last finite pose");
                        // moving only the chassis leaves the suspension behind and its joints explode on the next step
                        if (multibody.initialized)
                        {
                            body->setLinearVelocity(PxVec3(0));
                            body->setAngularVelocity(PxVec3(0));
                            lin_bad = ang_bad = false;
                            if (!rebuild_multibody(false))
                            {
                                suspension_recovery_latched = true;
                            }
                        }
                        else
                        {
                            suspension_recovery_latched = true;
                        }
                    }
                    else if (lin_bad || ang_bad)
                    {
                        body->setLinearVelocity(PxVec3(0));
                        body->setAngularVelocity(PxVec3(0));
                        lin_bad = ang_bad = false;
                    }
                }
                if (lin_bad)
                {
                    SP_LOG_WARNING("car::tick: body linear velocity is non finite, zeroing");
                    body->setLinearVelocity(PxVec3(0));
                }
                if (ang_bad)
                {
                    SP_LOG_WARNING("car::tick: body angular velocity is non finite, zeroing");
                    body->setAngularVelocity(PxVec3(0));
                }
                if (!std::isfinite(prev_velocity.x) || !std::isfinite(prev_velocity.y) || !std::isfinite(prev_velocity.z))
                {
                    prev_velocity = PxVec3(0);
                }
            }

            // caller supplies the fixed step duration
            const float previous_brake = input.brake;
            const float previous_handbrake = input.handbrake;
            update_input(dt);
            // Releasing a held brake can start motion on a grade with
            // no throttle or steering input to wake the assembly.
            const bool brake_changed = input.brake != previous_brake || input.handbrake != previous_handbrake;
            PxScene* scene = body->getScene();
            if (!scene)
            {
                return;
            }

            // Sample releases even while the parked drivetrain is asleep.
            // A brake application that started in motion must remain braking
            // through standstill. Release and press again to request reverse.
            if (input.brake <= spec.input_deadzone || is_in_reverse())
                braking_to_stop = false;
            else if (body->getLinearVelocity().magnitudeSquared() > 1.0f)
                braking_to_stop = true;

            const float steering_position = input_target.direct_rack
                ? copysignf(powf(fabsf(input.steering), spec.steering_linearity), input.steering) : input.steering;
            bool steering_adjusting = fabsf(input_target.steering - steering_position) > 0.001f;
            // In automatic mode the brake pedal drives in reverse, and past the
            // reverse request threshold it shifts there after a stop. Below that
            // a held brake only holds the car, so it may sleep on the pedal.
            bool brake_drives = input.brake > spec.input_deadzone && (is_brake_reverse_throttle() || (!manual_shifting && !braking_to_stop && input.brake > 0.8f));
            // The engine still excites the mounts at a standstill with the clutch open.
            bool motion_requested = input.throttle > spec.input_deadzone || brake_changed || brake_drives || steering_adjusting ||
                starter_requested || (!parked && engine_running && multibody.engine_block);
            update_vehicle_condition(dt);

            // Apply the same thermal boundary conditions to moving, parked
            // and sleeping cars, including wind and a rising ambient.
            const float brake_ambient = environment_enabled ? ambient_temperature : spec.brake_ambient_temp;
            const float airspeed = (body->getLinearVelocity() - wind_velocity).magnitude();
            for (int i = 0; i < wheel_count; ++i)
            {
                const float radius = spec.disc_radius(is_front(i), cfg.wheel_radius_for(i));
                wheels[i].brake_temp = brake_temperature_after_cooling(spec, radius, wheels[i].brake_temp, brake_ambient, airspeed, dt);
            }
            if (vehicle_sleeping)
            {
                // Tire actors use queries, not rigid collision contacts. PhysX
                // cannot automatically wake them when a queried support moves.
                // Static support cannot move and is only removed between physics batches, so it
                // is re-probed in a new batch once 16 steps have passed, or every 4th step without
                // one. Between probes the contact actors may be stale and are not read.
                const bool batch_changed = static_collision_revision == 0 || static_collision_revision != sleep_probe_revision;
                const int probe_interval = static_collision_revision == 0 ? 4 : 16;
                const bool probe = !sleep_support_static || (++sleep_probe_step >= probe_interval && batch_changed);
                bool externally_awake = !body->isSleeping();
                if (probe)
                {
                    sleep_probe_step = 0;
                    sleep_probe_revision = static_collision_revision;
                    update_suspension(scene, dt, false);
                    update_parking_hold();
                    sleep_support_static = true;
                    for (int i = 0; i < wheel_count; i++)
                    {
                        externally_awake = externally_awake || !wheels[i].grounded
                            || ground_point_velocity(wheels[i]).magnitudeSquared() > 0.0001f;
                        for (int r = 0; r < wheels[i].row_count; r++)
                        {
                            if (!wheels[i].contacts[r].hit || wheels[i].contacts[r].load <= 0.0f)
                            {
                                continue;
                            }
                            const PxRigidActor* support = wheels[i].contacts[r].actor;
                            sleep_support_static = sleep_support_static && (!support || support->is<PxRigidStatic>());
                        }
                    }
                }
                for (int i = 0; i < multibody.actor_count && !externally_awake; i++)
                {
                    PxRigidDynamic* actor = multibody.actors[i];
                    externally_awake = actor && !actor->isSleeping();
                }
                // Compare with the last settled wind so gradual gusts accumulate.
                // Ignore changes smaller than the drag model's speed threshold.
                const bool wind_changed = (wind_velocity - sleep_wind_velocity).magnitudeSquared() > 0.5f * 0.5f;
                if (motion_requested || externally_awake || wind_changed)
                {
                    wake_vehicle_assembly();
                }
                else
                {
                    const float shares[3] = { 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f };
                    for (int i = 0; i < wheel_count; i++)
                    {
                        auto& w = wheels[i];
                        const float width = cfg.wheel_width_for(i);
                        const float capacity = tread_heat_capacity(spec, cfg.wheel_radius_for(i), width);
                        integrate_tire_thermal(w.thermal, spec, capacity, shares, w.tread_phase, nullptr, 0.0f, wind_velocity.magnitude(), dt,
                            environment_enabled ? ambient_temperature : NAN, environment_enabled ? road_temperature : NAN,
                            w.grounded ? w.contact_patch_length * w.contact_patch_width : 0.0f, PxClamp(w.water_depth / 0.0005f, 0.0f, 1.0f));
                    }
                    // The turbo still coasts down when the chassis sleeps.
                    if (boost_pressure > 0)
                        update_boost(0, engine_rpm, dt);
                    integrate_hybrid(spec, battery, 0, dt, (environment_enabled ? ambient_temperature : spec.brake_ambient_temp));
                    update_tire_condition();
                    tick_telemetry(dt, body->getLinearVelocity().magnitude() * 3.6f);
                    return;
                }
            }

            PxTransform pose = body->getGlobalPose();
            PxVec3 fwd = pose.q.rotate(PxVec3(0, 0, 1));
            PxVec3 vel = body->getLinearVelocity();
            float forward_speed = vel.dot(fwd);
            float speed_kmh = vel.magnitude() * 3.6f;

            // Filter the road acceleration for shift prediction and telemetry.
            PxVec3 right = pose.q.rotate(PxVec3(1, 0, 0));
            PxVec3 accel_vec = (vel - prev_velocity) / PxMax(dt, 0.001f);
            float raw_accel = accel_vec.dot(fwd);
            float raw_lat_accel = accel_vec.dot(right);
            constexpr float acceleration_filter_rate = 20.0f;
            longitudinal_accel = lerp(longitudinal_accel, raw_accel, exp_decay(acceleration_filter_rate, dt));
            lateral_accel      = lerp(lateral_accel, raw_lat_accel, exp_decay(acceleration_filter_rate, dt));
            prev_velocity = vel;

            refresh_wheel_actor_state();
            turn_propshafts();
            for (int i = 0; i < wheel_count; i++)
            {
                wheels[i].net_torque = 0.0f;
                wheels[i].drive_torque = 0.0f;
                wheels[i].brake_torque = 0.0f;
            }

            update_multibody(dt);
            update_suspension(scene, dt);
            update_parking_hold();
            update_tire_condition();
            apply_drivetrain(forward_speed * 3.6f, dt);
            update_handbrake();
            advance_visual_rotations(dt);

            apply_tire_forces(dt);
            apply_self_aligning_torque();

            apply_aero_and_resistance();
            // Keep the low-speed settling tolerance, but never park at a jump
            // apex, during body rotation/wheelspin, or on a moving support.
            // Finish shifts and let a free-revving crank settle before
            // suspending integration, to the nearest reported rpm.
            bool driver_idle = !motion_requested && !is_shifting && engine_rpm <= spec.engine_idle_rpm + 0.5f;
            bool supported_and_quiet = body->getAngularVelocity().magnitudeSquared() < 0.0025f;
            for (int i = 0; i < wheel_count; i++)
            {
                supported_and_quiet = supported_and_quiet && wheels[i].grounded
                    && fabsf(wheels[i].angular_velocity) < 0.5f
                    && ground_point_velocity(wheels[i]).magnitudeSquared() < 0.0001f;
            }
            if (driver_idle && supported_and_quiet && (vel.magnitude() < 0.08f || vehicle_assembly_is_settled()))
            {
                vehicle_sleep_timer += dt;
                if (vehicle_sleep_timer >= 0.35f)
                {
                    sleep_vehicle_assembly();
                }
            }
            else
            {
                vehicle_sleep_timer = 0.0f;
            }

            if (log_telemetry)
            {
                float wheel_surface_speed = get_average_driven_angular_velocity(false) * get_driven_wheel_radius() * 3.6f;
                SP_LOG_INFO("rpm=%.0f, speed=%.0f km/h, gear=%s%s, wheel_speed=%.0f km/h, throttle=%.0f%%",
                    engine_rpm, speed_kmh, get_gear_string(), is_shifting ? "(shifting)" : "",
                    wheel_surface_speed, input.throttle * 100.0f);
            }

            tick_telemetry(dt, speed_kmh);
    }


    float Simulation::get_speed_kmh()
    { return body ? body->getLinearVelocity().magnitude() * 3.6f : 0.0f; }


    float Simulation::get_throttle()
    { return input.throttle; }


    float Simulation::get_brake()
    { return input.brake; }


    float Simulation::get_steering()
    { return input.steering; }


    float Simulation::get_wheel_pneumatic_trail(int i)
    {
            if (!is_valid_wheel(i))
            {
                return 0.0f;
            }
            const wheel& w = wheels[i];
            if (spec.tire_model_type == static_cast<int>(tire_model::brush))
            {
                const float shear = w.lateral_force - w.camber_force;
                return fabsf(shear) > 1e-3f ? -w.brush_moment / shear
                    : evaluate_brush_trail(w.contact_patch_length * 0.5f, w.tire_saturation);
            }
            return evaluate_pneumatic_trail(spec, w.slip_angle, w.tire_load, w.condition_stiffness);
    }


    float Simulation::get_wheel_signed_trail(int i)
    {
        if (!is_valid_wheel(i) || !wheels[i].grounded) return 0;
        return get_wheel_pneumatic_trail(i) * wheels[i].trail_direction;
    }


    float Simulation::get_wheel_self_aligning_torque(int i)
    {
        if (!is_valid_wheel(i) || !wheels[i].grounded) return 0;
        const wheel& w = wheels[i];
        // Average moments directly. Mean force times trail at mean slip
        // is not the same impulse during lockup or a steering reversal.
        const float moment = spec.tire_model_type == static_cast<int>(tire_model::brush)
            ? w.brush_moment : -(w.lateral_force - w.camber_force) * get_wheel_pneumatic_trail(i);
        return (moment * w.trail_direction + w.turn_moment) * spec.self_align_gain;
    }


    void Simulation::set_wheel_rotation(int i, float v)
    {
            if (is_valid_wheel(i))
            {
                wheels[i].rotation = std::isfinite(v) ? v : 0.0f;
            }
    }


    void Simulation::set_wheel_angular_velocity(int i, float v)
    {
            if (is_valid_wheel(i))
            {
                float angular_velocity = std::isfinite(v) ? v : 0.0f;
                previous_axle_dt = 0;
                wheels[i].angular_velocity = angular_velocity;
                if (PxRigidDynamic* wheel_actor = multibody.corners[i].wheel_body)
                {
                    PxVec3 wheel_axis = wheel_actor->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f));
                    PxVec3 actor_velocity = wheel_actor->getAngularVelocity();
                    wheel_actor->setAngularVelocity(actor_velocity + wheel_axis * (angular_velocity - actor_velocity.dot(wheel_axis)));
                }
            }
    }


    float Simulation::get_handbrake()
    { return input.handbrake; }


    float Simulation::get_suspension_travel()
    { return cfg.suspension_travel; }


    float Simulation::get_wheel_compression(int i)
    { return is_valid_wheel(i) ? wheels[i].compression : 0.0f; }


    float Simulation::get_wheel_slip_angle(int i)
    { return is_valid_wheel(i) ? wheels[i].slip_angle : 0.0f; }


    float Simulation::get_wheel_slip_ratio(int i)
    { return is_valid_wheel(i) ? wheels[i].slip_ratio : 0.0f; }


    float Simulation::get_wheel_tire_load(int i)
    { return is_valid_wheel(i) ? wheels[i].tire_load : 0.0f; }


    float Simulation::get_wheel_friction_use(int i)
    { return is_valid_wheel(i) ? wheels[i].friction_use : 0.0f; }


    float Simulation::get_wheel_peak_lateral_force(int i)
    { return is_valid_wheel(i) ? wheels[i].peak_force_lat : 0.0f; }


    float Simulation::get_wheel_peak_longitudinal_force(int i)
    { return is_valid_wheel(i) ? wheels[i].peak_force_long : 0.0f; }


    float Simulation::get_wheel_lateral_force(int i)
    { return is_valid_wheel(i) ? wheels[i].lateral_force : 0.0f; }


    float Simulation::get_wheel_longitudinal_force(int i)
    { return is_valid_wheel(i) ? wheels[i].longitudinal_force : 0.0f; }


    float Simulation::get_wheel_angular_velocity(int i)
    { return is_valid_wheel(i) ? wheels[i].angular_velocity : 0.0f; }


    float Simulation::get_wheel_rotation(int i)
    { return is_valid_wheel(i) ? wheels[i].rotation : 0.0f; }


    float Simulation::get_wheel_effective_radius(int i)
    { return is_valid_wheel(i) ? wheels[i].effective_radius : 0.0f; }


    float Simulation::get_wheel_dynamic_camber(int i)
    { return is_valid_wheel(i) ? wheels[i].dynamic_camber : 0.0f; }


    float Simulation::get_wheel_dynamic_toe(int i)
    { return is_valid_wheel(i) ? wheels[i].dynamic_toe : 0.0f; }


    float Simulation::get_wheel_bump_steer(int i)
    { return is_valid_wheel(i) ? wheels[i].bump_steer : 0.0f; }


    float Simulation::get_wheel_motion_ratio(int i)
    { return is_valid_wheel(i) ? wheels[i].motion_ratio : 0.0f; }


    float Simulation::get_wheel_temperature(int i)
    { return is_valid_wheel(i) ? wheels[i].thermal.avg_surface() : 0.0f; }


    bool Simulation::is_wheel_grounded(int i)
    { return is_valid_wheel(i) && wheels[i].grounded; }


    float Simulation::get_wheel_suspension_force(int i)
    {
            return is_valid_wheel(i) ? spring_force[i] : 0.0f;
    }


    float Simulation::get_wheel_temp_grip_factor(int i)
    {
            return is_valid_wheel(i) ? wheels[i].condition_grip : 1.0f;
    }


    float Simulation::get_wheel_surface_temp(int i, int zone)
    {
            return (is_valid_wheel(i) && zone >= 0 && zone < 3) ? wheels[i].thermal.surface[zone] : 0.0f;
    }


    float Simulation::get_wheel_core_temp(int i)
    {
            return is_valid_wheel(i) ? wheels[i].thermal.core : 0.0f;
    }


    float Simulation::get_tire_pressure()
    { return spec.tire_pressure; }


    void Simulation::set_tire_pressure(float pressure_bar)
    {
        if (std::isfinite(pressure_bar))
            set_axle_tire_pressures(PxClamp(pressure_bar, 0.05f, 4.0f), 0.0f);
    }


    void Simulation::set_axle_tire_pressures(float front_bar, float rear_bar)
    {
        if (!std::isfinite(front_bar) || !std::isfinite(rear_bar))
            return;

        // Allow the full preset range when restoring factory pressures.
        spec.tire_pressure = PxClamp(front_bar, 0.05f, 6.0f);
        spec.rear_tire_pressure = rear_bar == 0 ? 0.0f : PxClamp(rear_bar, 0.05f, 6.0f);
        for (int i = 0; i < wheel_count; ++i)
            wheels[i].pressure_bar = hot_tire_pressure(spec, i, wheels[i].thermal.core, wheels[i].damage, ambient_pressure / 100000.0f);
        // Let a parked car settle onto the newly softened or stiffened tires.
        wake_vehicle_assembly();
    }


    float Simulation::get_tire_pressure_optimal()
    { return spec.tire_pressure_optimal; }


    float Simulation::get_chassis_visual_offset_y()
    {
            const float offset = 0.1f;
            return -(cfg.height * 0.5f + cfg.suspension_height) + offset;
    }


    // Existing XML and scripts use normalized strengths plus an enable
    // switch. Keep the last nonzero strength when temporarily switching off.
    static int assist_level(bool enabled, float strength)
    {
        return enabled && strength > 0 ? PxClamp(int(strength * 5.0f + 0.5f), 1, 5) : 0;
    }

    void Simulation::set_abs_level(int level)
    {
        if (level > 0) spec.assists.abs_level = PxMin(level, 5) / 5.0f;
        set_abs_enabled(level > 0);
    }

    int Simulation::get_abs_level() const
    { return assist_level(spec.abs_enabled, spec.assists.abs_level); }

    void Simulation::set_tc_level(int level)
    {
        if (level > 0) spec.assists.traction_control_level = PxMin(level, 5) / 5.0f;
        set_tc_enabled(level > 0);
    }

    int Simulation::get_tc_level() const
    { return assist_level(spec.tc_enabled, spec.assists.traction_control_level); }

    void Simulation::set_stability_level(int level)
    {
        if (level > 0) spec.assists.stability_level = PxMin(level, 5) / 5.0f;
        spec.yaw_control_enabled = level > 0;
        if (!spec.yaw_control_enabled)
        {
            stability_target_yaw = stability_authority = 0;
            assisted_actuators.stability_active = false;
            assisted_actuators.target_yaw_rate = 0;
            for (auto& t : assisted_actuators.stability_brake_torque) t = 0;
        }
    }

    int Simulation::get_stability_level() const
    { return assist_level(spec.yaw_control_enabled, spec.assists.stability_level); }

    void Simulation::set_steering_level(int level)
    {
        spec.assists.steering_speed_reduction = PxClamp(level, 0, 5) * 0.15f;
        if (level <= 0) steering_assist_active = false;
    }

    int Simulation::get_steering_level() const
    { return assist_level(true, spec.assists.steering_speed_reduction / 0.75f); }

    void Simulation::set_abs_enabled(bool enabled)
    {
        spec.abs_enabled = enabled;
        if (enabled && spec.assists.abs_level <= 0) spec.assists.abs_level = 1;
        if (!enabled) clear_abs_state();
    }

    bool Simulation::get_abs_enabled()
    { return get_abs_level() > 0; }


    bool Simulation::is_abs_active(int i)
    { return is_valid_wheel(i) && abs_active[i]; }


    bool Simulation::is_abs_active_any()
    {
            for (int i = 0; i < wheel_count; i++)
            {
                if (abs_active[i])
                {
                    return true;
                }
            }
            return false;
    }


    float Simulation::get_abs_phase()
    { return abs_phase; }


    void Simulation::set_tc_enabled(bool enabled)
    {
        spec.tc_enabled = enabled;
        if (enabled && spec.assists.traction_control_level <= 0) spec.assists.traction_control_level = 1;
        if (!enabled)
        {
            tc_active = false;
            tc_feedback = tc_reduction = 0;
            launch_control_active = false;
        }
    }

    bool Simulation::get_tc_enabled()
    { return get_tc_level() > 0; }


    bool Simulation::is_tc_active()
    { return tc_active; }


    float Simulation::get_tc_reduction()
    { return tc_reduction; }


    bool Simulation::is_burnout_active()
    { return burnout_active; }


    void Simulation::set_manual_transmission(bool enabled)
    { manual_shifting = enabled; }


    bool Simulation::get_manual_transmission()
    { return manual_shifting; }


    void Simulation::begin_shift(int direction)
    {
            is_shifting = true;
            shift_timer = spec.shift_time;
            last_shift_direction = direction;
    }


    void Simulation::shift_up()
    {
            if (!manual_shifting || is_shifting || current_gear >= spec.gear_count - 1)
            {
                return;
            }
            set_active_gear((current_gear == 0) ? 1 : current_gear + 1);
            begin_shift(1);
    }


    void Simulation::shift_down()
    {
            if (!manual_shifting || is_shifting || current_gear <= 0)
            {
                return;
            }
            if (current_gear > 2)
            {
                downshift_blip_timer = spec.downshift_blip_duration;
            }
            set_active_gear((current_gear == 1) ? 0 : current_gear - 1);
            begin_shift(-1);
    }


    void Simulation::shift_to_neutral()
    {
            if (!manual_shifting || is_shifting)
            {
                return;
            }
            set_active_gear(1);
            begin_shift(0);
    }


    int Simulation::get_current_gear()
    { return current_gear; }


    float Simulation::get_current_engine_rpm()
    { return engine_rpm; }


    bool Simulation::get_is_shifting()
    { return is_shifting; }


    float Simulation::get_clutch()
    { return clutch; }


    float Simulation::get_engine_torque_current()
    {
        return predict_crank_torque(engine_rpm, 1.0f, boost_pressure);
    }


    float Simulation::get_engine_output_torque()
    { return engine_output_torque; }


    float Simulation::get_motor_torque()
    { return motor_torque; }


    float Simulation::get_driveshaft_twist()
    { return driveshaft_twist; }


    float Simulation::get_driveshaft_torque()
    { return driveshaft_torque; }


    float Simulation::get_axle_drive_torque()
    { return axle_drive_torque; }


    float Simulation::get_longitudinal_accel()
    { return longitudinal_accel; }


    float Simulation::get_lateral_accel()
    { return lateral_accel; }


    float Simulation::get_gearbox_input_angular_velocity()
    { return gearbox_input_angular_velocity; }


    float Simulation::get_motor_power_kw()
    { return motor_torque * fabsf(get_average_driven_angular_velocity(false) * spec.final_drive) / 1000.0f; }


    float Simulation::get_redline_rpm()
    { return spec.engine_redline_rpm; }


    float Simulation::get_max_rpm()
    { return spec.engine_max_rpm; }


    float Simulation::get_idle_rpm()
    { return spec.engine_idle_rpm; }


    void Simulation::set_turbo_enabled(bool enabled)
    {
            spec.turbo_enabled = enabled;
            // presets without turbo data receive stable defaults when enabled at runtime
            if (enabled && spec.boost_max_pressure <= 0.0f)
            {
                spec.boost_max_pressure  = 1.0f;
                spec.boost_spool_rate    = 3.0f;
                spec.boost_torque_mult   = 0.35f;
                spec.boost_min_rpm       = 2000.0f;
                spec.boost_wastegate_rpm = spec.engine_redline_rpm > 0.0f ? spec.engine_redline_rpm - 500.0f : 6500.0f;
            }
    }


    bool Simulation::get_turbo_enabled()
    { return spec.turbo_enabled; }


    float Simulation::get_boost_pressure()
    { return boost_pressure; }


    float Simulation::get_boost_max_pressure()
    { return spec.boost_max_pressure; }


    void Simulation::set_drs_enabled(bool enabled)
    { spec.drs_enabled = enabled; }


    bool Simulation::get_drs_enabled()
    { return spec.drs_enabled; }


    void Simulation::set_drs_active(bool active)
    { drs_active = active; }


    bool Simulation::get_drs_active()
    { return drs_active; }


    void Simulation::set_diff_type(int type)
    {
            int new_type = PxClamp(type, 0, 2);
            if (new_type == spec.diff_type)
            {
                return;
            }
            int previous_type = spec.diff_type;
            spec.diff_type = new_type;
            if (multibody.initialized && !rebuild_multibody())
            {
                spec.diff_type = previous_type;
                SP_LOG_ERROR("failed to rebuild physical differential");
            }
    }


    int Simulation::get_diff_type()
    { return spec.diff_type; }


    const char* Simulation::get_diff_type_name()
    {
            static constexpr const char* names[] = { "Open", "Locked", "LSD" };
            return (spec.diff_type >= 0 && spec.diff_type <= 2) ? names[spec.diff_type] : "?";
    }


    float Simulation::get_wheel_wear(int i)
    { return is_valid_wheel(i) ? wheels[i].wear : 0.0f; }


    float Simulation::get_tire_wear() const
    {
            float wear = 0.0f;
            for (const wheel& w : wheels) wear += w.wear;
            return wear / static_cast<float>(wheel_count);
    }


    void Simulation::set_tire_wear(float wear)
    {
            wear = std::isfinite(wear) ? PxClamp(wear, 0.0f, 1.0f) : 0.0f;
            for (int i = 0; i < wheel_count; i++)
            {
                wheels[i].set_wear(wear);
                wheels[i].damage = 0;
                wheels[i].dissipated_energy_j = 0;
            }
    }


    float Simulation::get_wheel_wear_grip_factor(int i)
    { return is_valid_wheel(i) ? wheels[i].wear_grip : 1.0f; }


    float Simulation::get_wheel_brake_temp(int i)
    { return is_valid_wheel(i) ? wheels[i].brake_temp : 0.0f; }


    float Simulation::get_wheel_brake_efficiency(int i)
    { return is_valid_wheel(i) ? wheels[i].brake_efficiency : 1.0f; }


    void Simulation::set_wheel_surface(int i, surface_type surface)
    {
            if (is_valid_wheel(i))
            {
                wheels[i].set_contact_surface(surface, wheels[i].water_depth);
            }
    }


    surface_type Simulation::get_wheel_surface(int i)
    { return is_valid_wheel(i) ? wheels[i].contact_surface : surface_asphalt; }


    const char* Simulation::get_surface_name(surface_type surface)
    {
            static constexpr const char* names[] = { "Asphalt", "Concrete", "Wet", "Gravel", "Grass", "Ice", "Dirt" };
            return (surface >= 0 && surface < surface_count) ? names[surface] : "Unknown";
    }


    void Simulation::set_wheel_offset(int wheel, float x, float z)
    {
            // World-space centres that leak in here are kilometres out. The suspension
            // build treats these as chassis-local, so a bad write cannot replace a good one.
            if (wheel >= 0 && wheel < wheel_count
                && std::isfinite(x) && std::isfinite(z)
                && fabsf(x) <= 4.0f && fabsf(z) <= 6.0f)
            {
                wheel_offsets[wheel].x = x;
                wheel_offsets[wheel].z = z;
                refresh_geometry_cache();
            }
            else if (wheel >= 0 && wheel < wheel_count)
            {
                SP_LOG_WARNING("ignoring wheel %d offset (%.2f, %.2f), keeping (%.2f, %.2f)", wheel, x, z, wheel_offsets[wheel].x, wheel_offsets[wheel].z);
            }
    }


    PxVec3 Simulation::get_wheel_offset(int wheel)
    {
            if (wheel >= 0 && wheel < wheel_count)
            {
                return wheel_offsets[wheel];
            }
            return PxVec3(0);
    }


    const aero_debug_data& Simulation::get_aero_debug()
    { return aero_debug; }


    void Simulation::get_debug_sweep(int wheel, PxVec3& origin, PxVec3& hit_point, bool& hit)
    {
            if (wheel >= 0 && wheel < wheel_count)
            {
                origin    = debug_sweep[wheel].origin;
                hit_point = debug_sweep[wheel].hit_point;
                hit       = debug_sweep[wheel].hit;
            }
    }


    int Simulation::get_debug_contact_rows(int wheel) const
    {
            return (wheel >= 0 && wheel < wheel_count) ? debug_sweep[wheel].row_count : 0;
    }


    void Simulation::get_debug_contact_row(int wheel, int row, PxVec3& point, PxVec3& normal, float& load) const
    {
            if (wheel >= 0 && wheel < wheel_count && row >= 0 && row < debug_sweep[wheel].row_count)
            {
                point  = debug_sweep[wheel].row_point[row];
                normal = debug_sweep[wheel].row_normal[row];
                load   = debug_sweep[wheel].row_load[row];
            }
    }


    void Simulation::get_debug_suspension(int wheel, PxVec3& top, PxVec3& bottom)
    {
            if (wheel >= 0 && wheel < wheel_count)
            {
                top    = debug_suspension_top[wheel];
                bottom = debug_suspension_bottom[wheel];
            }
    }


    float Simulation::get_wheel_radius()
    { return (cfg.front_wheel_radius + cfg.rear_wheel_radius) * 0.5f; }


    float Simulation::get_wheel_width()
    { return (cfg.front_wheel_width + cfg.rear_wheel_width) * 0.5f; }


    PxTransform Simulation::get_body_pose()
    { return body ? body->getGlobalPose() : PxTransform(PxIdentity); }
}
