/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============
#include "pch.h"
#include "CarSimulation.h"
#include <physx/PxPhysicsAPI.h>
#include <physx/extensions/PxGearJoint.h>
#include <physx/cooking/PxCooking.h>
#include "../io/pugixml.hpp"
#include <filesystem>
#include <cmath>
#ifdef _WIN32
#include <Windows.h>
#endif
//=======================

namespace car
{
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
    { return engine_rotation; }


    void Simulation::advance_visual_rotations(float dt)
    {
        auto advance = [dt](float& angle, float speed, float period = PxTwoPi)
        {
            if (std::isfinite(speed)) angle = fmodf(angle + speed * dt, period);
            if (!std::isfinite(angle)) angle = 0;
        };
        advance(visual_rotations.combustion_cycle, engine_rpm * PxTwoPi / 60.0f, 2 * PxTwoPi);
        advance(visual_rotations.gearbox_input, gearbox_input_angular_velocity);
        for (int gear = 0; gear < max_gears; ++gear)
            if (gear < spec.gear_count && fabsf(spec.gear_ratios[gear]) > 0.001f)
                advance(visual_rotations.gearbox_gears[gear], gearbox_input_angular_velocity / spec.gear_ratios[gear]);
        const float driven_speed = get_average_driven_angular_velocity(false);
        advance(visual_rotations.motor, driven_speed * spec.final_drive);
        advance(visual_rotations.shaft, driven_speed);
    }

    void Simulation::set_simulation_enabled(bool enabled)
    {
            if (simulation_enabled == enabled)
            {
                return;
            }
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
            mechanism_simulation_enabled = enabled;
            // Cheap traffic has no suspension constraints. Keeping 64/4 on its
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


    void Simulation::set_force_retention(bool enabled)
    {
            if (body)
            {
                body->setRigidBodyFlag(PxRigidBodyFlag::eRETAIN_ACCELERATIONS, enabled);
            }
            for (int i = 0; i < multibody.actor_count; i++)
            {
                if (multibody.actors[i])
                {
                    multibody.actors[i]->setRigidBodyFlag(PxRigidBodyFlag::eRETAIN_ACCELERATIONS, enabled);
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
            fixed |= sanitize_float(w.tire_load);
            fixed |= sanitize_float(w.slip_angle);
            fixed |= sanitize_float(w.slip_ratio);
            fixed |= sanitize_float(w.lateral_force);
            fixed |= sanitize_float(w.longitudinal_force);
            fixed |= sanitize_float(w.net_torque);
            fixed |= sanitize_vec(w.contact_point);
            fixed |= sanitize_vec(w.contact_normal, PxVec3(0, 1, 0));
            fixed |= sanitize_float(w.wear);
            fixed |= sanitize_float(w.brake_temp);
            fixed |= sanitize_float(w.thermal.surface[0]);
            fixed |= sanitize_float(w.thermal.surface[1]);
            fixed |= sanitize_float(w.thermal.surface[2]);
            fixed |= sanitize_float(w.thermal.core);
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


    bool Simulation::is_driven(int i)
    {
            if (spec.drivetrain_type == 0)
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


    void Simulation::update_steering(float dt)
    {
        const float raw = input_target.steering;
        const float deadzone = PxClamp(spec.steering_deadzone, 0.0f, 0.95f);
        const float stick = copysignf(PxMax(fabsf(raw) - deadzone, 0.0f) / (1.0f - deadzone), raw);
        const float limit = get_steering_speed_limit();
        // Use the full stick travel even at speed. Clipping it left the outer half
        // of the stick unable to make fine corrections on a loaded front axle.
        float target = stick * limit;
        float rate = spec.steering_rate * (input.steering * (target - input.steering) < 0.0f ? 1.0f : limit);

        if (limit < 1.0f && body && wheels[front_left].grounded && wheels[front_right].grounded)
        {
            // A position-controlled rack cannot unwind under caster like a loose
            // steering wheel. During oversteer allow the driver to reach the rolling
            // direction of the front axle and steer beyond it to arrest the yaw.
            const PxTransform pose = body->getGlobalPose();
            const PxVec3 front = (wheel_offsets[front_left] + wheel_offsets[front_right]) * 0.5f;
            const PxVec3 velocity = pose.q.rotateInv(actor_point_velocity(body, pose.transform(front)));
            const float yaw = pose.q.rotateInv(body->getAngularVelocity()).y;
            if (velocity.z > 2.0f && velocity.x * yaw < 0.0f)
            {
                const float heading = atan2f(velocity.x, velocity.z);
                const float slide = PxClamp((fabsf(heading) - 0.025f) / 0.12f, 0.0f, 1.0f);
                const float yaw_weight = PxClamp(fabsf(yaw) / 0.12f, 0.0f, 1.0f);
                const float assist = slide * yaw_weight * PxClamp((1.0f - limit) / 0.45f, 0.0f, 1.0f);
                // Limit the extra lock to a few degrees past the rolling direction.
                // Handing back full lock on a small slide causes a second snap
                // as the rear tires regain grip. Always preserve the driver's lock.
                const bool countering = stick * heading > 0.0f;
                const float catch_angle = heading + (countering ? stick * 0.08f : 0.0f);
                const float rack = tanf(PxClamp(catch_angle, -spec.max_steer_angle, spec.max_steer_angle)) / tanf(spec.max_steer_angle);
                const float aligned = copysignf(powf(fabsf(rack), 1.0f / spec.steering_linearity), rack);
                const float correction = countering ? copysignf(PxMax(fabsf(target), fabsf(aligned)), stick)
                                                    : aligned * (1.0f - fabsf(stick)) + target;
                target = lerp(target, correction, assist);
                rate = lerp(rate, spec.steering_rate * 3.0f, assist);
            }
        }
        input.steering += PxClamp(target - input.steering, -rate * dt, rate * dt);
    }


    void Simulation::update_assist_controller(bool traction_requested, bool braking_requested, float dt)
    {
            assisted_actuators = assist_command();
            tc_active = false;
            if (traction_requested && !burnout_active && spec.tc_enabled && spec.assists.traction_control_level > 0.0f)
            {
                float excess_slip = 0.0f;
                for (int i = 0; i < wheel_count; i++)
                {
                    if (is_driven(i) && wheels[i].grounded)
                    {
                        // The brush reaches its peak at less slip on a low-mu
                        // surface. An asphalt-only threshold spends the lateral
                        // friction budget before TC intervenes on dirt.
                        const float surface = wheels[i].surface_grip > 0 ? wheels[i].surface_grip : get_surface_friction(wheels[i].contact_surface);
                        const float configured_limit = spec.tc_slip_threshold * PxClamp(surface, 0.25f, 1.0f);
                        // The tire's maximum forward force is not a stability
                        // target: reaching it can consume the lateral grip needed
                        // to correct a small yaw disturbance. Peak tracking may
                        // lower the driver's slip limit, never override it upward.
                        const float threshold = spec.tc_use_tire_peak
                            ? PxMin(configured_limit, get_peak_slip_ratio(i, false)) : configured_limit;
                        excess_slip = PxMax(excess_slip, wheels[i].slip_ratio - threshold);
                    }
                }
                float target_reduction = 0.0f;
                if (excess_slip > 0.0f)
                {
                    tc_active = true;
                    float reduction_limit = spec.tc_power_reduction * spec.assists.traction_control_level;
                    // a soft gain let the rears settle far past the threshold where lateral grip is already gone
                    target_reduction = PxClamp(excess_slip * 20.0f, 0.0f, reduction_limit);
                }
                // cut fast, restore slowly, the reverse let the slip spike again the moment torque came back
                float rate = target_reduction > tc_reduction ? spec.tc_response_rate * 2.0f : spec.tc_response_rate * 0.5f;
                tc_reduction = lerp(tc_reduction, target_reduction, exp_decay(rate, dt));
            }
            else
            {
                tc_reduction = lerp(tc_reduction, 0.0f, exp_decay(spec.tc_response_rate, dt));
            }
            assisted_actuators.engine_torque_scale = 1.0f - tc_reduction;
            update_stability_controller();

            if (!braking_requested)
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
                if (!spec.abs_enabled || spec.assists.abs_level <= 0.0f || !wheels[i].grounded)
                {
                    abs_pressure[i] = 1.0f;
                    abs_lock_pressure[i] = 1.0f;
                    abs_releasing[i] = false;
                    continue;
                }
                float load_factor = PxClamp(wheels[i].tire_load / PxMax(spec.load_reference, 1000.0f), 0.6f, 1.6f);
                float threshold = spec.abs_slip_threshold * (1.0f - spec.abs_load_sensitivity * (load_factor - 1.0f));
                // Stay on the rising side of the tire curve. Past the peak the force falls as the slip
                // grows and the wheel runs away to lock faster than the valves can follow.
                threshold = PxMax(PxMin(threshold, 0.9f * get_peak_slip_ratio(i, true)), 0.01f);
                const float over = slip / threshold - 1.0f;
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
                        const float release_factor = lerp(1.0f, spec.abs_release_rate, spec.assists.abs_level);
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
    }


    float Simulation::get_peak_slip_ratio(int i, bool braking)
    {
        const wheel& w = wheels[i];
        const float surface = w.surface_grip > 0 ? w.surface_grip : get_surface_friction(w.contact_surface);
        PxVec3 relative_velocity = w.hub_linear_velocity - ground_point_velocity(w);
        relative_velocity -= w.contact_normal * relative_velocity.dot(w.contact_normal);
        const float peak = spec.tire_friction * load_sensitive_grip(w.tire_load) * surface
            * (is_rear(i) ? spec.rear_grip_ratio : 1.0f) * w.condition_grip
            * water_grip(spec, relative_velocity.magnitude(), w.pressure_bar, w.water_depth, w.wear);
        const float peak_long = peak * fabsf(spec.long_D);
        const float peak_lat = peak * fabsf(spec.lat_D) * get_camber_grip_factor(w.dynamic_camber);
        const auto brush = evaluate_brush_params(spec, w.effective_radius, cfg.wheel_width_for(i), w.tire_load, w.condition_stiffness, w.pressure_bar);
        const float angle = PxClamp(w.slip_angle, -spec.max_slip_angle, spec.max_slip_angle);
        // Search the production force law, not a second fitted tire model. The
        // first maximum retains adhesion instead of selecting the sliding plateau.
        float best_force = -1, best_slip = 0.01f;
        for (int n = 1; n <= 100; ++n)
        {
            // The stored denominator is max(road speed, tread speed). Equal
            // magnitudes under braking and drive do not give equal brush deflection.
            const float slip = (braking ? -0.01f : 0.01f) * n;
            float saturation = 0;
            const auto force = spec.tire_model_type == static_cast<int>(tire_model::brush)
                ? evaluate_brush_model(spec, brush, slip, angle, w.dynamic_camber, w.tire_load, peak_long, peak_lat,
                    (i == front_left || i == rear_left) ? -1.0f : 1.0f, saturation)
                : evaluate_magic_formula(spec, slip, angle, w.dynamic_camber, w.tire_load, peak_long, peak_lat,
                    w.condition_stiffness, (i == front_left || i == rear_left) ? -1.0f : 1.0f);
            const float magnitude = fabsf(force.longitudinal);
            if (magnitude > best_force) { best_force = magnitude; best_slip = fabsf(slip); }
        }
        return best_slip;
    }

    void Simulation::update_stability_controller()
    {
        // Service-brake yaw release remains in apply_service_brakes. This is
        // the missing power-on/coast intervention, through real tire/caliper
        // forces and the powertrain torque request, never a chassis yaw lock.
        if (!body || !spec.yaw_control_enabled || burnout_active || input.handbrake > 0.1f || parked)
            return;
        const PxTransform pose = body->getGlobalPose();
        const PxVec3 velocity = pose.q.rotateInv(body->getLinearVelocity());
        if (velocity.z <= 5.0f || pose.q.rotate(PxVec3(0, 1, 0)).y < 0.5f) return;
        int contacts = 0;
        float friction_load = 0, load = 0;
        for (const auto& w : wheels)
        {
            if (!w.grounded || w.tire_load <= 0) continue;
            ++contacts;
            load += w.tire_load;
            friction_load += w.tire_load * w.surface_grip * w.condition_grip * spec.tire_friction;
        }
        if (contacts < 3 || load <= 0) return;
        const float curved = copysignf(powf(fabsf(input.steering), spec.steering_linearity), input.steering);
        const float steer = atanf(curved * tanf(spec.max_steer_angle));
        const float yaw_limit = friction_load / load * 9.81f / velocity.z;
        const float target_yaw = PxClamp(velocity.z * tanf(steer) / PxMax(cfg.wheelbase, 0.1f), -yaw_limit, yaw_limit);
        assisted_actuators.target_yaw_rate = target_yaw;
        const float yaw = pose.q.rotateInv(body->getAngularVelocity()).y;
        const float beta = atan2f(velocity.x, velocity.z);
        const float yaw_error = yaw - target_yaw;
        const float slip_error = copysignf(PxMax(fabsf(beta) - 0.06f, 0.0f), beta);
        const float rate_error = copysignf(PxMax(fabsf(yaw_error) - 0.08f, 0.0f), yaw_error);
        // Allow ordinary cornering slip and deliberate handbrake turns. Act
        // when yaw exceeds the requested turn or the rear is stepping out.
        if (rate_error * yaw <= 0 && slip_error * yaw >= 0) return;
        float correction = -rate_error + 2.0f * slip_error;
        if (fabsf(correction) < 0.01f) return;
        const float inertia = spec.inertia_yy > 0 ? spec.inertia_yy : cfg.mass * cfg.wheelbase * cfg.wheelbase / 12;
        const float moment = spec.yaw_control_gain * inertia * correction;
        const int i = moment < 0 ? front_left : front_right;
        const auto& w = wheels[i];
        if (!w.grounded || w.tire_load < 200) return;
        assisted_actuators.engine_torque_scale *= 1.0f - PxClamp(fabsf(slip_error) * 4.0f + fabsf(rate_error) * 0.5f, 0.0f, 0.8f);
        assisted_actuators.stability_active = true;
        // During service braking, release the destabilizing side instead of
        // adding to an already saturated brake demand. ABS may always release.
        if (input.brake > 0.05f || (spec.abs_enabled && -w.slip_ratio > spec.abs_slip_threshold)) return;
        const float radius = cfg.wheel_radius_for(i);
        const float lever = PxMax(fabsf(wheel_offsets[i].x - spec.center_of_mass_x), 0.1f);
        const float available = w.tire_load * w.surface_grip * w.condition_grip * spec.tire_friction * radius * 0.7f;
        const float capacity = spec.brake_force * spec.brake_bias_front * 0.5f * radius * w.brake_efficiency;
        assisted_actuators.stability_brake_torque[i] = PxMin(fabsf(moment) * radius / lever, PxMin(available, capacity));
    }

    void Simulation::update_burnout(float forward_speed_ms)
    {
            // pinning both pedals is the line lock request, the front circuit takes all the pressure and
            // traction control steps aside so the driven wheels can actually break traction, the pedal
            // bar is high so a part pressed brake cannot ask for a hold it has no grip to deliver
            bool pedals_held = input.throttle > 0.8f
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
            float dev = camber - tuning::camber_optimal;
            return PxClamp(1.0f - tuning::camber_grip_loss * dev * dev, 0.5f, 1.0f);
    }


    float Simulation::get_weight_distribution_front()
    {
            if (cfg.wheelbase < 0.01f)
            {
                return 0.5f;
            }
            return PxClamp(0.5f + spec.center_of_mass_z / cfg.wheelbase, 0.0f, 1.0f);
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
            float opt = spec.tire_optimal_temp;
            float range = PxMax(spec.tire_temp_range, 1.0f);
            float dev = fabsf(temperature - opt);
            float norm = PxClamp(dev / range, 0.0f, 1.0f);
            float penalty = norm * norm * spec.tire_grip_temp_factor;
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
            float compound = 1.0f;
            const bool loose = surface == surface_gravel || surface == surface_dirt || surface == surface_grass;
            if (upgrades.tires == 12) compound = loose ? 1.65f : (surface == surface_ice ? 1.15f : 1.0f);
            else if (upgrades.tires == 13) compound = surface == surface_ice ? 3.0f : (loose ? 1.25f : 1.0f);
            else if (upgrades.tires >= 7 && upgrades.tires <= 11)
                compound = surface == surface_ice ? 0.55f : (loose ? 0.60f : (surface == surface_wet_asphalt ? 0.70f : 1.0f));
            return ((surface >= 0 && surface < surface_count) ? friction[surface] : 1.0f) * compound;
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

            float centroid_y = 0.0f;
            float centroid_z = 0.0f;
            float front_area = 0.0f;
            float rear_area = 0.0f;
            float mid_z = (min_pt.z + max_pt.z) * 0.5f;

            for (const PxVec3& v : vertices)
            {
                float h = v.y - min_pt.y;
                float weight = h * h;
                centroid_y += v.y * weight;
                centroid_z += v.z * weight;

                if (v.z > mid_z)
                {
                    front_area += weight;
                }
                else
                {
                    rear_area += weight;
                }
            }

            float total_weight = 0.0f;
            for (const PxVec3& v : vertices)
            {
                float h = v.y - min_pt.y;
                total_weight += h * h;
            }

            if (total_weight > 0.0f)
            {
                centroid_y /= total_weight;
                centroid_z /= total_weight;
            }

            float total_area = front_area + rear_area;
            float front_bias = (total_area > 0.0f) ? front_area / total_area : 0.5f;

            float computed_aero_center_front_z = max_pt.z * 0.8f;
            float computed_aero_center_rear_z  = min_pt.z * 0.8f;

            // use mesh derived centres when the preset left them at the zero sentinel
            if (spec.aero_center_height == 0.0f)
            {
                spec.aero_center_height = centroid_y;
            }
            if (spec.aero_center_front_z == 0.0f && spec.aero_center_rear_z == 0.0f)
            {
                spec.aero_center_front_z = computed_aero_center_front_z;
                spec.aero_center_rear_z  = computed_aero_center_rear_z;
            }

            SP_LOG_INFO("aero: dimensions %.2f x %.2f x %.2f m (L x W x H)", length, width, height);
            SP_LOG_INFO("aero: center height=%.2f, front_z=%.2f, rear_z=%.2f",
                spec.aero_center_height, spec.aero_center_front_z, spec.aero_center_rear_z);
            SP_LOG_INFO("aero: front/rear area bias=%.0f%%/%.0f%%",
                front_bias * 100.0f, (1.0f - front_bias) * 100.0f);
    }


    void Simulation::apply_aero_and_resistance()
    {
            PxTransform pose = body->getGlobalPose();
            PxVec3 vel = body->getLinearVelocity() - wind_velocity;
            float speed = vel.magnitude();

            // aero positions are actor origin offsets because center of mass is independent
            float aero_height = spec.aero_center_height;
            PxVec3 front_pos = pose.p + pose.q.rotate(PxVec3(0, aero_height, spec.aero_center_front_z));
            PxVec3 rear_pos  = pose.p + pose.q.rotate(PxVec3(0, aero_height, spec.aero_center_rear_z));

            aero_debug.valid = false;
            aero_debug.position = pose.p;
            aero_debug.velocity = vel;
            aero_debug.front_aero_pos = front_pos;
            aero_debug.rear_aero_pos = rear_pos;
            aero_debug.side_aero_pos = (front_pos + rear_pos) * 0.5f;
            aero_debug.ride_height = cfg.suspension_height;
            aero_debug.ground_effect_factor = 1.0f;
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
            float front_gap = floor_gap(cfg.wheelbase * 0.5f), rear_gap = floor_gap(-cfg.wheelbase * 0.5f);
            float ride_height = (front_gap + rear_gap) * 0.5f;
            float pitch_angle = atan2f(front_gap - rear_gap, cfg.wheelbase);
            float speed_scale = sample_curve(spec.aero_speed_x, spec.aero_speed_scale, spec.aero_speed_count, sqrtf(planar_speed_sq), 1);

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
                // drag acts at the centre of pressure, above the centre of mass, so it also pitches the car
                safe_add_force_at_pos(body, drag_force_vec, (front_pos + rear_pos) * 0.5f);
            }

            // side force acts at silhouette center to create weather vane yaw torque
            PxVec3 side_force_vec(0);
            if (spec.yaw_aero_enabled && fabsf(lateral_speed) > 1.0f)
            {
                float side_force = 0.5f * air_density * spec.yaw_side_force_coeff * spec.side_area * lateral_speed * fabsf(lateral_speed);
                side_force_vec = -local_right * side_force;
                float side_aero_z = (spec.aero_center_front_z + spec.aero_center_rear_z) * 0.5f;
                PxVec3 side_aero_pos = pose.p + pose.q.rotate(PxVec3(0, aero_height, side_aero_z));
                safe_add_force_at_pos(body, side_force_vec, side_aero_pos);
                aero_debug.side_aero_pos = side_aero_pos;
            }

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

                front_downforce_vec = local_up * front_downforce;
                rear_downforce_vec  = local_up * rear_downforce;

                safe_add_force_at_pos(body, front_downforce_vec, front_pos);
                safe_add_force_at_pos(body, rear_downforce_vec, rear_pos);
            }

            // Rolling resistance is integrated with wheel spin in apply_tire_forces.
            // A tangential force at a no-slip contact does no work: its wheel
            // torque cancels its translational work and cannot model hysteresis.

            aero_debug.drag_force = drag_force_vec;
            aero_debug.front_downforce = front_downforce_vec;
            aero_debug.rear_downforce = rear_downforce_vec;
            aero_debug.side_force = side_force_vec;
            aero_debug.front_aero_pos = front_pos;
            aero_debug.rear_aero_pos = rear_pos;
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

            stop->setMotion(PxD6Axis::eX, PxD6Motion::eFREE);
            stop->setMotion(PxD6Axis::eY, PxD6Motion::eFREE);
            stop->setMotion(PxD6Axis::eZ, PxD6Motion::eFREE);
            stop->setMotion(PxD6Axis::eSWING1, PxD6Motion::eFREE);
            stop->setMotion(PxD6Axis::eSWING2, PxD6Motion::eFREE);
            if (angle_limit > 0.0f)
            {
                stop->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLIMITED);
                stop->setTwistLimit(PxJointAngularLimitPair(-angle_limit, angle_limit));
            }
            else
            {
                stop->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLOCKED);
            }
            register_multibody_joint(stop);
            corner.steering_stop = stop;
            corner.steering_limit = PxMax(angle_limit, 0.0f);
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

            int suspension_links = link_count(spec.front_geometry.mechanism) * 2 + link_count(spec.rear_geometry.mechanism) * 2 + 2;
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


    float Simulation::unsprung_mass()
    {
            // outboard mass only, chassis mounted mechanisms still ride on the springs
            bool drives_front = spec.drivetrain_type == 1 || spec.drivetrain_type == 2;
            bool drives_rear = spec.drivetrain_type == 0 || spec.drivetrain_type == 2;
            int driven_wheels = (drives_front ? 2 : 0) + (drives_rear ? 2 : 0);
            float mass = (cfg.wheel_mass + spec.upright_mass) * static_cast<float>(wheel_count);
            mass += spec.halfshaft_mass * static_cast<float>(driven_wheels);
            mass += spec.coilover_mass * 0.45f * static_cast<float>(wheel_count);
            return mass;
    }


    float Simulation::chassis_mass()
    {
            return PxMax(cfg.mass - mechanism_actor_mass(), 100.0f);
    }


    float Simulation::sprung_mass()
    {
            return PxMax(cfg.mass - unsprung_mass(), 100.0f);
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
            if (has_authored_inertia() && spec.inertia_is_assembled)
            {
                PxMat33 desired(PxVec3(spec.inertia_xx, spec.inertia_xy, spec.inertia_xz),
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
    }


    bool Simulation::export_chassis_hulls(const std::string& path) const
    {
        if (!body) return false;
        FILE* output = nullptr; fopen_s(&output, path.c_str(), "w");
        if (!output) return false;
        fprintf(output, "hull,x,y,z\n");
        std::vector<PxShape*> shapes(body->getNbShapes());
        body->getShapes(shapes.data(), static_cast<PxU32>(shapes.size()));
        int count = 0;
        for (auto* shape : shapes)
        {
            if (shape->getGeometry().getType() != PxGeometryType::eCONVEXMESH) continue;
            const auto& convex = static_cast<const PxConvexMeshGeometry&>(shape->getGeometry());
            for (PxU32 i = 0; i < convex.convexMesh->getNbVertices(); ++i)
            {
                PxVec3 point = shape->getLocalPose().transform(convex.scale.transform(convex.convexMesh->getVertices()[i]));
                fprintf(output, "%d,%.9g,%.9g,%.9g\n", count, point.x, point.y, point.z);
            }
            ++count;
        }
        fclose(output); return count > 0;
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
            const suspension_pickups pickups = resolve_pickups(geometry, wheel_local, cfg.wheel_radius_for(wheel_index), is_front(wheel_index));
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
            // guard recovery is capped so deep contacts cannot launch the chassis
            corner.wheel_body->setMaxDepenetrationVelocity(2.0f);
            PxVec3 rim_points[32];
            for (int j = 0; j < 32; ++j)
            {
                float angle = PxTwoPi * static_cast<float>(j % 16) / 16;
                float radius = cfg.wheel_radius_for(wheel_index) * 0.78f;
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
            corner.wheel_body->attachShape(*rim); rim->release();


            corner.wheel_joint = PxRevoluteJointCreate(*multibody.physics, corner.upright, PxTransform(PxIdentity), corner.wheel_body, PxTransform(PxIdentity));
            if (!corner.wheel_joint)
            {
                return false;
            }
            corner.wheel_joint->setConstraintFlag(PxConstraintFlag::eENABLE_EXTENDED_LIMITS, true);
            corner.wheel_joint->setConstraintFlag(PxConstraintFlag::eDRIVE_LIMITS_ARE_FORCES, true);
            register_multibody_joint(corner.wheel_joint);
            float steering_limit = is_front(wheel_index) ? PxClamp(fabsf(spec.max_steer_angle), 0.1f, 1.2f) : 0.0f;
            if (is_front(wheel_index) && !add_steering_stop(corner, corner.upright, chassis_pose, wheel_world, steering_limit))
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
            corner.chassis_shock_anchor = shock_top_local;
            corner.upright_shock_anchor = corner.upright->getGlobalPose().transformInv(shock_bottom_world);
            float static_load = sprung_mass()
                * (is_front(wheel_index) ? get_weight_distribution_front() : 1.0f - get_weight_distribution_front())
                * 0.5f
                * 9.81f;
            float motion_ratio = suspension_motion_ratio(pickups, wheel_local);
            if (geometry.mechanism == suspension_mechanism::macpherson)
                motion_ratio = (shock_top_world - shock_bottom_world).getNormalized().dot(chassis_pose.q.rotate(PxVec3(0, 1, 0)));
            if (!std::isfinite(motion_ratio) || motion_ratio < 0.1f || motion_ratio > 3.0f) return false;
            corner.design_motion_ratio = motion_ratio;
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

            return true;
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

            float tube_length = length * 0.55f;
            float rod_length = length * 0.55f;
            float tube_mass = PxMax(spec.coilover_mass * 0.55f, 0.5f);
            float rod_mass = PxMax(spec.coilover_mass * 0.45f, 0.4f);
            float tube_radius = 0.028f;
            float rod_radius = 0.014f;

            PxVec3 tube_start = top;
            PxVec3 tube_end = top + direction * tube_length;
            PxVec3 rod_start = bottom - direction * rod_length;
            PxVec3 rod_end = bottom;

            auto make_segment = [&](const PxVec3& a, const PxVec3& b, float radius, float mass) -> PxRigidDynamic*
            {
                float segment_length = (b - a).magnitude();
                PxCapsuleGeometry geometry(radius, PxMax(segment_length * 0.5f - radius, 0.01f));
                return create_mechanism_actor(PxTransform((a + b) * 0.5f, shock_rotation), geometry, mass);
            };

            corner.coilover_unit.tube = make_segment(tube_start, tube_end, tube_radius, tube_mass);
            corner.coilover_unit.rod = make_segment(rod_start, rod_end, rod_radius, rod_mass);
            if (!corner.coilover_unit.tube || !corner.coilover_unit.rod)
            {
                return false;
            }

            if (!create_spherical_joint(body, corner.coilover_unit.tube, top)
                || !create_spherical_joint(corner.upright, corner.coilover_unit.rod, bottom))
            {
                return false;
            }

            // prismatic telescope between tube and rod, x runs down the shock, frames share the midpoint
            PxVec3 joint_world = top + direction * (length * 0.5f);
            PxTransform tube_frame(
                corner.coilover_unit.tube->getGlobalPose().transformInv(joint_world),
                (corner.coilover_unit.tube->getGlobalPose().q.getConjugate() * shock_rotation).getNormalized());
            PxTransform rod_frame(
                corner.coilover_unit.rod->getGlobalPose().transformInv(joint_world),
                (corner.coilover_unit.rod->getGlobalPose().q.getConjugate() * shock_rotation).getNormalized());
            corner.coilover_unit.spring_joint = PxD6JointCreate(
                *multibody.physics,
                corner.coilover_unit.tube,
                tube_frame,
                corner.coilover_unit.rod,
                rod_frame);
            if (!corner.coilover_unit.spring_joint)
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

            // both hubs share local +x, positive ratio keeps them co-rotating
            differential->setGearRatio(1.0f);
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
            const suspension_pickups rack_pickups = resolve_pickups(geometry, wheel_local, cfg.wheel_radius_for(front_left), true);
            const float rack_half_length = fabsf(rack_pickups.toe_inner.x);
            const float rack_y = rack_pickups.toe_inner.y;
            const float front_z = rack_pickups.toe_inner.z;
            // the steering arm is the tie rod z offset, so rack travel maps onto the requested lock
            const float steering_arm = PxMax(fabsf(rack_pickups.toe_outer.z - wheel_local.z), 0.05f);
            multibody.rack_travel = PxClamp(tanf(fabsf(spec.max_steer_angle)) * steering_arm, 0.03f, 0.20f);
            // The tangent estimate ignores steering-axis inclination and the
            // tie-rod arc. Limit rack stroke using the same authored links as
            // the physical assembly, otherwise the drive fights the upright
            // stops and stretches the suspension at full steering input.
            for (int wheel_index : { front_left, front_right })
            {
                const auto pickups = resolve_pickups(geometry, wheel_offsets[wheel_index], cfg.wheel_radius_for(wheel_index), true);
                const float limit = multibody.corners[wheel_index].steering_limit;
                for (float direction : { -1.0f, 1.0f })
                {
                    auto within_stop = [&](float travel) {
                        PxTransform solved(PxIdentity);
                        if (!solve_suspension_pose(pickups, wheel_offsets[wheel_index], 0, solved, direction * travel)) return false;
                        // D6 stop twist is about chassis Y, independent of the
                        // neutral camber/toe encoded in its local joint frame.
                        const float twist = 2.0f * atan2f(solved.q.y, solved.q.w);
                        return fabsf(twist) <= limit;
                    };
                    float lower = 0, upper = multibody.rack_travel;
                    if (within_stop(upper)) continue;
                    for (int iteration = 0; iteration < 20; ++iteration)
                    {
                        const float middle = (lower + upper) * 0.5f;
                        if (within_stop(middle)) lower = middle; else upper = middle;
                    }
                    if (lower < 1e-5f) return false;
                    multibody.rack_travel = lower;
                }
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
            // the drive target reaches rack_travel at full lock, a hard stop exactly there chatters
            const float rack_stop = multibody.rack_travel * 1.15f;
            multibody.rack_joint->setLinearLimit(PxD6Axis::eX, PxJointLinearLimitPair(multibody.physics->getTolerancesScale(), -rack_stop, rack_stop));
            // force drive must out-stiff tire sat through the tie rods, soft accel drive let the rack steer itself into a brake weave
            const float rack_mass = PxMax(spec.steering_rack_mass, 0.5f);
            const float rack_hold_stiffness = 20000000.0f;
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
            multibody.rack_joint->setDrive(
                PxD6Drive::eX,
                PxD6JointDrive(rack_hold_stiffness, rack_hold_damping, PX_MAX_F32, false));
            register_multibody_joint(multibody.rack_joint);

            for (int wheel_index : { front_left, front_right })
            {
                suspension_corner& corner = multibody.corners[wheel_index];
                float side = wheel_index == front_left ? -1.0f : 1.0f;
                PxVec3 rack_end_world = hardpoint_world(chassis_pose, PxVec3(side * rack_half_length, rack_y, front_z));
                PxVec3 upright_anchor_world = hardpoint_world(chassis_pose, resolve_pickups(geometry, wheel_offsets[wheel_index], cfg.wheel_radius_for(wheel_index), true).toe_outer);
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
            const float sweep = is_front(left) ? cfg.wheel_radius_for(left) * sinf(spec.max_steer_angle) : 0.0f;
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
            const float bar_y = PxMax(0.5f * (left_corner.chassis_shock_anchor.y + right_corner.chassis_shock_anchor.y),
                PxMax(l.y, r.y) + cfg.suspension_travel + 0.05f);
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
            // rwd/fwd package on the driven axle, awd power unit near the com
            float gearbox_z = spec.center_of_mass_z;
            if (drives_front && !drives_rear)
            {
                gearbox_z = front_z;
            }
            else if (drives_rear && !drives_front)
            {
                gearbox_z = rear_z;
            }
            {
                float driven_axle_z = drives_rear ? rear_z : front_z;
                if (fabsf(gearbox_z - driven_axle_z) < 0.08f)
                {
                    float toward_center = (driven_axle_z >= 0.0f) ? -1.0f : 1.0f;
                    gearbox_z = driven_axle_z + toward_center * 0.10f;
                }
            }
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
                    PxVec3 hub_world = corner.wheel_body->getGlobalPose().p;
                    PxVec3 delta = hub_world - diff_world;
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
                        diff_world,
                        diff_world + direction * inner_length,
                        0.018f,
                        shaft_mass * 0.5f);
                    PxRigidDynamic* outer = create_segment_actor(
                        hub_world - direction * outer_length,
                        hub_world,
                        0.018f,
                        shaft_mass * 0.5f);
                    if (!inner || !outer)
                    {
                        return false;
                    }
                    if (!create_spherical_joint(differential, inner, diff_world)
                        || !create_spherical_joint(outer, corner.wheel_body, hub_world))
                    {
                        return false;
                    }

                    PxVec3 joint_world = diff_world + direction * (length * 0.5f);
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
                    plunge->setMotion(PxD6Axis::eTWIST, PxD6Motion::eFREE);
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
            float gearbox_z = spec.center_of_mass_z;
            if (drives_front && !drives_rear)
            {
                gearbox_z = front_z;
            }
            else if (drives_rear && !drives_front)
            {
                gearbox_z = rear_z;
            }
            float axle_z = drives_rear ? rear_z : front_z;
            if (drives_front && drives_rear)
            {
                axle_z = rear_z;
            }
            // keep a short flange gap so the torsion joint is not degenerate on transaxles
            if (fabsf(gearbox_z - axle_z) < 0.08f)
            {
                float toward_center = (axle_z >= 0.0f) ? -1.0f : 1.0f;
                gearbox_z = axle_z + toward_center * 0.10f;
            }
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

            if (!make_bearing(driveline.gearbox_output, gearbox_world)
                || !make_bearing(driveline.axle_input, axle_world))
            {
                return false;
            }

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
            if (spec.diff_type == 1)
            {
                bool lock_front = spec.drivetrain_type == 1 || spec.drivetrain_type == 2;
                bool lock_rear = spec.drivetrain_type == 0 || spec.drivetrain_type == 2;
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
        aero_debug.side_aero_pos -= shift;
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
            }
            driveshaft_twist = 0.0f;
            axle_drive_torque = 0.0f;
            prev_velocity = PxVec3(0.0f);
            longitudinal_accel = 0.0f;
            lateral_accel = 0.0f;
            vehicle_sleep_timer = 0.0f;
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
                const float rack_curved = PxClamp(-multibody.rack_joint->getRelativeTransform().p.x / PxMax(multibody.rack_travel, 1e-4f), -1.15f, 1.15f);
                steering_rack = copysignf(powf(fabsf(rack_curved), 1.0f / PxMax(spec.steering_linearity, 0.1f)), rack_curved);

                float curved_input = copysignf(powf(fabsf(PxClamp(input.steering, -1.0f, 1.0f)), spec.steering_linearity), input.steering);
                // minus matches trailing-rod + input convention, verify in-game before flipping
                float rack_target = -curved_input * multibody.rack_travel;
                multibody.rack_joint->setDrivePosition(PxTransform(PxVec3(rack_target, 0.0f, 0.0f)));
            }

            for (int i = 0; i < wheel_count; i++)
            {
                suspension_corner& corner = multibody.corners[i];
                PxVec3 top = body->getGlobalPose().transform(corner.chassis_shock_anchor);
                PxVec3 bottom = corner.upright->getGlobalPose().transform(corner.upright_shock_anchor);
                PxVec3 delta = top - bottom;
                float length = PxMax(delta.magnitude(), 0.001f);
                PxVec3 direction = delta / length;
                PxVec3 top_velocity = actor_point_velocity(body, top);
                PxVec3 bottom_velocity = actor_point_velocity(corner.upright, bottom);
                float relative_speed = PxClamp((top_velocity - bottom_velocity).dot(direction), -spec.max_damper_velocity, spec.max_damper_velocity);
                float wheel_vertical_speed = (bottom_velocity - top_velocity).dot(body->getGlobalPose().q.rotate(PxVec3(0.0f, 1.0f, 0.0f)));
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
                    bump_extra += bump_compression * spec.bump_stop_stiffness * (1.0f + spec.bump_stop_progression * bump_progress * bump_progress);
                }
                float packer_start = shock_travel * spec.packer_threshold;
                if (travel_compression > packer_start)
                {
                    packer_force = (travel_compression - packer_start) * spec.packer_stiffness;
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
                PxRigidBodyExt::addForceAtPos(*corner.upright, -force, bottom, PxForceMode::eFORCE);

                corner.shock_velocity = (length - corner.shock_length) / delta_time;
                corner.shock_length = length;
                wheels[i].shock_length = corner.shock_length;
                wheels[i].shock_rest_length = corner.shock_rest_length;
                wheels[i].shock_velocity = corner.shock_velocity;
                wheels[i].compression = PxClamp(travel_compression / PxMax(shock_travel, 0.01f), -1.0f, 1.5f);
                wheels[i].compression_velocity = -corner.shock_velocity / PxMax(shock_travel, 0.01f);
                spring_force[i] = force_magnitude;
            }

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

    tire_probe_row Simulation::probe_tread_row(PxScene* scene, const PxVec3& row_center, const PxVec3& plane_down, const PxVec3& wheel_axis, const PxVec3& local_up, float row_radius, float ray_length, float max_penetration, int column_count, float arc, const PxQueryFilterData& filter)
    {
            tire_probe_row row;
            float height_sum = 0.0f;
            float weight_sum = 0.0f;
            float best_weight = 0.0f;
            PxVec3 normal_sum = PxVec3(0.0f);
            PxVec3 point_sum = PxVec3(0.0f);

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
                    probe, PxHitFlag::eNORMAL | PxHitFlag::ePOSITION, filter, &self_filter) || !probe.block.actor)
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
                // soft ground gives under the tire, the collision surface stays put and the rut is read below it
                if (ground_offset_resolver)
                {
                    const float offset = ground_offset_resolver(probe.block.actor, probe_point + scene_origin);
                    if (std::isfinite(offset))
                    {
                        probe_point.y += offset;
                    }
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
                    height_sum = weight_sum = 0; normal_sum = point_sum = PxVec3(0);
                }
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
                        row.surface = surface_resolver(row.actor);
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

            float penetration = PxClamp(row_radius - height_sum / weight_sum, 0.0f, max_penetration);
            if (penetration <= 0.0f)
            {
                return tire_probe_row();
            }
            PxVec3 normal = normal_sum / weight_sum;
            if (normal.normalize() < 1e-4f)
            {
                return tire_probe_row();
            }
            PxVec3 point = point_sum / weight_sum;
            if (!is_finite_vec(point))
            {
                return tire_probe_row();
            }

            row.hit = true;
            row.penetration = penetration;
            row.normal = normal;
            row.point = point;
            return row;
    }


    void Simulation::invalidate_precomputed_probes()
    {
        for (int i = 0; i < wheel_count; i++)
        {
            precomputed_probes[i].valid = false;
        }
    }

    void Simulation::precompute_suspension_probes(PxScene* scene, float dt)
    {
        invalidate_precomputed_probes();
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
        self_filter.ignore = body;

        const int row_count      = PxClamp(spec.tire_probe_rows, 1, max_tire_probe_rows);
        const int column_count   = PxClamp(spec.tire_probe_columns, 1, max_tire_probe_columns);
        const float arc          = PxClamp(spec.tire_probe_arc, 0.0f, 0.7f);
        const float rows_inverse = 1.0f / static_cast<float>(row_count);

        for (int i = 0; i < wheel_count; i++)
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
            PxVec3 wheel_axis       = query_rotation.rotate(PxVec3(1.0f, 0.0f, 0.0f));
            PxVec3 plane_down       = local_down - wheel_axis * local_down.dot(wheel_axis);
            if (plane_down.normalize() < 1e-4f)
            {
                plane_down = local_down;
            }

            float downward_speed    = wheel_actor ? PxMax(wheel_actor->getLinearVelocity().dot(local_down), 0.0f) : PxMax(body->getLinearVelocity().dot(local_down), 0.0f);
            float predicted_travel  = PxMax(downward_speed * dt, 0.005f);
            float max_penetration   = PxMin(wheel_radius * 0.25f, 0.05f);
            float ray_length        = wheel_radius + PxMax(0.08f, predicted_travel);
            float crown             = PxClamp(spec.tire_crown_drop, 0.0f, wheel_radius * 0.15f);

            precomputed_wheel_probes& out = precomputed_probes[i];
            out.hit_count = 0;
            for (int r = 0; r < row_count; r++)
            {
                float offset       = (static_cast<float>(r) + 0.5f) * rows_inverse - 0.5f;
                float row_radius   = wheel_radius + crown * (1.0f / 3.0f - 4.0f * offset * offset);
                out.row_centers[r] = wheel_center + wheel_axis * (offset * wheel_width);
                out.rows[r]        = probe_tread_row(scene, out.row_centers[r], plane_down, wheel_axis, local_up, row_radius, ray_length, max_penetration, column_count, arc, filter);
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
            // only the chassis needs filtering because mechanism shapes are not scene queries
            self_filter.ignore = body;

            const int row_count = PxClamp(spec.tire_probe_rows, 1, max_tire_probe_rows);
            const int column_count = PxClamp(spec.tire_probe_columns, 1, max_tire_probe_columns);
            const float arc = PxClamp(spec.tire_probe_arc, 0.0f, 0.7f);
            const float rows_inverse = 1.0f / static_cast<float>(row_count);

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
                float max_penetration = PxMin(wheel_radius * 0.25f, 0.05f);
                float ray_length = wheel_radius + PxMax(0.08f, predicted_travel);
                float crown = PxClamp(spec.tire_crown_drop, 0.0f, wheel_radius * 0.15f);

                w.grounded = false;
                w.surface_grip = 0.0f;
                w.surface_rolling = 0.0f;
                w.mixed_surface = false;
                if (water_resolver)
                {
                    w.water_depth = 0.0f;
                }
                w.tire_load = 0.0f;
                w.contact_actor = nullptr;
                w.contact_normal = local_up;
                w.row_count = row_count;
                for (int r = 0; r < max_tire_probe_rows; r++)
                {
                    w.row_load[r] = 0.0f;
                    w.contacts[r] = tire_probe_row();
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
                        rows[r] = probe_tread_row(scene, row_centers[r], plane_down, wheel_axis, local_up, row_radius, ray_length, max_penetration, column_count, arc, filter);
                        hit_count += rows[r].hit ? 1 : 0;
                    }
                }

                if (hit_count == 0)
                {
                    continue;
                }

                // each row carries its share of the carcass rate, so an asymmetric patch produces a real
                // moment on the upright instead of one force through the wheel centre line
                w.pressure_bar = hot_tire_pressure(spec, w.thermal.core, w.damage, ambient_pressure / 100000.0f);
                const float radial_stiffness = loaded_tire_stiffness(spec, w.pressure_bar);

                float row_force_limit = spec.max_susp_force * rows_inverse;
                PxVec3 total_force = PxVec3(0.0f);
                PxVec3 point_accumulator = PxVec3(0.0f);
                float load_sum = 0.0f;
                float deepest = 0.0f;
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
                    // damping only exists while the tread is actually squashed, applying it on a grazing
                    // hit invents a force before the tire has touched anything
                    float closing = probe_velocity.dot(row.normal);
                    const float spring_force = tire_spring_force(row.penetration, radial_stiffness, spec.tire_vertical_stiffness, wheel_radius) * rows_inverse;
                    const float tangent_stiffness = radial_stiffness + (row.penetration > max_penetration * 0.7f ? 4.0f * spec.tire_vertical_stiffness : 0.0f);
                    const float row_damping = 2.0f * 0.7f * sqrtf(tangent_stiffness * PxMax(cfg.wheel_mass, 1.0f)) * rows_inverse;
                    row.load = PxClamp(spring_force - closing * row_damping, 0.0f, row_force_limit);
                    if (row.load <= 0.0f)
                    {
                        continue;
                    }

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
                if (surface_resolver)
                {
                    int dominant = 0, loaded_surfaces = 0;
                    for (int surface = 0; surface < surface_count; ++surface)
                    {
                        if (surface_load[surface] > 0.0f) ++loaded_surfaces;
                        if (surface_load[surface] > surface_load[dominant]) dominant = surface;
                    }
                    w.contact_surface = static_cast<surface_type>(dominant);
                    w.mixed_surface = loaded_surfaces > 1;
                }
                if (water_resolver)
                {
                    w.water_depth = PxMax(water_resolver(aggregate_point, w.contact_surface), 0.0f);
                    // sealed ground under a visible film reads as wet for sound, skid marks and the hud,
                    // the grip loss itself comes from water_grip() so the name alone changes nothing
                    if (w.water_depth > 0.0002f && (w.contact_surface == surface_asphalt || w.contact_surface == surface_concrete))
                    {
                        w.contact_surface = surface_wet_asphalt;
                    }
                }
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
            if (spec.drivetrain_type == 1)
            {
                raw_radius = cfg.front_wheel_radius;
            }
            else if (spec.drivetrain_type == 2)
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
        if (count) *count = spec.drivetrain_type == 2 ? 4 : 2;
        if (spec.drivetrain_type == 0) return axle_speed(rear_left, rear_right);
        if (spec.drivetrain_type == 1) return axle_speed(front_left, front_right);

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

    float Simulation::get_boost_target(float throttle, float rpm, const car_preset* calibration) const
    {
            const car_preset& engine = calibration ? *calibration : spec;
            if (!engine.turbo_enabled) return 0.0f;
            if (engine.forced_induction > 0)
            {
                const float speed = PxClamp(rpm / PxMax(engine.engine_redline_rpm, 1000.0f), 0.0f, 1.0f);
                const float delivery = engine.forced_induction == 3 ? speed * speed : PxClamp(0.65f + speed, 0.0f, 1.0f);
                return engine.boost_max_pressure * delivery * PxClamp((throttle - 0.15f) / 0.85f, 0.0f, 1.0f);
            }
            float target = 0.0f;
            if (throttle > 0.3f && rpm > engine.boost_min_rpm)
            {
                target = engine.boost_max_pressure * PxMin((rpm - engine.boost_min_rpm) / 4000.0f, 1.0f);

                if (rpm > engine.boost_wastegate_rpm)
                {
                    target *= PxMax(0.0f, 1.0f - (rpm - engine.boost_wastegate_rpm) / 2000.0f);
                }
            }

            return target;
    }


    float Simulation::get_engine_torque(float rpm)
    { return engine_torque_curve(spec, rpm); }


    float engine_torque_curve(const car_preset& spec, float rpm)
    {
            if (spec.engine_map_count >= 2)
            {
                float map_peak = 1;
                for (int i = 0; i < spec.engine_map_count; ++i) map_peak = PxMax(map_peak, spec.engine_map_torque[i]);
                return sample_curve(spec.engine_map_rpm, spec.engine_map_torque, spec.engine_map_count, rpm, 0) * spec.engine_peak_torque / map_peak;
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
            return fabsf(wheel_rpm * spec.gear_ratios[gear] * spec.final_drive);
    }


    float Simulation::get_upshift_speed(int from_gear, float throttle)
    {
            if (from_gear < 2 || from_gear >= spec.gear_count - 1)
            {
                return 999.0f;
            }
            float t = PxClamp((throttle - 0.3f) / 0.5f, 0.0f, 1.0f);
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

            // a dual clutch or planetary automatic hands torque from one clutch to the other between forward
            // gears, the oncoming input shaft already turns with the wheels and the driveshaft stays wound
            power_shift = !spec.manual_transmission && current_gear >= 2 && gear >= 2;
            if (power_shift)
            {
                const float ig         = PxMax(spec.driveline_inertia, 0.001f);
                const float old_speed  = gearbox_input_angular_velocity;
                gearbox_input_angular_velocity *= spec.gear_ratios[gear] / spec.gear_ratios[current_gear];
                gearbox_loss_j += fabsf(0.5f * ig * (old_speed * old_speed - gearbox_input_angular_velocity * gearbox_input_angular_velocity));
                current_gear = gear;
                return;
            }

            // The disconnected gearbox rotor keeps its angular momentum.
            // Synchronization is resolved by the shaft/clutch model on engagement.
            gearbox_loss_j += 0.5f * spec.driveshaft_stiffness * driveshaft_twist * driveshaft_twist;
            driveshaft_twist = 0.0f;
            driveshaft_torque = 0.0f;
            current_gear = gear;
    }


    void Simulation::update_automatic_gearbox(float dt, float throttle, float forward_speed)
    {
            bool kickdown_requested = throttle > 0.9f && previous_automatic_throttle <= 0.75f;
            previous_automatic_throttle = throttle;

            if (shift_cooldown > 0.0f)
            {
                shift_cooldown = PxMax(shift_cooldown - dt, 0.0f);
            }

            if (is_shifting)
            {
                shift_timer -= dt;
                if (shift_timer <= 0.0f)
                {
                    is_shifting = false;
                    shift_timer = 0.0f;
                    shift_cooldown = shift_cooldown_time;
                }
                return;
            }

            if (manual_shifting)
            {
                return;
            }

            float speed_kmh = fabsf(forward_speed) * 3.6f;
            float body_speed_ms = body ? body->getLinearVelocity().magnitude() : fabsf(forward_speed);

            // reverse only when actually rolling backward slowly, not while yaw-sliding with near-zero forward
            if (forward_speed < -0.5f && body_speed_ms < 2.0f && input.brake > 0.1f && throttle < 0.1f && current_gear != 0)
            {
                set_active_gear(0);
                is_shifting = true;
                shift_timer = spec.shift_time * 2.0f;
                last_shift_direction = -1;
                return;
            }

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
                bool can_shift = shift_cooldown <= 0.0f;

                float upshift_threshold = get_upshift_speed(current_gear, throttle);
                if (last_shift_direction == -1)
                {
                    upshift_threshold += 10.0f;
                }

                bool speed_trigger = speed_kmh >= upshift_threshold;
                int driven_wheel_count = 0;
                float average_wheel_rpm = angular_velocity_to_rpm(get_average_driven_angular_velocity(true, &driven_wheel_count));
                float coupled_engine_rpm = driven_wheel_count > 0 ? wheel_rpm_to_engine_rpm(average_wheel_rpm, current_gear) : engine_rpm;
                float shift_rpm = PxMax(engine_rpm, coupled_engine_rpm);
                bool rpm_trigger = shift_rpm >= spec.shift_up_rpm;

                // hold the gear through a line lock, the driven wheels are spinning so both triggers are
                // armed even though the car has not moved and the box would run out of gears standing still
                if (can_shift && !burnout_active && (speed_trigger || rpm_trigger) && current_gear < spec.gear_count - 1 && throttle > 0.1f)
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

                // lugging protection only under throttle, never on a closed pedal coast
                if (can_shift && throttle > 0.1f && current_gear > 2 && engine_rpm < spec.shift_down_rpm)
                {
                    float ratio          = fabsf(spec.gear_ratios[current_gear - 1]) * spec.final_drive;
                    float potential_rpm  = angular_velocity_to_rpm(fabsf(forward_speed) / get_driven_wheel_radius()) * ratio;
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

                // kickdown only on a new full throttle request
                if (can_shift && kickdown_requested && current_gear > 2 && engine_rpm < spec.engine_peak_torque_rpm)
                {
                    float avg_slip = 0.0f;
                    int grounded = 0;
                    for (int i = 0; i < wheel_count; i++)
                    {
                        if (is_driven(i) && wheels[i].grounded)
                        {
                            avg_slip += fabsf(wheels[i].slip_ratio);
                            grounded++;
                        }
                    }
                    if (grounded > 0)
                    {
                        avg_slip /= (float)grounded;
                    }

                    if (avg_slip < 0.15f)
                    {
                        int target = current_gear;
                        for (int g = current_gear - 1; g >= 2; g--)
                        {
                            float ratio = fabsf(spec.gear_ratios[g]) * spec.final_drive;
                            float potential_rpm = angular_velocity_to_rpm(forward_speed / get_driven_wheel_radius()) * ratio;
                            if (potential_rpm < spec.shift_up_rpm * 0.85f)
                            {
                                target = g;
                            }
                            else
                            {
                                break;
                            }
                        }

                        if (target < current_gear)
                        {
                            set_active_gear(target);
                            is_shifting = true;
                            shift_timer = spec.shift_time;
                            last_shift_direction = -1;
                            downshift_blip_timer = spec.downshift_blip_duration;
                        }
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


    void Simulation::apply_axle_diff(int left, int right, float axle_torque, float dt)
    {
            float left_torque = axle_torque * 0.5f;
            float right_torque = axle_torque * 0.5f;
            if (spec.diff_type == 2)
            {
                float w_left  = wheels[left].angular_velocity;
                float w_right = wheels[right].angular_velocity;
                float delta_w = w_left - w_right;

                // smoothstep ramp (instead of a hard 0.5 rad/s gate) avoids on/off chatter
                // when the wheels oscillate around the threshold
                float ramp = PxClamp(fabsf(delta_w) / 0.5f, 0.0f, 1.0f);
                float smooth_ramp = ramp * ramp * (3.0f - 2.0f * ramp);
                float effective_delta = delta_w * smooth_ramp;

                float axle_speed = (w_left + w_right) * 0.5f;
                float travel_direction = fabsf(axle_speed) > 0.1f ? axle_speed : (is_in_reverse() ? -1.0f : 1.0f);
                float lock_ratio = (axle_torque * travel_direction >= 0.0f) ? spec.lsd_lock_ratio_accel : spec.lsd_lock_ratio_decel;
                float torque_lock = lock_ratio * fabsf(axle_torque);
                float viscous = fabsf(effective_delta) * spec.lsd_viscous;
                float lock_torque = spec.lsd_preload * smooth_ramp + torque_lock * smooth_ramp + viscous;
                float left_inertia = PxMax(wheel_moi[left], 0.1f);
                float right_inertia = PxMax(wheel_moi[right], 0.1f);
                float inverse_inertia_sum = 1.0f / left_inertia + 1.0f / right_inertia;
                float non_reversing_torque = fabsf(delta_w) / (PxMax(dt, 0.001f) * inverse_inertia_sum);
                constexpr float maximum_speed_error_correction = 0.8f;
                lock_torque = PxMin(lock_torque, non_reversing_torque * maximum_speed_error_correction);
                float bias_sign = (delta_w > 0.0f) ? -1.0f : 1.0f;

                left_torque += bias_sign * lock_torque;
                right_torque -= bias_sign * lock_torque;
            }
            wheels[left].net_torque += left_torque;
            wheels[right].net_torque += right_torque;
            wheels[left].drive_torque += left_torque;
            wheels[right].drive_torque += right_torque;
    }


    void Simulation::apply_drive_torque(float total_torque, float dt)
    {
            if (spec.drivetrain_type == 2)
            {
                // awd - center diff torque split
                float front_torque = total_torque * spec.torque_split_front;
                float rear_torque  = total_torque * (1.0f - spec.torque_split_front);

                // an open centre diff sends the same split no matter what, so one spinning axle wastes the lot,
                // every real awd couples the two prop shafts with a viscous unit, a clutch pack or a locked
                // transfer case that drags torque from the faster axle to the slower one
                float front_speed = (wheels[front_left].angular_velocity + wheels[front_right].angular_velocity) * 0.5f;
                float rear_speed  = (wheels[rear_left].angular_velocity + wheels[rear_right].angular_velocity) * 0.5f;
                float delta_speed = front_speed - rear_speed;
                float front_inertia = PxMax(wheel_moi[front_left] + wheel_moi[front_right], 0.1f);
                float rear_inertia  = PxMax(wheel_moi[rear_left] + wheel_moi[rear_right], 0.1f);
                // more torque than this would swap which axle is faster inside one step
                float non_reversing_torque = fabsf(delta_speed) / (PxMax(dt, 0.001f) * (1.0f / front_inertia + 1.0f / rear_inertia));
                float coupling_torque = PxMin(fabsf(delta_speed) * PxMax(spec.center_diff_coupling, 0.0f), non_reversing_torque * 0.8f);
                coupling_torque = copysignf(coupling_torque, delta_speed);
                front_torque -= coupling_torque;
                rear_torque  += coupling_torque;

                apply_axle_diff(front_left, front_right, front_torque, dt);
                apply_axle_diff(rear_left,  rear_right,  rear_torque, dt);
            }
            else if (spec.drivetrain_type == 1)
            {
                // fwd
                apply_axle_diff(front_left, front_right, total_torque, dt);
            }
            else
            {
                // rwd
                apply_axle_diff(rear_left, rear_right, total_torque, dt);
            }
    }


    void Simulation::integrate_powertrain(float dt)
    {
        const float ratio = is_in_neutral() ? 0.0f : spec.gear_ratios[current_gear] * spec.final_drive;
        const float wheel_speed = get_average_driven_angular_velocity(false);
        const float ie = PxMax(spec.engine_inertia, 0.01f), ig = PxMax(spec.driveline_inertia, 0.001f);
        const float efficiency = PxClamp(spec.drivetrain_efficiency, 0.1f, 1.0f);
        const float idle = spec.engine_idle_rpm * PxTwoPi / 60.0f;
        float engine_speed = engine_rpm * PxTwoPi / 60.0f;
        float demand = is_brake_reverse_throttle() ? input.brake : input.throttle;
        if (is_in_reverse()) demand *= spec.reverse_power_ratio;
        const float blip = downshift_blip_timer > 0 ? spec.downshift_blip_amount : 0.0f;
        bool starting = !intake_flooded && (starter_requested || (!engine_running && demand > spec.input_deadzone && fabsf(wheel_speed) < 2));
        starter_engaged = starting && !engine_running;
        const int steps = PxMax(1, static_cast<int>(ceilf(dt / 0.0005f)));
        const float h = dt / steps;
        const float nitrous_flow = upgrades.nitrous > 0 && nitrous_requested ? get_upgrade_setting("nitrous_flow") : 0.0f;
        float shaft_sum = 0, combustion_sum = 0, net_sum = 0, demand_sum = 0;
        float initial_engine_speed = engine_speed, initial_gearbox_speed = gearbox_input_angular_velocity;
        for (int j = 0; j < steps; ++j)
        {
            float rpm = engine_speed * 60.0f / PxTwoPi;
            if (engine_running && (rpm < spec.engine_stall_rpm || intake_flooded)) engine_running = false;
            if (!engine_running && !intake_flooded && rpm > spec.engine_idle_rpm * 0.7f) engine_running = true;
            // Published torque already includes steady boost and engine friction.
            // Recover gross torque before applying transient boost and demand;
            // never boost an already boosted net curve a second time.
            const float friction = spec.engine_friction * engine_speed;
            float full_load = get_engine_torque(rpm);
            if (spec.engine_torque_is_net)
            {
                full_load += friction;
                // The map describes the base engine. A turbo upgrade must still
                // increase charge pressure relative to that reference engine.
                full_load /= 1.0f + get_boost_target(1.0f, rpm, &base_spec) * base_spec.boost_torque_mult;
            }
            // the limiter cuts fuel at redline and restores it with hysteresis, like a real ecu
            if (rpm >= spec.engine_redline_rpm) rev_limiter_active = true;
            else if (rpm < spec.engine_redline_rpm - 200.0f) rev_limiter_active = false;
            // The blip only has to bring the engine up to the lower gear's speed. Held for its whole timer it
            // kept pushing through the closed clutch and cancelled most of the rear brake force on every downshift.
            // With the clutch open for a shift the driver is off the throttle until the engine has come down to the
            // next gear's speed. Held open it flared into the limiter and sat on the fuel cut for the whole shift.
            const bool shift_lift = is_shifting && !power_shift && fabsf(ratio) > 0.001f && engine_speed > gearbox_input_angular_velocity;
            const float step_demand = shift_lift ? 0.0f : (engine_speed < gearbox_input_angular_velocity ? PxMax(demand, blip) : demand);
            demand_sum += step_demand;
            float combustion = engine_running && !rev_limiter_active ? full_load * (1.0f + boost_pressure * spec.boost_torque_mult) * step_demand * assisted_actuators.engine_torque_scale : 0;
            float idle_torque = engine_running ? PxClamp((idle - engine_speed) * ie * spec.engine_rpm_smoothing, 0.0f, spec.engine_peak_torque * 0.35f) : 0;
            float starter = starting && rpm < spec.engine_idle_rpm ? spec.starter_torque : 0;
            nitrous_delivery = 0.0f;
            if (engine_running && !rev_limiter_active && !is_shifting && current_gear >= 2 && demand > 0.85f && rpm > 2500.0f)
            {
                // Meter gas on the same substep as combustion; limiter and traction cuts also stop injection.
                nitrous_delivery = PxMin(nitrous_flow * PxClamp(assisted_actuators.engine_torque_scale, 0.0f, 1.0f), condition.nitrous_kg / h);
                condition.nitrous_kg = PxMax(0.0f, condition.nitrous_kg - nitrous_delivery * h);
                combustion += nitrous_delivery * 1500000.0f / PxMax(engine_speed, 100.0f);
            }
            float losses = friction + engine_oil_loss(engine_speed, spec) + (1 - step_demand) * PxMax(engine_speed - idle, 0.0f) * spec.engine_peak_torque * 0.0004f;
            net_sum += combustion + idle_torque - losses;
            engine_speed = PxMax(0.0f, engine_speed + h * (combustion + idle_torque + starter - losses) / ie);
            combustion_sum += combustion + idle_torque;
            bool connected = fabsf(ratio) > 0.001f && (!is_shifting || power_shift);
            // Launch/anti-stall clutch controller modulates capacity, not RPM.
            float launch = PxClamp((engine_speed - spec.engine_stall_rpm * PxTwoPi / 60) / PxMax(idle * 0.6f, 1.0f), 0.0f, 1.0f);
            float capacity = connected ? spec.clutch_max_torque * clutch * launch : 0;
            float slip = engine_speed - gearbox_input_angular_velocity;
            float impulse = PxClamp(slip / (1 / ie + 1 / ig), -capacity * h, capacity * h);
            float previous_slip = slip;
            engine_speed -= impulse / ie;
            gearbox_input_angular_velocity += impulse / ig;
            clutch_heat_j += PxMax(impulse * (previous_slip + engine_speed - gearbox_input_angular_velocity) * 0.5f, 0.0f);
            float shaft_torque = 0;
            if (connected)
            {
                // Backward Euler spring/damper solve is passive for any step.
                // Shaft energy is retained on lift and with the clutch open.
                float k = PxMax(spec.driveshaft_stiffness, 1.0f), c = PxMax(spec.driveshaft_damping, 0.0f);
                float a = c + h * k;
                float direction_eff = driveshaft_twist * gearbox_input_angular_velocity / ratio >= 0 ? 1 / efficiency : efficiency;
                float previous = gearbox_input_angular_velocity;
                gearbox_input_angular_velocity = (ig * previous + h * direction_eff * (a * wheel_speed - k * driveshaft_twist) / ratio)
                    / (ig + h * spec.bearing_friction * ig + h * direction_eff * a / (ratio * ratio));
                float relative = gearbox_input_angular_velocity / ratio - wheel_speed;
                driveshaft_twist += relative * h;
                shaft_torque = k * driveshaft_twist + c * relative;
                gearbox_loss_j += (c * relative * relative + fabsf(shaft_torque * gearbox_input_angular_velocity / ratio * (direction_eff - 1))) * h;
            }
            else
            {
                // Disengaging the gear dissipates residual synchronizer/shaft
                // energy; record it instead of silently erasing the state.
                gearbox_loss_j += 0.5f * spec.driveshaft_stiffness * driveshaft_twist * driveshaft_twist;
                driveshaft_twist = 0;
                gearbox_input_angular_velocity /= 1 + h * spec.bearing_friction;
                // the synchronizer cone matches the input shaft to the selected gear before the dogs engage,
                // its reaction goes into the gearbox case, so the wheels never see the speed mismatch
                if (is_shifting && fabsf(ratio) > 0.001f)
                {
                    const float synchro_torque = PxMax(spec.clutch_max_torque * 0.25f, 50.0f);
                    const float mismatch = ratio * wheel_speed - gearbox_input_angular_velocity;
                    const float change = PxClamp(mismatch, -synchro_torque * h / ig, synchro_torque * h / ig);
                    gearbox_loss_j += fabsf(ig * change * (mismatch - change * 0.5f));
                    gearbox_input_angular_velocity += change;
                }
            }
            shaft_sum += shaft_torque;
        }
        engine_rpm = engine_speed * 60 / PxTwoPi;

        engine_demand = demand_sum / steps;
        engine_output_torque = combustion_sum / steps;
        engine_net_output_torque = net_sum / steps;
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
            float demand_axle = spec.brake_force * get_driven_wheel_radius() * input.brake * (spec.drivetrain_type == 0 ? 1 - spec.brake_bias_front : spec.brake_bias_front);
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
        PxVec3 crank(spec.engine_crank_axis_x, spec.engine_crank_axis_y, spec.engine_crank_axis_z);
        // The engine mounts react rotor acceleration even with an open clutch
        // (neutral revs and shifts). Clutch state controls torque transmission,
        // not conservation of the engine/chassis angular momentum.
        safe_add_torque(body, body->getGlobalPose().q.rotate(crank.getNormalized()) * (-(ie * (engine_speed - initial_engine_speed) + ig * (gearbox_input_angular_velocity - initial_gearbox_speed)) / dt));
        safe_add_torque(body, body->getGlobalPose().q.rotate(PxVec3(1, 0, 0)) * -axle_drive_torque);
        apply_drive_torque(axle_drive_torque, dt);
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
            float longitudinal_speed = (wheel_actor->getLinearVelocity() - ground_point_velocity(wheel_state)).dot(wheel_forward);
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
            bool reverse_conditions_met = !manual_shifting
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
            float rear_t  = burnout_active ? 0.0f : spec.brake_force * cfg.rear_wheel_radius * input.brake * (1.0f - spec.brake_bias_front) * 0.5f;

            for (int i = 0; i < wheel_count; i++)
            {
                float t = is_front(i) ? front_t : rear_t;

                float brake_efficiency = get_brake_efficiency(wheels[i].brake_temp);
                t *= brake_efficiency * assisted_actuators.brake_torque_scale[i];
                if (is_driven(i)) t = PxMax(t - regen_axle_torque * (spec.drivetrain_type == 2 ? 0.25f : 0.5f), 0.0f);
                // Yaw stability control acts through the calipers. During split
                // friction braking it releases the wheel whose brake moment
                // drives the yaw error; it never injects a chassis yaw torque.
                if (spec.yaw_control_enabled && fabsf(forward_speed_ms) > 5.0f && input.brake > 0.05f)
                {
                    // the driver's request, measured toe also carries bump and roll steer
                    float curved = copysignf(powf(fabsf(input.steering), spec.steering_linearity), input.steering);
                    float steer = atanf(curved * tanf(spec.max_steer_angle));
                    float target_yaw = forward_speed_ms * tanf(steer) / PxMax(cfg.wheelbase, 0.1f);
                    float yaw_limit = 1.2f * 9.81f / fabsf(forward_speed_ms);
                    target_yaw = PxClamp(target_yaw, -yaw_limit, yaw_limit);
                    float error = body->getAngularVelocity().dot(body->getGlobalPose().q.rotate(PxVec3(0, 1, 0))) - target_yaw;
                    float brake_moment_sign = wheel_offsets[i].x * copysignf(1.0f, forward_speed_ms);
                    if (error * brake_moment_sign > 0)
                    {
                        float inertia_y = spec.inertia_yy > 0 ? spec.inertia_yy : cfg.mass * cfg.wheelbase * cfg.wheelbase / 12;
                        float release = fabsf(error) * spec.yaw_control_gain * inertia_y * cfg.wheel_radius_for(i) / PxMax(fabsf(wheel_offsets[i].x) * 2, 0.1f);
                        // a release of a few newton metres is sensor noise on a straight stop, not an intervention worth a lamp
                        if (release > 0.02f * t && t > 0.0f) assisted_actuators.stability_active = true;
                        t = PxMax(t - release, 0.0f);
                    }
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

            if (is_shifting && !power_shift)
            {
                clutch = 0.0f;
            }
            else if (is_in_neutral() || parked)
            {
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
            update_boost(input.throttle, engine_rpm, dt);
            integrate_powertrain(dt);
            apply_service_brakes(forward_speed_ms, dt);
            for (int i = 0; i < wheel_count; ++i)
            {
                const float torque = assisted_actuators.stability_brake_torque[i];
                wheels[i].brake_torque += torque;
                wheels[i].net_torque += brake_torque_sign(i) * torque;
            }
    }


    float Simulation::get_effective_wheel_radius(int wheel_index, float tire_load)
    {
            float raw_radius = cfg.wheel_radius_for(wheel_index);
            float radius = std::isfinite(raw_radius) && raw_radius > 0.0f ? PxMax(raw_radius, 0.05f) : 0.34f;
            float deflection = tire_spring_deflection(tire_load, loaded_tire_stiffness(spec, wheels[wheel_index].pressure_bar), spec.tire_vertical_stiffness, radius);
            // a radial belt barely stretches, so it rolls on close to its unloaded radius
            return PxMax(radius - deflection / 3.0f, 0.05f);
    }


    void Simulation::update_handbrake()
    {
            // Handbrake shares the dissipative wheel/caliper integration with
            // service brakes. A second joint drive would brake twice and hide heat.
            // Empty cars hold every wheel without using the brake pedal, which
            // doubles as reverse throttle. Driven cars retain rear-only handbraking.
            for (int i = 0; i < wheel_count; ++i)
            {
                if (!parked && is_front(i)) continue;
                wheels[i].brake_torque += spec.handbrake_torque * input.handbrake;
                if (auto* joint = multibody.corners[i].wheel_joint)
                    if (joint->getRevoluteJointFlags().isSet(PxRevoluteJointFlag::eDRIVE_ENABLED))
                        joint->setRevoluteJointFlag(PxRevoluteJointFlag::eDRIVE_ENABLED, false);
            }
    }


    void Simulation::update_tire_condition()
    {
            for (int i = 0; i < wheel_count; i++)
            {
                wheel& w = wheels[i];
                w.pressure_bar = hot_tire_pressure(spec, w.thermal.core, w.damage, ambient_pressure / 100000.0f);
                const auto condition = get_tire_condition_modifiers(w.thermal.contact_average(w.rotation), w.thermal.core, w.wear, w.tire_load, w.pressure_bar);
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
                    w.friction_use = 0.0f;
                    w.slip_power = 0.0f;
                    w.peak_force_lat = 0.0f;
                    w.peak_force_long = 0.0f;
                    w.stiction_long = 0.0f;
                    w.stiction_lat = 0.0f;
                }
            }
    }


    void Simulation::relax_tire_slip(wheel& w, float raw_slip_ratio, float raw_slip_angle, float ground_speed, float surface_speed, float dt)
    {
            float relaxation_length = PxMax(spec.tire_relaxation_length * w.condition_relaxation, 0.05f);
            float longitudinal_length = relaxation_length * (fabsf(raw_slip_ratio) > fabsf(w.slip_ratio) ? 0.85f : 0.65f);
            float lateral_length = relaxation_length * (fabsf(raw_slip_angle) > fabsf(w.slip_angle) ? 1.10f : 0.85f);
            float absolute_surface_speed = fabsf(surface_speed);
            float rolling_speed = PxMax(ground_speed, absolute_surface_speed);
            float longitudinal_blend = 1.0f - expf(-rolling_speed * dt / longitudinal_length);
            float lateral_blend = 1.0f - expf(-ground_speed * dt / lateral_length);
            w.slip_ratio = lerp(w.slip_ratio, raw_slip_ratio, longitudinal_blend);
            w.slip_angle = lerp(w.slip_angle, raw_slip_angle, lateral_blend);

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

            for (int i = 0; i < wheel_count; i++)
            {
                wheel& w = wheels[i];
                w.brake_efficiency = get_brake_efficiency(w.brake_temp);
                w.force_debug.longitudinal = w.force_debug.lateral = PxVec3(0);
                w.force_debug.brake_torque = 0;
                w.force_debug.rolling = PxVec3(0);
                w.force_debug.rolling_torque = PxVec3(0);
                const char* wheel_name = wheel_names[i];
                PxRigidDynamic* wheel_actor = multibody.corners[i].wheel_body;
                PxVec3 wheel_axis = wheel_actor ? wheel_actor->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f)) : chassis_right;
                if (wheel_actor)
                {
                    w.angular_velocity = wheel_actor->getAngularVelocity().dot(wheel_axis);
                }
                float wmoi    = (std::isfinite(wheel_moi[i]) && wheel_moi[i] > 0.0f) ? wheel_moi[i] : 1.0f;
                float wr_eff = get_effective_wheel_radius(i, w.tire_load);

                float dyn_camb = is_front(i) ? spec.front_camber : spec.rear_camber;
                if (wheel_actor)
                {
                    PxVec3 chassis_up = pose.q.rotate(PxVec3(0.0f, 1.0f, 0.0f));
                    // camber is an angle to the road, not to the body, measuring it against the chassis
                    // hid body roll from the tire so grip never faded as the car leaned over
                    PxVec3 camber_reference = w.grounded ? w.contact_normal : chassis_up;
                    float measured_camber = asinf(PxClamp(wheel_axis.dot(camber_reference), -1.0f, 1.0f));
                    dyn_camb = i == front_left || i == rear_left ? measured_camber : -measured_camber;
                    PxVec3 alignment_forward = wheel_axis.cross(chassis_up);
                    if (alignment_forward.normalize() > 1e-4f)
                    {
                        w.dynamic_toe = atan2f(alignment_forward.dot(chassis_right), alignment_forward.dot(chassis_forward));
                    }
                }

                w.effective_radius = wr_eff;
                w.dynamic_camber   = dyn_camb;

                // airborne branch: no tire force, but drivetrain and brake torque already sitting in
                // net_torque still integrate so mid air throttle spins the wheels and brakes stop them
                if (!w.grounded || w.tire_load <= 0.0f)
                {
                    integrate_airborne_wheel(i, wheel_actor, wheel_axis, wmoi, dt);
                    continue;
                }

                PxVec3 world_pos = wheel_actor ? wheel_actor->getGlobalPose().p : pose.transform(wheel_offsets[i]);
                PxVec3 wheel_vel = (wheel_actor ? wheel_actor->getLinearVelocity() : actor_point_velocity(body, world_pos)) - ground_point_velocity(w);
                wheel_vel -= w.contact_normal * wheel_vel.dot(w.contact_normal);

                PxVec3 wheel_lat = wheel_axis;
                PxVec3 wheel_fwd = wheel_lat.cross(w.contact_normal);

                // keep tire forces in the contact plane so body roll cannot turn lateral grip into lift
                wheel_fwd -= w.contact_normal * wheel_fwd.dot(w.contact_normal);
                wheel_lat -= w.contact_normal * wheel_lat.dot(w.contact_normal);
                if (wheel_fwd.magnitudeSquared() > 1e-6f)
                {
                    wheel_fwd.normalize();
                }
                if (wheel_lat.magnitudeSquared() > 1e-6f)
                {
                    wheel_lat.normalize();
                }
                // re-orthogonalise after projection
                wheel_lat = w.contact_normal.cross(wheel_fwd);
                if (wheel_lat.magnitudeSquared() > 1e-6f)
                {
                    wheel_lat.normalize();
                }
                wheel_fwd = wheel_lat.cross(w.contact_normal);
                if (wheel_fwd.magnitudeSquared() > 1e-6f)
                {
                    wheel_fwd.normalize();
                }

                float vx = wheel_vel.dot(wheel_fwd);
                float vy = wheel_vel.dot(wheel_lat);
                float ground_speed = sqrtf(vx * vx + vy * vy);

                if (log_pacejka)
                {
                    SP_LOG_INFO("[%s] vx=%.3f, vy=%.3f, ws=%.3f", wheel_name, vx, vy, w.angular_velocity * wr_eff);
                }

                float base_grip      = spec.tire_friction * load_sensitive_grip(PxMax(w.tire_load, 0.0f));
                float camber_factor  = get_camber_grip_factor(dyn_camb);
                float surface_factor = 0, contact_load = 0;
                for (int r = 0; r < w.row_count; ++r) { surface_factor += w.contacts[r].load * w.contacts[r].friction_scale; contact_load += w.contacts[r].load; }
                surface_factor = contact_load > 0 ? surface_factor / contact_load : get_surface_friction(w.contact_surface);
                // rear grip ratio represents compound differences between axles
                float axle_grip_scale = is_rear(i) ? spec.rear_grip_ratio : 1.0f;
                // camber modifies lateral grip only
                float shared_grip     = base_grip * surface_factor * axle_grip_scale * water_grip(spec, ground_speed, w.pressure_bar, w.water_depth, w.wear);
                float long_grip_scale = w.condition_grip;
                float lat_grip_scale  = w.condition_grip * camber_factor;
                float peak_force_long = shared_grip * long_grip_scale * fabsf(spec.long_D);
                float peak_force_lat  = shared_grip * lat_grip_scale * fabsf(spec.lat_D);
                w.peak_force_lat      = peak_force_lat;
                w.peak_force_long     = peak_force_long;
                float pressure_ratio = w.pressure_bar / PxMax(spec.tire_pressure_optimal, 0.1f);

                if (log_pacejka)
                {
                    SP_LOG_INFO("[%s] load=%.0f, peak_long=%.0f, peak_lat=%.0f", wheel_name, w.tire_load, peak_force_long, peak_force_lat);
                }

                // slip relaxation and a wheel locking are both far faster than one physics step, so the tire
                // and the spin run against a frozen chassis and physx is handed the time average
                const int substep_count = PxClamp(spec.tire_substeps, 1, 8);
                const float substep = dt / static_cast<float>(substep_count);
                const float substep_inverse = 1.0f / static_cast<float>(substep_count);
                const float tread_width = PxMax(cfg.wheel_width_for(i), 0.05f);
                const bool use_brush = spec.tire_model_type == static_cast<int>(tire_model::brush);
                const float camber_thrust_sign = (i == front_left || i == rear_left) ? -1.0f : 1.0f;
                // the chassis cannot react inside the loop, so the rest state model still has to arrest a
                // whole step of residual motion and not a fraction of one
                const float inverse_dt = 1.0f / PxMax(dt, 0.001f);
                // The force acts on the unsprung wheel before the suspension
                // constraints solve. Using Fz/g here over-corrected its velocity
                // by an order of magnitude and excited alternating lateral grip.
                const float corner_mass = wheel_actor ? wheel_actor->getMass() : PxMax(w.tire_load / 9.81f, 1.0f);
                const float effective_longitudinal_mass = 1.0f / (1.0f / corner_mass + wr_eff * wr_eff / wmoi);
                const float blend_lo = 0.5f;
                const float blend_hi = PxMax(spec.min_slip_speed * 2.0f, 1.0f);
                float omega = w.angular_velocity;
                // only the drive, the caliper in net_torque is signed against the step start spin and the
                // loop resigns it every substep instead
                const float drive_torque = w.drive_torque;
                // Near sideways travel the clamped slip angle no longer encodes
                // patch direction. Blend to the measured velocity as the *relaxed*
                // angle approaches its limit, away from launch and lock-up chatter.
                const float angle_limit = PxClamp(spec.max_slip_angle, 0.01f, 1.4f);
                const float rolling_direction = fabsf(vx) > 0.01f ? copysignf(1.0f, vx) : copysignf(1.0f, omega);
                // Match the torque PhysX receives from the actual contact point,
                // including camber and off-centre contact. Effective rolling radius
                // describes slip; it is not necessarily the contact force lever arm.
                PxVec3 mass_center = wheel_actor ? wheel_actor->getGlobalPose().transform(wheel_actor->getCMassLocalPose().p) : world_pos;
                PxVec3 force_point(0); float force_weight = 0;
                for (int r = 0; r < w.row_count; ++r) { float weight = w.contacts[r].load * w.contacts[r].friction_scale; force_point += w.contacts[r].point * weight; force_weight += weight; }
                force_point = force_weight > 0 ? force_point / force_weight : w.contact_point;
                PxVec3 contact_arm = force_point - mass_center;
                float longitudinal_lever = contact_arm.cross(wheel_fwd).dot(wheel_axis);
                float lateral_lever = contact_arm.cross(wheel_lat).dot(wheel_axis);
                float sum_long = 0.0f;
                float sum_lat = 0.0f;
                float sum_camber = 0.0f;
                float sum_slip_speed = 0.0f;
                float sum_slip_power = 0.0f;
                float sector_power[tire_thermal::sectors] = {};
                float sum_weight = 0.0f;
                float sum_saturation = 0.0f;
                float sum_brake = 0.0f;
                float sum_bearing = 0.0f;
                float sum_rolling = 0.0f;
                float rolling_work = 0.0f;
                const float rolling_moment = spec.rolling_resistance * w.tire_load * w.surface_rolling * wr_eff
                    * PxMax(1.0f + (1.0f - pressure_ratio) * 0.3f, 0.0f) + PxMax(w.soil_resistance, 0.0f) * wr_eff;
                float rolling_ground_spin = 0;
                float rolling_load = 0;
                for (int r = 0; r < w.row_count; ++r)
                {
                    const float weight = w.contacts[r].load * w.contacts[r].rolling_scale;
                    if (!w.contacts[r].hit || weight <= 0.0f)
                    {
                        continue;
                    }
                    rolling_load += weight;
                    if (const auto* ground = w.contacts[r].actor ? w.contacts[r].actor->is<PxRigidDynamic>() : nullptr)
                    {
                        rolling_ground_spin += weight * ground->getAngularVelocity().dot(wheel_axis);
                    }
                }
                rolling_ground_spin /= PxMax(rolling_load, 1e-6f);
                float brake_work = 0.0f;
                float patch_half_length = 0.0f;

                for (int step = 0; step < substep_count; step++)
                {
                    float wheel_speed = omega * wr_eff;
                    float slip_v_long = fabsf(wheel_speed - vx);
                    // include lateral motion, otherwise a sideways slide reads as at rest and
                    // falls back to the static friction model instead of the tire curve
                    float substep_slip_v = sqrtf(slip_v_long * slip_v_long + vy * vy);
                    float max_v = PxMax(fabsf(wheel_speed), ground_speed);

                    float slip_denominator = PxMax(PxMax(fabsf(vx), fabsf(wheel_speed)), 0.01f);
                    float raw_slip_ratio = PxClamp((wheel_speed - vx) / slip_denominator, -1.0f, 1.0f);
                    float raw_slip_angle = atan2f(vy, PxMax(fabsf(vx), 0.5f));
                    w.wheel_speed_slip = raw_slip_ratio;
                    relax_tire_slip(w, raw_slip_ratio, raw_slip_angle, ground_speed, wheel_speed, substep);

                    // smoothstep blend: 0 at rest, 1 at full speed, smooth transition in between
                    float blend_t = PxClamp((max_v - blend_lo) / PxMax(blend_hi - blend_lo, 0.01f), 0.0f, 1.0f);
                    float substep_weight = blend_t * blend_t * (3.0f - 2.0f * blend_t);

                    // static friction model (dominant at rest / very low speed)
                    // a damper alone needs creep to carry a slope load, so the tread also stores a
                    // deflection against the road. stiffness keeps omega dt at 0.5, stable at any step
                    if (substep_weight >= 1.0f)
                    {
                        w.stiction_long = 0.0f;
                        w.stiction_lat = 0.0f;
                    }
                    else
                    {
                        const float stiction_rate = 0.25f * inverse_dt;
                        const float limit_long = peak_force_long * 0.8f / PxMax(stiction_rate * effective_longitudinal_mass * inverse_dt, 1.0f);
                        const float limit_lat = peak_force_lat * 0.8f / PxMax(stiction_rate * corner_mass * inverse_dt, 1.0f);
                        w.stiction_long = PxClamp(w.stiction_long + (wheel_speed - vx) * substep, -limit_long, limit_long);
                        w.stiction_lat = PxClamp(w.stiction_lat + vy * substep, -limit_lat, limit_lat);
                    }
                    float static_lat_f = PxClamp(-(vy + w.stiction_lat * 0.25f * inverse_dt) * corner_mass * inverse_dt, -peak_force_lat * 0.8f, peak_force_lat * 0.8f);
                    float static_long_f = PxClamp((wheel_speed - vx + w.stiction_long * 0.25f * inverse_dt) * effective_longitudinal_mass * inverse_dt, -peak_force_long * 0.8f, peak_force_long * 0.8f);
                    float static_x = static_long_f / PxMax(peak_force_long * 0.8f, 1.0f);
                    float static_y = static_lat_f / PxMax(peak_force_lat * 0.8f, 1.0f);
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
                        brush_tire_params brush = evaluate_brush_params(spec, wr_eff, tread_width, w.tire_load, w.condition_stiffness, w.pressure_bar);
                        float slide_long = 0.0f;
                        float slide_lat = 0.0f;
                        if (fabsf(w.slip_angle) > 0.8f * angle_limit)
                        {
                            const float blend = PxClamp(5.0f * (fabsf(w.slip_angle) / angle_limit - 0.8f), 0.0f, 1.0f);
                            slide_long = lerp(w.slip_ratio * slip_denominator, wheel_speed - vx, blend);
                            slide_lat = lerp(tanf(PxClamp(curve_slip_angle, -angle_limit, angle_limit)) * fabsf(vx), vy, blend);
                        }
                        dynamic_force = evaluate_brush_model(spec, brush, w.slip_ratio, curve_slip_angle, dyn_camb, w.tire_load,
                            peak_force_long, peak_force_lat, camber_thrust_sign, saturation, rolling_direction, slide_long, slide_lat);
                        patch_half_length = brush.patch_half_length;
                    }
                    else
                    {
                        dynamic_force = evaluate_magic_formula(spec, w.slip_ratio, curve_slip_angle, dyn_camb, w.tire_load, peak_force_long, peak_force_lat, w.condition_stiffness, camber_thrust_sign, rolling_direction);
                    }

                    // blend between static friction and the tire curve
                    float substep_lat = static_lat_f * (1.0f - substep_weight) + dynamic_force.lateral * substep_weight;
                    float substep_long = static_long_f * (1.0f - substep_weight) + dynamic_force.longitudinal * substep_weight;
                    float substep_camber = dynamic_force.camber * substep_weight;

                    // reclamp after blend, static and curve peaks can otherwise stack past mu n
                    float ellipse_x = substep_long / PxMax(peak_force_long, 1.0f);
                    float ellipse_y = substep_lat / PxMax(peak_force_lat, 1.0f);
                    float ellipse = sqrtf(ellipse_x * ellipse_x + ellipse_y * ellipse_y);
                    if (ellipse > 1.0f)
                    {
                        substep_long /= ellipse;
                        substep_lat /= ellipse;
                        substep_camber /= ellipse;
                    }

                    sum_long += substep_long;
                    sum_lat += substep_lat;
                    sum_camber += substep_camber;
                    sum_slip_speed += substep_slip_v;
                    // Friction work is force dotted with relative sliding velocity.
                    // A stationary burnout still dissipates power at the tread.
                    const float power = PxMax(substep_long * (wheel_speed - vx) - substep_lat * vy, 0.0f);
                    sum_slip_power += power;
                    const tire_thermal::footprint patch(w.rotation + 0.5f * omega * substep);
                    sector_power[patch.first] += power * substep_inverse * (1.0f - patch.fraction);
                    sector_power[patch.second] += power * substep_inverse * patch.fraction;
                    sum_weight += substep_weight;
                    sum_saturation += saturation;

                    // everything acting on the spin except the caliper, the patch torque included because
                    // the next substep reads its slip from this integration
                    float bearing_torque = -omega * spec.bearing_friction * wmoi;
                    sum_bearing += bearing_torque;
                    // The displaced normal-pressure resultant opposes rolling.
                    // Fade through zero so resistance cannot start a resting wheel.
                    float rolling_torque = -PxClamp((omega - rolling_ground_spin) * wr_eff / 0.5f, -1.0f, 1.0f) * rolling_moment;
                    sum_rolling += rolling_torque;
                    float free_torque = drive_torque + substep_long * longitudinal_lever + substep_lat * lateral_lever + bearing_torque + rolling_torque;

                    // a caliper stops a wheel, it never drives one backwards, so it is capped at the torque
                    // that brings the spin to exactly zero. this is what removes lockup chatter
                    float stopping = -(omega * wmoi / substep + free_torque);
                    float brake_signed = PxClamp(stopping, -w.brake_torque, w.brake_torque);
                    sum_brake += brake_signed;

                    float previous_omega = omega;
                    omega += (free_torque + brake_signed) / wmoi * substep;
                    brake_work += fabsf(brake_signed * (previous_omega + omega) * 0.5f) * substep;
                    rolling_work += PxMax(-rolling_torque * ((previous_omega + omega) * 0.5f - rolling_ground_spin), 0.0f) * substep;
                    w.rotation += omega * substep;
                }

                float long_f = sum_long * substep_inverse;
                float lat_f = sum_lat * substep_inverse;
                float slip_v = sum_slip_speed * substep_inverse;
                float pacejka_weight = sum_weight * substep_inverse;
                float mean_brake = sum_brake * substep_inverse;
                w.force_debug.brake_torque = mean_brake;
                float wheel_speed = omega * wr_eff;
                w.tire_saturation = sum_saturation * substep_inverse;
                w.friction_use = PxMin(sqrtf(PxSqr(long_f / PxMax(peak_force_long, 1.0f)) + PxSqr(lat_f / PxMax(peak_force_lat, 1.0f))), 1.0f);
                w.slip_power = sum_slip_power * substep_inverse;
                w.contact_patch_length = patch_half_length * 2.0f;
                // physx gets what the caliper actually did, not what it was asked for
                const float mean_rolling = sum_rolling * substep_inverse;
                w.net_torque = drive_torque + mean_brake + sum_bearing * substep_inverse + mean_rolling;
                w.force_debug.rolling_torque = wheel_axis * mean_rolling;
                // Equivalent force for the existing skeleton arrow; the applied
                // wrench is the torque above, not a tangential contact force.
                w.force_debug.rolling = wheel_fwd * (mean_rolling / wr_eff);
                w.force_debug.rolling_point = mass_center;
                if (rolling_load > 0)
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
                            safe_add_torque(ground, -w.force_debug.rolling_torque * (weight / rolling_load));
                        }
                    }
                }
                w.brake_temp = PxMin(w.brake_temp + 0.9f * brake_work / PxMax(spec.brake_thermal_mass * spec.brake_specific_heat, 1.0f), spec.brake_max_temp);

                if (log_pacejka)
                {
                    SP_LOG_INFO("[%s] blend=%.2f, lat_f=%.1f, long_f=%.1f", wheel_name, pacejka_weight, lat_f, long_f);
                }

                float rolling_power = rolling_work / PxMax(dt, 1e-6f);

                // zone load comes from the tread rows the contact probes actually loaded, so where a tire
                // cooks follows the measured patch rather than an estimate made from camber alone
                float zone_share[3];
                compute_zone_share(w, i == front_left || i == rear_left, zone_share);

                float slip_energy = sum_slip_power * substep_inverse * dt;
                w.dissipated_energy_j += slip_energy;
                if (w.thermal.contact_average(w.rotation) > spec.tire_damage_temp)
                    w.damage = PxClamp(w.damage + slip_energy / spec.tire_damage_energy, 0.0f, 1.0f);
                integrate_tire_thermal(w.thermal, spec, zone_share, w.rotation, sector_power, rolling_power, environment_enabled ? (body->getLinearVelocity() - wind_velocity).magnitude() : ground_speed, dt, environment_enabled ? ambient_temperature : NAN, environment_enabled ? road_temperature : NAN, environment_enabled ? 1.0f : 0.0f, PxClamp(w.water_depth / 0.0005f, 0.0f, 1.0f));

                // --- tire wear (per-zone based on local temperature) ---
                float total_wear = 0.0f;
                for (int z = 0; z < 3; z++)
                {
                    float zone_excess = PxMax(w.thermal.contact(w.rotation, z) - spec.tire_optimal_temp, 0.0f) / PxMax(spec.tire_temp_range, 1.0f);
                    float zone_wear = spec.tire_wear_rate * (1.0f + zone_excess * spec.tire_wear_heat_mult);
                    total_wear += zone_wear;
                }
                float wear_rate = total_wear / 3.0f;
                float wear_amount = wear_rate * slip_v * dt;
                w.wear = PxMin(w.wear + PxMax(wear_amount, 0.0f), 1.0f);

                w.lateral_force = lat_f;
                w.camber_force = sum_camber * substep_inverse;
                w.longitudinal_force = long_f;

                PxVec3 fpos = w.grounded ? w.contact_point : world_pos;
                PxVec3 tire_force = wheel_lat * lat_f + wheel_fwd * long_f;
                w.force_debug.tire_point = force_point;
                w.force_debug.longitudinal = wheel_fwd * long_f;
                w.force_debug.lateral = wheel_lat * lat_f;
                // same body as the normal force (wheel), so the suspension carries the wrench
                // chassis-at-patch skipped anti-squat and invented wheelie pitch / yaw couples
                PxRigidDynamic* force_body = wheel_actor ? wheel_actor : body;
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
                if (w.grounded && plough_depth > 0.0f && ground_speed > 0.5f)
                {
                    const float plough_drag = 0.5f * 1000.0f * 0.7f * cfg.wheel_width_for(i) * plough_depth * ground_speed * ground_speed;
                    safe_add_force_at_pos(force_body, -(wheel_fwd * vx + wheel_lat * vy) * (plough_drag / ground_speed), fpos);
                }

                if (wheel_actor)
                {
                    // Drive, brake, bearing and rolling moments; patch force already spins the wheel down
                    // through its contact offset so adding long_f times radius here counted it twice
                    safe_add_torque(wheel_actor, wheel_axis * w.net_torque);
                    if (multibody.corners[i].upright)
                    {
                        // caliper on upright only, irs drive reaction must not pitch the knuckle
                        safe_add_torque(multibody.corners[i].upright, wheel_axis * (-mean_brake - sum_bearing * substep_inverse));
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

    void Simulation::integrate_airborne_wheel(int i, PxRigidDynamic* wheel_actor, const PxVec3& wheel_axis, float wmoi, float dt)
    {
        wheel& w = wheels[i];
        const char* wheel_name = wheel_names[i];
        if (log_pacejka)
        {
            SP_LOG_INFO("[%s] airborne: grounded=%d, tire_load=%.1f", wheel_name, w.grounded, w.tire_load);
        }
        w.slip_angle = w.slip_ratio = w.wheel_speed_slip = w.lateral_force = w.camber_force = w.longitudinal_force = 0.0f;
        w.friction_use = w.slip_power = 0.0f;
        w.peak_force_lat = w.peak_force_long = 0.0f;
        w.stiction_long = w.stiction_lat = 0.0f;

        float drag_torque = -w.angular_velocity * spec.bearing_friction * wmoi;
        float spin_retain = powf(PxClamp(spec.airborne_wheel_decay, 0.0f, 1.0f), dt * 200.0f);
        if (dt > 1e-5f)
        {
            drag_torque += w.angular_velocity * (spin_retain - 1.0f) * wmoi / dt;
        }
        float free_torque = w.drive_torque + drag_torque;
        float brake_signed = PxClamp(-(w.angular_velocity * wmoi / dt + free_torque), -w.brake_torque, w.brake_torque);
        w.force_debug.brake_torque = brake_signed;
        w.net_torque = free_torque + brake_signed;
        float final_spin = w.angular_velocity + w.net_torque * dt / wmoi;
        float brake_work = fabsf(brake_signed * (w.angular_velocity + final_spin) * 0.5f) * dt;
        w.brake_temp = PxMin(w.brake_temp + 0.9f * brake_work / PxMax(spec.brake_thermal_mass * spec.brake_specific_heat, 1.0f), spec.brake_max_temp);
        if (wheel_actor)
        {
            // irs: only the brake caliper reacts on the upright, drive is internal to the chassis
            safe_add_torque(wheel_actor, wheel_axis * w.net_torque);
            if (multibody.corners[i].upright)
            {
                safe_add_torque(multibody.corners[i].upright, wheel_axis * (-brake_signed - drag_torque));
            }
        }

        const float shares[3] = { 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f };
        integrate_tire_thermal(w.thermal, spec, shares, w.rotation, nullptr, 0.0f, (body->getLinearVelocity() - wind_velocity).magnitude(), dt, environment_enabled ? ambient_temperature : NAN);
        w.rotation += w.angular_velocity * dt;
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
                safe_add_torque(multibody.corners[i].upright, torque);
                if (const PxRigidDynamic* ground_actor = wheels[i].contact_actor ? wheels[i].contact_actor->is<PxRigidDynamic>() : nullptr)
                {
                    safe_add_torque(const_cast<PxRigidDynamic*>(ground_actor), -torque);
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

            // finite wheel inertia is required before torque integration
            float wheel_mass_safe = (std::isfinite(cfg.wheel_mass) && cfg.wheel_mass > 0.0f) ? cfg.wheel_mass : 20.0f;

            float wdf = get_weight_distribution_front();
            // ride rates must track spring supported mass, not body only mass after
            // subtracting arb coilover and diff actors that still hang on the chassis
            float spring_mass = sprung_mass();
            float axle_mass[2] = { spring_mass * wdf * 0.5f, spring_mass * (1.0f - wdf) * 0.5f };
            float freq[2]      = { spec.front_spring_freq, spec.rear_spring_freq };

            for (int i = 0; i < wheel_count; i++)
            {
                int axle   = is_front(i) ? 0 : 1;
                float mass = axle_mass[axle];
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
            // spawn near spring equilibrium with sweep clearance to avoid initial overlap
            float front_mass_per_wheel = sprung_mass() * get_weight_distribution_front() * 0.5f;
            float front_omega = 2.0f * PxPi * spec.front_spring_freq;
            float front_stiffness = front_mass_per_wheel * front_omega * front_omega;
            float expected_sag = PxClamp(
                (front_mass_per_wheel * 9.81f) / front_stiffness,
                0.0f,
                cfg.suspension_travel * 0.8f);
            float avg_wheel_r = (cfg.front_wheel_radius + cfg.rear_wheel_radius) * 0.5f;
            float spawn_y = avg_wheel_r + cfg.suspension_height - expected_sag + 0.02f;

            body = params.physics->createRigidDynamic(PxTransform(PxVec3(0, spawn_y, 0)));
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
            else
            {
                PxShape* chassis = params.physics->createShape(
                    PxBoxGeometry(cfg.width * 0.5f, cfg.height * 0.5f, cfg.length * 0.5f),
                    *material,
                    true
                );
                if (chassis)
                {
                    body->attachShape(*chassis);
                    chassis->release();
                    fallback_chassis = true;
                    update_fallback_chassis();
                }
            }

            PxVec3 com(spec.center_of_mass_x, spec.center_of_mass_y, spec.center_of_mass_z);
            apply_chassis_mass_properties(chassis_mass(), com);
            body->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, false);
            body->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_CCD, true);
            body->setLinearDamping(spec.linear_damping);
            body->setAngularDamping(spec.angular_damping);

            PxShape* chassis_shapes[16]; PxU32 shape_count = body->getShapes(chassis_shapes, 16);
            for (PxU32 i = 0; i < shape_count; ++i) chassis_shapes[i]->setSimulationFilterData(PxFilterData(0, 0, 2, multibody_collision_group()));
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

            PxU32 shape_count = body->getNbShapes();
            if (shape_count > 0)
            {
                std::vector<PxShape*> shapes(shape_count);
                body->getShapes(shapes.data(), shape_count);
                for (PxShape* shape : shapes)
                {
                    body->detachShape(*shape);
                }
            }

            fallback_chassis = false;
            int shapes_attached = 0;
            if (material)
            {
                for (PxConvexMesh* mesh : meshes)
                {
                    if (!mesh)
                    {
                        continue;
                    }

                    PxConvexMeshGeometry geometry(mesh);
                    PxShape* shape = physics->createShape(geometry, *material, true);
                    if (!shape)
                    {
                        continue;
                    }

                    shape->setFlag(PxShapeFlag::eVISUALIZATION, true);
                    shape->setSimulationFilterData(PxFilterData(0, 0, 2, multibody_collision_group()));
                    body->attachShape(*shape);
                    shape->release();
                    shapes_attached++;
                }
            }

            if (PxScene* scene = body->getScene())
            {
                scene->flushQueryUpdates();
            }

            PxVec3 com(spec.center_of_mass_x, spec.center_of_mass_y, spec.center_of_mass_z);
            apply_chassis_mass_properties(chassis_mass(), com);
            if (multibody.initialized)
            {
                update_assembled_center_of_mass();
            }

            if (!vertices.empty())
            {
                compute_aero_from_shape(vertices);
            }

            return shapes_attached > 0;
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
            update_mass_properties();
    }


    bool Simulation::rebuild_vehicle_geometry()
    {
            compute_constants();
            update_fallback_chassis();
            update_mass_properties();
            return !multibody.initialized || rebuild_multibody();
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
            battery.energy_j = spec.battery_capacity_kwh * 3600000.0f * spec.battery_initial_soc;
            battery.temperature = (environment_enabled ? ambient_temperature : spec.brake_ambient_temp);
            engine_running = true;
            starter_engaged = false;
            regen_axle_torque = 0;
            engine_rpm = spec.engine_idle_rpm;
            engine_rotation = 0.0f;
            visual_rotations = {};
            current_gear = (spec.gear_count > 2) ? 2 : 1;
            shift_timer = 0.0f;
            is_shifting = false;
            power_shift = false;
            clutch = 0.0f;
            shift_cooldown = 0.0f;
            last_shift_direction = 0;
            previous_automatic_throttle = 0.0f;
            boost_pressure = 0.0f;
            nitrous_requested = false;
            nitrous_delivery = 0.0f;
            motor_torque = 0.0f;
            engine_output_torque = 0.0f;
            engine_net_output_torque = 0.0f;
            axle_drive_torque = 0.0f;
            rev_limiter_active = false;
            downshift_blip_timer = 0.0f;
            driveshaft_twist = 0.0f;
            driveshaft_torque = 0.0f;
            gearbox_input_angular_velocity = 0.0f;
            tc_reduction = 0.0f;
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
                wheels[i].wear = 0.0f;
                wheels[i].damage = 0;
                wheels[i].dissipated_energy_j = 0;
                wheels[i].thermal = {};
                wheels[i].thermal.surface[0] = environment_enabled ? ambient_temperature : PxMax(spec.tire_ambient_temp, 0.0f);
                wheels[i].thermal.surface[1] = environment_enabled ? ambient_temperature : PxMax(spec.tire_ambient_temp, 0.0f);
                wheels[i].thermal.surface[2] = environment_enabled ? ambient_temperature : PxMax(spec.tire_ambient_temp, 0.0f);
                wheels[i].thermal.core = environment_enabled ? ambient_temperature : PxMax(spec.tire_ambient_temp, 0.0f);
                wheels[i].effective_radius = cfg.wheel_radius_for(i);
                wheels[i].dynamic_camber = 0.0f;
                wheels[i].dynamic_toe = 0.0f;
                wheels[i].bump_steer = 0.0f;
                wheels[i].motion_ratio = 1.0f;
                wheels[i].condition_grip = 1.0f;
                wheels[i].condition_stiffness = 1.0f;
                wheels[i].condition_relaxation = 1.0f;
                wheels[i].temperature_grip = 1.0f;
                wheels[i].wear_grip = 1.0f;
                wheels[i].brake_efficiency = 1.0f;
            }
    }


    void Simulation::load_car(const car_preset& new_spec)
    {
            active_upgrades previous_upgrades = upgrades;
            car_preset previous_base = base_spec;
            car_preset previous_spec = spec;
            config previous_config = cfg;
            upgrades = active_upgrades{};
            lsd_kit_fitted = false;
            apply_car_spec(new_spec, true);

            if (!rebuild_vehicle_geometry())
            {
                SP_LOG_ERROR("failed to rebuild suspension for car preset");
                upgrades = previous_upgrades;
                base_spec = previous_base;
                spec = previous_spec;
                cfg = previous_config;
                compute_constants();
                update_fallback_chassis();
                update_mass_properties();
                return;
            }
            condition = vehicle_condition{};
            oil_wear_pending = chassis_wear_pending = 0.0;
            reset_drivetrain_transients();
            prev_velocity = body ? body->getLinearVelocity() : PxVec3(0.0f);
            reset_wheel_thermals();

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
        const float belt = engine.turbo_enabled && engine.forced_induction > 0 &&
            (!base_spec.turbo_enabled || base_spec.forced_induction == 0) ? 0.04f : 0.0f;
        return engine.engine_peak_torque * (oil + belt) *
            PxClamp(speed / PxMax(engine.engine_redline_rpm * PxTwoPi / 60.0f, 1.0f), 0.0f, 1.5f);
    }

    bool Simulation::set_condition(const vehicle_condition& value)
    {
        if (!std::isfinite(value.oil_quality) || !std::isfinite(value.oil_temperature) ||
            !std::isfinite(value.chassis_quality) || !std::isfinite(value.distance_km) ||
            !std::isfinite(value.oil_distance_km) || !std::isfinite(value.nitrous_kg)) return false;
        condition = value;
        oil_wear_pending = chassis_wear_pending = 0.0;
        condition.oil_quality = PxClamp(value.oil_quality, 0.0f, 1.0f);
        condition.chassis_quality = PxClamp(value.chassis_quality, 0.0f, 1.0f);
        condition.oil_temperature = PxClamp(value.oil_temperature, -40.0f, 200.0f);
        condition.distance_km = PxClamp(value.distance_km, 0.0, 10000000.0);
        condition.oil_distance_km = PxClamp(value.oil_distance_km, 0.0, condition.distance_km);
        condition.nitrous_kg = PxClamp(value.nitrous_kg, 0.0f, 5.0f);
        return true;
    }

    bool Simulation::service_vehicle(const std::string& service)
    {
        if (body && body->getLinearVelocity().magnitude() > 0.5f) return false;
        if (service == "oil" && base_spec.engine_peak_torque > 0.0f)
        {
            condition.oil_quality = 1.0f;
            oil_wear_pending = 0.0;
            condition.oil_distance_km = 0.0f;
        }
        else if (service == "chassis") { condition.chassis_quality = 1.0f; chassis_wear_pending = 0.0; }
        else if (service == "nitrous_refill" && upgrades.nitrous > 0) condition.nitrous_kg = 5.0f;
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
        enum class upgrade_requirement
        {
            none,
            combustion,
            boost,
            propshaft,
            awd,
            gearbox,
            open_diff
        };

        struct upgrade_part
        {
            const char* name;
            int active_upgrades::* stage;
            int car_preset::* authored_max; // nullptr when the shop fixes the stage count
            int fixed_max;
            upgrade_requirement requirement;
        };

        const upgrade_part upgrade_parts[] =
        {
            { "engine",           &active_upgrades::engine,           &car_preset::engine_stage_max,     0, upgrade_requirement::none },
            { "suspension",       &active_upgrades::suspension,       nullptr,                           3, upgrade_requirement::none },
            { "tires",            &active_upgrades::tires,            nullptr,                          13, upgrade_requirement::none },
            { "brakes",           &active_upgrades::brakes,           &car_preset::brakes_stage_max,     0, upgrade_requirement::none },
            { "aero",             &active_upgrades::aero,             &car_preset::aero_stage_max,       0, upgrade_requirement::none },
            { "weight",           &active_upgrades::weight,           &car_preset::weight_stage_max,     0, upgrade_requirement::none },
            { "exhaust",          &active_upgrades::exhaust,          &car_preset::exhaust_stage_max,    0, upgrade_requirement::none },
            { "intake",           &active_upgrades::intake,           &car_preset::intake_stage_max,     0, upgrade_requirement::none },
            { "turbo",            &active_upgrades::turbo,            &car_preset::turbo_stage_max,      0, upgrade_requirement::none },
            { "ecu",              &active_upgrades::ecu,              nullptr,                           1, upgrade_requirement::combustion },
            { "port_polish",      &active_upgrades::port_polish,      nullptr,                           1, upgrade_requirement::combustion },
            { "engine_balance",   &active_upgrades::engine_balance,   nullptr,                           1, upgrade_requirement::combustion },
            { "displacement",     &active_upgrades::displacement,     nullptr,                           1, upgrade_requirement::combustion },
            { "intercooler",      &active_upgrades::intercooler,      nullptr,                           2, upgrade_requirement::boost },
            { "exhaust_manifold", &active_upgrades::exhaust_manifold, nullptr,                           1, upgrade_requirement::combustion },
            { "clutch",           &active_upgrades::clutch,           nullptr,                           3, upgrade_requirement::combustion },
            { "flywheel",         &active_upgrades::flywheel,         nullptr,                           3, upgrade_requirement::combustion },
            { "driveshaft",       &active_upgrades::driveshaft,       nullptr,                           1, upgrade_requirement::propshaft },
            { "transmission",     &active_upgrades::transmission,     nullptr,                           3, upgrade_requirement::gearbox },
            { "lsd",              &active_upgrades::lsd,              nullptr,                           4, upgrade_requirement::open_diff },
            { "yaw_control",      &active_upgrades::yaw_control,      nullptr,                           1, upgrade_requirement::awd },
            { "brake_controller", &active_upgrades::brake_controller, nullptr,                           1, upgrade_requirement::none },
            { "supercharger",     &active_upgrades::supercharger,     nullptr, 1, upgrade_requirement::combustion },
            { "nitrous",          &active_upgrades::nitrous,          nullptr, 1, upgrade_requirement::combustion },
            { "torque_controller",&active_upgrades::torque_controller,nullptr, 1, upgrade_requirement::awd },
            { "rigidity",         &active_upgrades::rigidity,         nullptr,                           1, upgrade_requirement::none },
        };

        struct tuning_setting
        {
            const char* key;
            const char* label;
            const char* part;
            int stage;
            float minimum, maximum, step;
            float car_preset::* field;
            int gear;
        };

        const tuning_setting tuning_settings[] =
        {
            { "spring_front", "FRONT SPRING (Hz)", "suspension", 3, 0.8f, 4.5f, 0.05f, &car_preset::front_spring_freq, -1 },
            { "spring_rear", "REAR SPRING (Hz)", "suspension", 3, 0.8f, 4.5f, 0.05f, &car_preset::rear_spring_freq, -1 },
            { "damper_front", "FRONT DAMPING RATIO", "suspension", 2, 0.15f, 1.5f, 0.05f, &car_preset::front_damping_ratio, -1 },
            { "damper_rear", "REAR DAMPING RATIO", "suspension", 2, 0.15f, 1.5f, 0.05f, &car_preset::rear_damping_ratio, -1 },
            { "bump", "BUMP DAMPING SCALE", "suspension", 3, 0.2f, 2.0f, 0.05f, &car_preset::damping_bump_ratio, -1 },
            { "rebound", "REBOUND DAMPING SCALE", "suspension", 3, 0.2f, 2.5f, 0.05f, &car_preset::damping_rebound_ratio, -1 },
            { "ride_front", "FRONT RIDE OFFSET (m)", "suspension", 1, -0.05f, 0.05f, 0.005f, &car_preset::ride_offset_front, -1 },
            { "ride_rear", "REAR RIDE OFFSET (m)", "suspension", 1, -0.05f, 0.05f, 0.005f, &car_preset::ride_offset_rear, -1 },
            { "arb_front", "FRONT ANTI-ROLL (N/m)", "suspension", 3, 0.0f, 100000.0f, 1000.0f, &car_preset::front_arb_stiffness, -1 },
            { "arb_rear", "REAR ANTI-ROLL (N/m)", "suspension", 3, 0.0f, 100000.0f, 1000.0f, &car_preset::rear_arb_stiffness, -1 },
            { "camber_front", "FRONT CAMBER (rad)", "suspension", 3, -0.105f, 0.035f, 0.005f, &car_preset::front_camber, -1 },
            { "camber_rear", "REAR CAMBER (rad)", "suspension", 3, -0.105f, 0.035f, 0.005f, &car_preset::rear_camber, -1 },
            { "toe_front", "FRONT TOE (rad)", "suspension", 3, -0.018f, 0.018f, 0.001f, &car_preset::front_toe, -1 },
            { "toe_rear", "REAR TOE (rad)", "suspension", 3, -0.018f, 0.018f, 0.001f, &car_preset::rear_toe, -1 },
            { "lsd_accel", "LSD POWER LOCK", "lsd", 4, 0.0f, 1.0f, 0.02f, &car_preset::lsd_lock_ratio_accel, -1 },
            { "lsd_decel", "LSD COAST LOCK", "lsd", 4, 0.0f, 1.0f, 0.02f, &car_preset::lsd_lock_ratio_decel, -1 },
            { "lsd_preload", "LSD PRELOAD (Nm)", "lsd", 4, 0.0f, 300.0f, 5.0f, &car_preset::lsd_preload, -1 },
            { "torque_split", "FRONT TORQUE FRACTION", "torque_controller", 1, 0.0f, 1.0f, 0.02f, &car_preset::torque_split_front, -1 },
            { "nitrous_flow", "NITROUS FLOW (kg/s)", "nitrous", 1, 0.01f, 0.06f, 0.005f, nullptr, -1 },
            { "gear_1", "GEAR 1 RATIO", "transmission", 3, 0.4f, 6.0f, 0.02f, nullptr, 2 },
            { "gear_2", "GEAR 2 RATIO", "transmission", 3, 0.4f, 6.0f, 0.02f, nullptr, 3 },
            { "gear_3", "GEAR 3 RATIO", "transmission", 3, 0.4f, 6.0f, 0.02f, nullptr, 4 },
            { "gear_4", "GEAR 4 RATIO", "transmission", 3, 0.4f, 6.0f, 0.02f, nullptr, 5 },
            { "gear_5", "GEAR 5 RATIO", "transmission", 3, 0.4f, 6.0f, 0.02f, nullptr, 6 },
            { "gear_6", "GEAR 6 RATIO", "transmission", 3, 0.4f, 6.0f, 0.02f, nullptr, 7 },
            { "gear_7", "GEAR 7 RATIO", "transmission", 3, 0.4f, 6.0f, 0.02f, nullptr, 8 },
            { "gear_8", "GEAR 8 RATIO", "transmission", 3, 0.4f, 6.0f, 0.02f, nullptr, 9 },
            { "gear_9", "GEAR 9 RATIO", "transmission", 3, 0.4f, 6.0f, 0.02f, nullptr, 10 },
            { "bump_front", "FRONT BUMP SCALE", "suspension", 3, 0.25f, 2.0f, 0.05f, &car_preset::front_bump_scale, -1 },
            { "bump_rear", "REAR BUMP SCALE", "suspension", 3, 0.25f, 2.0f, 0.05f, &car_preset::rear_bump_scale, -1 },
            { "rebound_front", "FRONT REBOUND SCALE", "suspension", 3, 0.25f, 2.0f, 0.05f, &car_preset::front_rebound_scale, -1 },
            { "rebound_rear", "REAR REBOUND SCALE", "suspension", 3, 0.25f, 2.0f, 0.05f, &car_preset::rear_rebound_scale, -1 },
        };

        const upgrade_part* find_upgrade_part(const std::string& name)
        {
            for (const upgrade_part& part : upgrade_parts)
            {
                if (name == part.name)
                {
                    return &part;
                }
            }
            return nullptr;
        }
    }


    int Simulation::get_upgrade_stage(const std::string& part) const
    {
            const upgrade_part* entry = find_upgrade_part(part);
            return entry ? upgrades.*(entry->stage) : -1;
    }


    int Simulation::get_upgrade_stage_max(const std::string& part) const
    {
            const upgrade_part* entry = find_upgrade_part(part);
            if (!entry)
            {
                return 0;
            }

            const car_preset& base = base_spec;
            bool available = true;
            switch (entry->requirement)
            {
                case upgrade_requirement::combustion: available = base.engine_peak_torque > 0.0f; break;
                case upgrade_requirement::boost:      available = base.engine_peak_torque > 0.0f; break;
                case upgrade_requirement::propshaft:  available = base.drivetrain_type != 1; break;
                case upgrade_requirement::awd:        available = base.drivetrain_type == 2; break;
                case upgrade_requirement::gearbox:    available = base.gear_count > 3; break;
                case upgrade_requirement::open_diff:  available = base.diff_type != 1; break;
                default: break;
            }
            if (!available)
            {
                return 0;
            }
            return PxMax(entry->authored_max ? base.*(entry->authored_max) : entry->fixed_max, 0);
    }


    bool Simulation::set_upgrade_stage(const std::string& part, int stage)
    {
            const upgrade_part* entry = find_upgrade_part(part);
            if (!entry)
            {
                return false;
            }
            if (stage < 0 || stage > get_upgrade_stage_max(part) ||
                (body && body->getLinearVelocity().magnitude() > 0.5f)) return false;
            const active_upgrades previous = upgrades;
            if (upgrades.*(entry->stage) != stage)
            {
                upgrades.*(entry->stage) = stage;
                if (stage > 0 && part == "supercharger") upgrades.turbo = 0;
                if (stage > 0 && part == "turbo") upgrades.supercharger = 0;
                if (!reapply_upgrades())
                {
                    upgrades = previous;
                    return false;
                }
                if (part == "tires")
                {
                    for (auto& wheel : wheels) { wheel.wear = 0.0f; wheel.damage = 0.0f; }
                }
            }
            return true;
    }


    std::vector<Simulation::setting_info> Simulation::get_upgrade_settings() const
    {
        std::vector<setting_info> result;
        for (const auto& setting : tuning_settings)
        {
            if (setting.gear >= spec.gear_count) continue;
            result.push_back({setting.key, setting.label, setting.part, setting.minimum, setting.maximum,
                setting.step, get_upgrade_setting(setting.key), setting.stage});
        }
        result.push_back({"brake_bias", "FRONT BRAKE FRACTION", "brake_controller", 0.4f, 0.8f, 0.01f, spec.brake_bias_front, 1});
        result.push_back({"final_drive", "FINAL DRIVE SCALE", "transmission", 0.8f, 1.25f, 0.01f, upgrades.final_drive_scale, 3});
        return result;
    }

    float Simulation::get_upgrade_setting(const std::string& setting) const
    {
        if (setting == "brake_bias") return spec.brake_bias_front;
        if (setting == "final_drive") return upgrades.final_drive_scale;
        for (size_t i = 0; i < std::size(tuning_settings); ++i)
        {
            const auto& entry = tuning_settings[i];
            if (setting != entry.key) continue;
            if (entry.field) return spec.*(entry.field);
            if (entry.gear >= 2 && entry.gear < spec.gear_count) return spec.gear_ratios[entry.gear];
            return (upgrades.tuning_mask & (1ull << i)) ? upgrades.tuning_values[i] : 0.03f;
        }
        return 0.0f;
    }

    bool Simulation::set_upgrade_setting(const std::string& setting, float value)
    {
        if (!std::isfinite(value) || (body && body->getLinearVelocity().magnitude() > 0.5f)) return false;
        const active_upgrades previous = upgrades;
        bool found = false;
        if (setting == "brake_bias" && upgrades.brake_controller > 0)
        {
            upgrades.brake_bias_front = PxClamp(value, 0.4f, 0.8f);
            found = true;
        }
        else if (setting == "final_drive" && upgrades.transmission >= 3)
        {
            upgrades.final_drive_scale = PxClamp(value, 0.8f, 1.25f);
            found = true;
        }
        for (size_t i = 0; i < std::size(tuning_settings); ++i)
        {
            const auto& entry = tuning_settings[i];
            if (setting != entry.key || get_upgrade_stage(entry.part) < entry.stage || entry.gear >= spec.gear_count) continue;
            value = PxClamp(value, entry.minimum, entry.maximum);
            // Keep forward gears ordered; otherwise the automatic can hunt or over-rev on a downshift.
            if (entry.gear >= 2)
            {
                if (entry.gear > 2 && value >= spec.gear_ratios[entry.gear - 1]) return false;
                if (entry.gear + 1 < spec.gear_count && value <= spec.gear_ratios[entry.gear + 1]) return false;
            }
            upgrades.tuning_values[i] = value;
            upgrades.tuning_mask |= 1ull << i;
            found = true;
        }
        if (!found) return false;
        if (reapply_upgrades()) return true;
        upgrades = previous;
        return false;
    }


    bool Simulation::save_tuning(const std::string& path) const
    {
        if (path.empty()) return false;
        pugi::xml_document doc;
        auto root = doc.append_child("garage");
        root.append_attribute("version") = 1;
        root.append_attribute("car") = base_spec.name ? base_spec.name : "";
        for (const auto& part : upgrade_parts)
        {
            auto node = root.append_child("part");
            node.append_attribute("key") = part.name;
            node.append_attribute("stage") = upgrades.*(part.stage);
        }
        for (const auto& setting : get_upgrade_settings())
        {
            if (get_upgrade_stage(setting.part) < setting.min_stage) continue;
            auto node = root.append_child("setting");
            node.append_attribute("key") = setting.key.c_str();
            node.append_attribute("value") = setting.value;
        }
        auto state = root.append_child("condition");
        state.append_attribute("oil") = condition.oil_quality;
        state.append_attribute("temperature") = condition.oil_temperature;
        state.append_attribute("chassis") = condition.chassis_quality;
        state.append_attribute("km") = condition.distance_km;
        state.append_attribute("oil_km") = condition.oil_distance_km;
        state.append_attribute("nitrous") = condition.nitrous_kg;
        const std::string temporary = path + ".tmp";
        if (!doc.save_file(temporary.c_str())) return false;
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
    }

    bool Simulation::load_tuning(const std::string& path)
    {
        if (body && body->getLinearVelocity().magnitude() > 0.5f) return false;
        pugi::xml_document doc;
        if (!doc.load_file(path.c_str())) return false;
        auto root = doc.child("garage");
        if (root.attribute("version").as_int() != 1 ||
            std::string(root.attribute("car").as_string()) != (base_spec.name ? base_spec.name : "")) return false;
        const auto previous = upgrades;
        const auto previous_condition = condition;
        active_upgrades loaded;
        for (auto node : root.children("part"))
        {
            if (const auto* part = find_upgrade_part(node.attribute("key").as_string()))
                loaded.*(part->stage) = PxClamp(node.attribute("stage").as_int(), 0, get_upgrade_stage_max(part->name));
        }
        if (loaded.supercharger > 0) loaded.turbo = 0;
        for (auto node : root.children("setting"))
        {
            const std::string key = node.attribute("key").as_string();
            const float value = node.attribute("value").as_float();
            if (!std::isfinite(value)) return false;
            if (key == "brake_bias") loaded.brake_bias_front = PxClamp(value, 0.4f, 0.8f);
            if (key == "final_drive") loaded.final_drive_scale = PxClamp(value, 0.8f, 1.25f);
            for (size_t i = 0; i < std::size(tuning_settings); ++i)
            {
                const auto& setting = tuning_settings[i];
                if (key != setting.key) continue;
                loaded.tuning_values[i] = PxClamp(value, setting.minimum, setting.maximum);
                loaded.tuning_mask |= 1ull << i;
            }
        }
        vehicle_condition restored;
        auto state = root.child("condition");
        restored.oil_quality = state.attribute("oil").as_float(1.0f);
        restored.oil_temperature = state.attribute("temperature").as_float(20.0f);
        restored.chassis_quality = state.attribute("chassis").as_float(1.0f);
        restored.distance_km = state.attribute("km").as_double();
        restored.oil_distance_km = state.attribute("oil_km").as_double();
        restored.nitrous_kg = state.attribute("nitrous").as_float();
        if (!set_condition(restored)) return false;
        upgrades = loaded;
        const auto candidate = make_upgraded_spec(base_spec, loaded);
        for (int g = 3; g < candidate.gear_count; ++g)
        {
            if (candidate.gear_ratios[g] >= candidate.gear_ratios[g - 1])
            {
                upgrades = previous;
                condition = previous_condition;
                return false;
            }
        }
        if (reapply_upgrades()) return true;
        upgrades = previous;
        condition = previous_condition;
        return false;
    }


    car_preset Simulation::preview_upgrade_stage(const std::string& part, int stage)
    {
            active_upgrades candidate = upgrades;
            if (const upgrade_part* entry = find_upgrade_part(part))
            {
                candidate.*(entry->stage) = PxClamp(stage, 0, get_upgrade_stage_max(part));
                if (stage > 0 && part == "supercharger") candidate.turbo = 0;
                if (stage > 0 && part == "turbo") candidate.supercharger = 0;
            }
            return make_upgraded_spec(base_spec, candidate);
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
                const float friction = engine.engine_friction * omega;
                float gross          = engine_torque_curve(engine, rpm);
                if (engine.engine_torque_is_net)
                {
                    gross = (gross + friction) / (1.0f + get_boost_target(1.0f, rpm, &base_spec) * base_spec.boost_torque_mult);
                }
                const float net = gross * (1.0f + get_boost_target(1.0f, rpm, &engine) * engine.boost_torque_mult) - friction - engine_oil_loss(omega, engine);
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


    car_preset Simulation::make_upgraded_spec(const car_preset& base, const active_upgrades& ups)
    {
            car_preset p = base;
            if (ups.engine > 0 && base.engine_stage_max > 0)
            {
                float m = 1.0f + 0.05f * ups.engine;
                p.engine_peak_torque *= m;
                if (ups.engine >= 2)
                {
                    p.engine_redline_rpm += 250.0f * (ups.engine - 1);
                }
                if (ups.engine >= 3)
                {
                    p.engine_max_rpm += 300.0f;
                }
            }
            if (ups.suspension > 0)
            {
                float s = 1.0f + 0.08f * ups.suspension;
                p.front_spring_freq *= s;
                p.rear_spring_freq *= s;
                p.front_arb_stiffness *= s;
                p.rear_arb_stiffness *= s;
            }
            if (ups.tires > 0)
            {
                // N1..N3, S1..S3, R1..R5, dirt, snow: choices, not a monotonically better ladder.
                static const float grip[] = {0, 0.78f, 0.86f, 0.94f, 1.00f, 1.08f, 1.16f, 1.20f, 1.28f, 1.36f, 1.44f, 1.52f, 0.88f, 0.72f};
                static const float heat[] = {0, 35, 40, 45, 55, 65, 75, 75, 80, 85, 90, 95, 40, 15};
                const int compound = PxClamp(ups.tires, 1, 13);
                p.tire_friction = grip[compound];
                p.tire_optimal_temp = heat[compound];
                p.tire_temp_range = compound >= 7 && compound <= 11 ? 30.0f : 55.0f;
                p.tire_wear_rate = PxMax(base.tire_wear_rate, 0.000001f) *
                    (compound >= 7 && compound <= 11 ? 0.8f + 0.5f * (compound - 7) : 0.5f + 0.1f * compound);
                p.tire_vertical_stiffness *= compound >= 7 && compound <= 11 ? 1.15f : (compound >= 12 ? 0.85f : 1.0f);
                p.tire_hydroplaning_speed = compound >= 7 && compound <= 11 ? 18.0f : (compound >= 12 ? 32.0f : 28.0f);
            }
            if (ups.brakes > 0 && base.brakes_stage_max > 0)
            {
                p.brake_force *= (1.0f + 0.08f * ups.brakes);
                p.brake_cooling_airflow *= (1.0f + 0.10f * ups.brakes);
                p.abs_load_sensitivity *= (1.0f + 0.1f * ups.brakes);
            }
            if (ups.aero > 0 && base.aero_stage_max > 0)
            {
                float d = 0.10f * ups.aero;
                p.lift_coeff_front -= d;
                p.lift_coeff_rear -= d * 1.2f;
            }
            if (ups.weight > 0 && base.weight_stage_max > 0)
            {
                float wm = 1.0f - 0.015f * ups.weight;
                p.mass *= wm;
            }
            if (ups.exhaust > 0 && base.exhaust_stage_max > 0)
            {
                // each stage frees flow and strips muffling, the last stage is close to a straight pipe
                p.engine_peak_torque *= 1.0f + 0.02f * ups.exhaust;
                float openness = static_cast<float>(ups.exhaust) / static_cast<float>(PxMax(base.exhaust_stage_max, 1));
                p.exhaust_muffler_level = base.exhaust_muffler_level * (1.0f - 0.9f * openness);
            }
            if (ups.intake > 0 && base.intake_stage_max > 0)
            {
                p.engine_peak_torque *= 1.0f + 0.015f * ups.intake;
            }
            if (ups.turbo > 0 && base.turbo_stage_max > 0)
            {
                // a kit on a naturally aspirated car starts from a mild street setup
                if (!base.turbo_enabled || base.boost_max_pressure <= 0.0f)
                {
                    p.turbo_enabled = true;
                    p.boost_max_pressure = 0.6f;
                    p.boost_spool_rate = 3.0f;
                    p.boost_wastegate_rpm = PxMax(base.engine_redline_rpm - 800.0f, base.engine_idle_rpm + 1000.0f);
                    p.boost_torque_mult = 0.25f;
                    p.boost_min_rpm = base.engine_idle_rpm + 1500.0f;
                }
                p.forced_induction = 0;
                float bm = 1.0f + 0.15f * ups.turbo;
                p.boost_max_pressure *= bm;
                p.boost_spool_rate *= 1.0f + 0.10f * ups.turbo;
            }

            if (ups.supercharger > 0)
            {
                p.turbo_enabled = true;
                p.forced_induction = 1; // belt-driven positive displacement, immediate low-rpm boost
                p.boost_max_pressure = 0.55f;
                p.boost_min_rpm = p.engine_idle_rpm;
                p.boost_wastegate_rpm = p.engine_max_rpm;
                p.boost_spool_rate = 20.0f;
                p.boost_torque_mult = 0.7f;
            }

            // engine internals
            if (ups.ecu > 0)
            {
                p.engine_peak_torque *= 1.03f;
                p.engine_redline_rpm += 200.0f;
                p.engine_max_rpm += 200.0f;
            }
            if (ups.port_polish > 0)
            {
                p.engine_peak_torque *= 1.025f;
            }
            if (ups.engine_balance > 0)
            {
                p.engine_inertia *= 0.9f;
                p.engine_friction *= 0.92f;
                p.engine_redline_rpm += 150.0f;
                p.engine_max_rpm += 150.0f;
            }
            if (ups.displacement > 0)
            {
                p.engine_peak_torque *= 1.06f;
                p.engine_displacement_l *= 1.06f;
                p.engine_stroke_mm *= 1.06f;
            }
            if (ups.exhaust_manifold > 0)
            {
                p.engine_peak_torque *= 1.02f;
            }
            // a cooler charge only matters when something is compressing it
            if (ups.intercooler > 0 && p.turbo_enabled && p.boost_max_pressure > 0.0f)
            {
                p.boost_torque_mult *= 1.0f + 0.06f * ups.intercooler;
                if (ups.intercooler >= 2)
                {
                    p.boost_max_pressure *= 1.05f;
                }
            }

            // drivetrain
            if (ups.clutch > 0)
            {
                p.clutch_max_torque *= 1.0f + 0.35f * ups.clutch;
                p.clutch_engagement_rate *= 1.0f + 0.20f * ups.clutch;
                p.driveline_inertia *= 1.0f - 0.05f * ups.clutch;
            }
            if (ups.flywheel > 0)
            {
                p.engine_inertia *= 1.0f - 0.12f * ups.flywheel;
            }
            if (ups.driveshaft > 0)
            {
                p.driveline_inertia *= 0.85f;
                p.driveshaft_mass *= 0.5f;
                p.driveshaft_stiffness *= 1.4f;
            }
            if (ups.transmission > 0 && base.gear_count > 3)
            {
                // close ratios pull every forward gear toward the top one, the third stage also frees the final drive
                static const float closeness[] = { 1.0f, 0.88f, 0.78f, 0.78f };
                const int stage   = PxMin(ups.transmission, 3);
                const int top     = base.gear_count - 1;
                const float top_r = fabsf(base.gear_ratios[top]);
                for (int g = 2; g < base.gear_count && top_r > 0.01f; g++)
                {
                    const float r = base.gear_ratios[g];
                    if (fabsf(r) > 0.01f)
                    {
                        p.gear_ratios[g] = (r < 0.0f ? -1.0f : 1.0f) * top_r * powf(fabsf(r) / top_r, closeness[stage]);
                    }
                }
                if (stage >= 3)
                {
                    p.final_drive = base.final_drive * PxClamp(ups.final_drive_scale, 0.8f, 1.25f);
                }
                if (stage >= 3)
                {
                    for (size_t i = 0; i < std::size(tuning_settings); ++i)
                    {
                        const int gear = tuning_settings[i].gear;
                        if (gear >= 2 && gear < p.gear_count && (ups.tuning_mask & (1ull << i)))
                            p.gear_ratios[gear] = ups.tuning_values[i];
                    }
                }
                p.shift_time *= 1.0f - 0.1f * stage;

                // the automatic shifts on road speed, move each threshold so it still lands on the same rpm
                auto overall = [](const car_preset& c, int g) { return fabsf(c.gear_ratios[g]) * c.final_drive; };
                for (int g = 2; g < base.gear_count; g++)
                {
                    const float up_new = overall(p, g);
                    if (up_new > 0.01f)
                    {
                        const float k = overall(base, g) / up_new;
                        p.upshift_speed_base[g]  *= k;
                        p.upshift_speed_sport[g] *= k;
                    }
                    const int below      = g > 2 ? g - 1 : g;
                    const float down_new = overall(p, below);
                    if (down_new > 0.01f)
                    {
                        p.downshift_speeds[g] *= overall(base, below) / down_new;
                    }
                }
            }
            if (ups.lsd > 0)
            {
                // one way locks on power only, one and a half way locks half as hard off power, two way locks both ways
                static const float accel[]   = { 0.0f, 0.40f, 0.45f, 0.50f };
                static const float decel[]   = { 0.0f, 0.00f, 0.22f, 0.50f };
                static const float preload[] = { 0.0f, 60.0f, 90.0f, 120.0f };
                const int stage = PxMin(ups.lsd, 3);
                p.diff_type            = 2;
                p.lsd_lock_ratio_accel = accel[stage];
                p.lsd_lock_ratio_decel = decel[stage];
                p.lsd_preload          = PxMax(base.lsd_preload, preload[stage]);
            }
            for (size_t i = 0; i < std::size(tuning_settings); ++i)
            {
                const auto& entry = tuning_settings[i];
                const auto* part = find_upgrade_part(entry.part);
                if (!(ups.tuning_mask & (1ull << i)) || !part || ups.*(part->stage) < entry.stage) continue;
                if (entry.field) p.*(entry.field) = PxClamp(ups.tuning_values[i], entry.minimum, entry.maximum);
            }
            if (ups.yaw_control > 0)
            {
                p.yaw_control_enabled = true;
            }

            // chassis
            if (ups.brake_controller > 0 && ups.brake_bias_front > 0.0f)
            {
                p.brake_bias_front = PxClamp(ups.brake_bias_front, 0.4f, 0.8f);
            }
            if (ups.rigidity > 0)
            {
                p.bushing_stiffness_radial *= 1.5f;
                p.bushing_stiffness_axial  *= 1.5f;
                p.bushing_max_deflection   *= 0.7f;
                p.front_arb_stiffness      *= 1.05f;
                p.rear_arb_stiffness       *= 1.05f;
            }

            p.mass = PxMax(p.mass, 200.0f);
            p.engine_peak_torque = PxMax(p.engine_peak_torque, 0.0f);
            p.engine_redline_rpm = PxMax(p.engine_redline_rpm, p.engine_idle_rpm + 100.0f);
            p.tire_friction = PxMax(p.tire_friction, 0.1f);

            return p;
    }


    void Simulation::clamp_upgrade_stage(int& stage, int max_stage)
    {
            if (stage > max_stage)
            {
                stage = max_stage;
            }
            if (stage < 0)
            {
                stage = 0;
            }
    }


    bool Simulation::reapply_upgrades()
    {
            car_preset previous_spec = spec;
            config previous_config = cfg;
            const bool previous_lsd_kit = lsd_kit_fitted;
            for (const upgrade_part& part : upgrade_parts)
            {
                clamp_upgrade_stage(upgrades.*(part.stage), get_upgrade_stage_max(part.name));
            }

            bool save_abs = spec.abs_enabled;
            bool save_tc = spec.tc_enabled;
            bool save_drs = spec.drs_enabled;
            int save_diff = spec.diff_type;
            assist_settings save_assists = spec.assists;

            float save_abs_th = spec.abs_slip_threshold;
            float save_abs_release = spec.abs_release_rate;
            float save_abs_pulse = spec.abs_pulse_frequency;

            float save_tc_th = spec.tc_slip_threshold;
            float save_tc_pwr = spec.tc_power_reduction;
            float save_tc_rate = spec.tc_response_rate;

            car_preset eff = make_upgraded_spec(base_spec, upgrades);
            apply_car_spec(eff, false);

            spec.abs_enabled = save_abs;
            spec.tc_enabled = save_tc;
            spec.drs_enabled = save_drs;
            // a fitted limited slip owns the differential, taking it out returns the car's own
            if (upgrades.lsd > 0)
            {
                spec.diff_type = eff.diff_type;
            }
            else
            {
                spec.diff_type = lsd_kit_fitted ? base_spec.diff_type : save_diff;
            }
            lsd_kit_fitted = upgrades.lsd > 0;
            spec.assists = save_assists;

            spec.abs_slip_threshold = save_abs_th;
            spec.abs_release_rate = save_abs_release;
            spec.abs_pulse_frequency = save_abs_pulse;

            spec.tc_slip_threshold = save_tc_th;
            spec.tc_power_reduction = save_tc_pwr;
            spec.tc_response_rate = save_tc_rate;

            if (body && !rebuild_vehicle_geometry())
            {
                spec = previous_spec;
                cfg = previous_config;
                compute_constants();
                update_fallback_chassis();
                update_mass_properties();
                lsd_kit_fitted = previous_lsd_kit;
                SP_LOG_ERROR("failed to rebuild vehicle upgrades");
                return false;
            }
            return true;
    }


    void Simulation::reset_upgrades()
    {
            upgrades = active_upgrades{};
            reapply_upgrades();
    }


    void Simulation::set_throttle(float v)
    { input_target.throttle  = PxClamp(v, 0.0f, 1.0f); }


    void Simulation::set_brake(float v)
    { input_target.brake     = PxClamp(v, 0.0f, 1.0f); }


    void Simulation::set_steering(float v)
    { input_target.steering  = PxClamp(v, -1.0f, 1.0f); }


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

        // Tire damping alone needs some slip to oppose gravity on a slope.
        // Hold a slow, supported empty car in place while its suspension settles.
        // Vertical travel, pitch and roll remain free, including during a spawn drop.
        // A driven car stopped on its brakes is held the same way. The front axle on the service brake and the
        // rear on service plus handbrake otherwise wind their static tire springs up against each other and
        // rock the car back and forth without ever settling.
        const bool brakes_held = (input.handbrake > 0.5f || input.brake > 0.5f) && !is_brake_reverse_throttle()
            && (input.throttle <= spec.input_deadzone || is_in_neutral());
        const float speed_squared = body->getLinearVelocity().magnitudeSquared();
        bool hold = (parked && speed_squared < 1.0f) || (brakes_held && speed_squared < 0.35f * 0.35f);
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

            if (parked)
            {
                // a parked car keeps its pedals released and the handbrake on, the wheel can still be turned from outside
                const float max_change = spec.steering_rate * dt;
                const float diff       = input_target.steering - input.steering;
                const float steering   = (fabsf(diff) <= max_change) ? input_target.steering : input.steering + ((diff > 0) ? max_change : -max_change);
                input = {};
                input.handbrake = 1.0f;
                input.steering  = steering;
                return;
            }

            update_steering(dt);

            // pedals smooth application but release immediately
            input.throttle = (input_target.throttle < input.throttle) ? input_target.throttle
                : lerp(input.throttle, input_target.throttle, exp_decay(spec.throttle_smoothing, dt));
            input.brake = (input_target.brake < input.brake) ? input_target.brake
                : lerp(input.brake, input_target.brake, exp_decay(spec.brake_smoothing, dt));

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
        dyno.run_final_drive = spec.final_drive;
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
        // Keep the fixture integration independent of the scene/render timestep.
        const int steps = PxMax(1, static_cast<int>(ceilf(dt / 0.0005f)));
        const float h = dt / steps;
        for (int step = 0; step < steps && dyno.running; ++step)
        {
            dyno.time += h;
            const float progress = PxClamp((dyno.time - 2.0f) / dyno.sweep_seconds, 0.0f, 1.0f);
            const float target = dyno.start_rpm + (dyno.sweep ? progress : 0) * (dyno.end_rpm - dyno.start_rpm);
            const float omega = target * PxTwoPi / (60 * spec.gear_ratios[dyno.gear] * spec.final_drive);
            input = {}; input.throttle = dyno.throttle;
            assisted_actuators = {}; assisted_actuators.engine_torque_scale = 1;
            for (int i = 0; i < wheel_count; ++i)
            {
                auto& w = wheels[i];
                w.angular_velocity = is_driven(i) ? omega : 0;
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
            update_vehicle_condition(h);
            update_boost(input.throttle, engine_rpm, h);
            integrate_powertrain(h);
            engine_rotation = fmodf(engine_rotation + engine_rpm * PxTwoPi / 60 * h, PxTwoPi);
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

    void Simulation::tick(float dt)
    {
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
            update_input(dt);
            PxScene* scene = body->getScene();
            if (!scene)
            {
                return;
            }

            bool steering_adjusting = fabsf(input_target.steering - input.steering) > 0.001f;
            // In automatic mode the brake pedal drives in reverse, and past the
            // reverse request threshold it shifts there after a stop. Below that
            // a held brake only holds the car, so it may sleep on the pedal.
            bool brake_drives = input.brake > spec.input_deadzone && (is_brake_reverse_throttle() || (!manual_shifting && input.brake > 0.8f));
            bool motion_requested = input.throttle > spec.input_deadzone || brake_drives || steering_adjusting || starter_requested;
            update_vehicle_condition(dt);
            if (vehicle_sleeping)
            {
                // Tire actors use queries, not rigid collision contacts. PhysX
                // cannot automatically wake them when a queried support moves.
                // Static support cannot move, so it is re-probed every 4th step;
                // between probes the contact actors may be stale and are not read.
                const bool probe = !sleep_support_static || ++sleep_probe_step >= 4;
                bool externally_awake = !body->isSleeping();
                if (probe)
                {
                    sleep_probe_step = 0;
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
                // Collisions and moving supports must be able to wake a parked car.
                if (motion_requested || externally_awake)
                {
                    wake_vehicle_assembly();
                }
                else
                {
                    const float shares[3] = { 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f };
                    for (int i = 0; i < wheel_count; i++)
                    {
                        integrate_tire_thermal(wheels[i].thermal, spec, shares, wheels[i].rotation, nullptr, 0.0f, wind_velocity.magnitude(), dt, environment_enabled ? ambient_temperature : NAN, environment_enabled ? road_temperature : NAN, environment_enabled && wheels[i].grounded ? 1.0f : 0.0f, PxClamp(wheels[i].water_depth / 0.0005f, 0.0f, 1.0f));
                        float retention = expf(-spec.brake_cooling_base * dt / PxMax(spec.brake_thermal_mass * spec.brake_specific_heat, 1.0f));
                        wheels[i].brake_temp = (environment_enabled ? ambient_temperature : spec.brake_ambient_temp) + (wheels[i].brake_temp - (environment_enabled ? ambient_temperature : spec.brake_ambient_temp)) * retention;
                    }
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

            // filtered acceleration feeds telemetry and validation only
            PxVec3 right = pose.q.rotate(PxVec3(1, 0, 0));
            PxVec3 accel_vec = (vel - prev_velocity) / PxMax(dt, 0.001f);
            float raw_accel = accel_vec.dot(fwd);
            float raw_lat_accel = accel_vec.dot(right);
            constexpr float acceleration_filter_rate = 20.0f;
            longitudinal_accel = lerp(longitudinal_accel, raw_accel, exp_decay(acceleration_filter_rate, dt));
            lateral_accel      = lerp(lateral_accel, raw_lat_accel, exp_decay(acceleration_filter_rate, dt));
            prev_velocity = vel;

            // brake cooling
            float airspeed = vel.magnitude();
            for (int i = 0; i < wheel_count; i++)
            {
                // same exact newton cooling as the sleeping path
                float ambient = environment_enabled ? ambient_temperature : spec.brake_ambient_temp;
                if (wheels[i].brake_temp > ambient)
                {
                    float h = spec.brake_cooling_base + airspeed * spec.brake_cooling_airflow;
                    float retention = expf(-h * dt / PxMax(spec.brake_thermal_mass * spec.brake_specific_heat, 1.0f));
                    wheels[i].brake_temp = ambient + (wheels[i].brake_temp - ambient) * retention;
                }
            }

            refresh_wheel_actor_state();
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
            engine_rotation = fmodf(engine_rotation + engine_rpm * PxPi * 2.0f / 60.0f * dt, PxPi * 2.0f);
            advance_visual_rotations(dt);
            if (!std::isfinite(engine_rotation))
            {
                engine_rotation = 0.0f;
            }

            apply_tire_forces(dt);
            apply_self_aligning_torque();

            apply_aero_and_resistance();
            // Keep the low-speed settling tolerance, but never park at a jump
            // apex, during body rotation/wheelspin, or on a moving support.
            bool driver_idle = !motion_requested;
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
            return spec.tire_model_type == static_cast<int>(tire_model::brush)
                ? evaluate_brush_trail(w.contact_patch_length * 0.5f, w.tire_saturation)
                : evaluate_pneumatic_trail(spec, w.slip_angle, w.tire_load, w.condition_stiffness);
    }


    float Simulation::get_wheel_self_aligning_torque(int i)
    {
            if (!is_valid_wheel(i) || !wheels[i].grounded)
            {
                return 0.0f;
            }
            PxRigidDynamic* actor = multibody.corners[i].wheel_body;
            if (!actor)
            {
                return 0.0f;
            }
            PxVec3 axis = actor->getGlobalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f));
            PxVec3 forward = axis.cross(wheels[i].contact_normal).getNormalized();
            float speed = (actor->getLinearVelocity() - ground_point_velocity(wheels[i])).dot(forward);
            // The force centroid trails the direction of travel, including reverse.
            float direction = PxClamp(speed / 0.5f, -1.0f, 1.0f);
            // camber thrust acts at the patch centre, only the slip force has a trail
            return -(wheels[i].lateral_force - wheels[i].camber_force) * get_wheel_pneumatic_trail(i) * spec.self_align_gain * direction;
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
        if (!std::isfinite(pressure_bar))
            return;

        spec.tire_pressure = PxClamp(pressure_bar, 0.05f, 4.0f);
        for (auto& wheel : wheels)
            wheel.pressure_bar = hot_tire_pressure(spec, wheel.thermal.core, wheel.damage, ambient_pressure / 100000.0f);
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


    void Simulation::set_abs_enabled(bool enabled)
    { spec.abs_enabled = enabled; }


    bool Simulation::get_abs_enabled()
    { return spec.abs_enabled; }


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
    { spec.tc_enabled = enabled; }


    bool Simulation::get_tc_enabled()
    { return spec.tc_enabled; }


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
    { return get_engine_torque(engine_rpm) * (1.0f + boost_pressure * spec.boost_torque_mult); }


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


    void Simulation::reset_tire_wear()
    {
            for (int i = 0; i < wheel_count; i++)
            {
                wheels[i].wear = 0.0f;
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
                wheels[i].contact_surface = surface;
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
