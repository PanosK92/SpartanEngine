/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "car_state.h"
#include <vector>

namespace car
{
    // One generalized coordinate, the crank angle. The pin, rod and piston
    // follow the closed slider-crank geometry without iterative joint solves.
    struct engine_dynamics
    {
        struct cylinder
        {
            PxVec3 direction, side, offset;
            float firing_phase = 0;
            int bank = 0;
        };

        struct crank_pose
        {
            PxVec3 pin, piston;
            float phase;
        };

        struct crank_step
        {
            float gas_torque = 0, inertia_torque = 0, friction_torque = 0, inertia = 0;
            float ring_friction = 0, skirt_friction = 0, mean_friction = 0;
            float pressure_pa = 0, side_load_n = 0;
        };

        struct block_load
        {
            PxVec3 force = PxVec3(0);
            PxVec3 moment = PxVec3(0);
            float spin_change = 0, mean_spin = 0;
        };

        PxVec3 axis = PxVec3(1, 0, 0), up = PxVec3(0, 1, 0), across = PxVec3(0, 0, 1);
        int count = 0, banks = 1;
        float bore = 0, stroke = 0, rod_length = 0, pitch = 0, bank_angle = 0;
        float piston_mass = 0, rod_mass = 0, counterweight_mass = 0;
        cylinder cylinders[max_engine_cylinders] = {};

        void configure_geometry(const car_preset& spec)
        {
            axis = PxVec3(spec.engine_crank_axis_x, spec.engine_crank_axis_y, spec.engine_crank_axis_z);
            if (axis.normalize() < 1e-4f) axis = PxVec3(1, 0, 0);
            up = PxVec3(0, 1, 0) - axis * axis.y;
            if (up.normalize() < 1e-4f) up = PxVec3(0, 0, 1);
            across = axis.cross(up).getNormalized();
            count = PxClamp(spec.engine_sound_cylinders, 1, max_engine_cylinders);
            banks = PxClamp(spec.engine_sound_banks, 1, 2);
            bank_angle = (spec.engine_bank_angle_deg > 0 ? spec.engine_bank_angle_deg :
                (count == 12 ? 60.0f : 90.0f)) * (PxPi / 180.0f);
            bore = 0.001f * spec.engine_bore_mm;
            stroke = 0.001f * spec.engine_stroke_mm;
            pitch = 1.22f * bore;
            rod_length = spec.engine_rod_length_mm > 0 ? 0.001f * spec.engine_rod_length_mm : 1.7f * stroke;
            rod_length = PxMax(rod_length, 0.51f * stroke);
            // Estimated piston with rings and wrist pin, and a steel rod.
            // Scale section by bore area and length by bore or rod length.
            const float section = PxSqr(bore / 0.086f);
            mass_scale = spec.engine_reciprocating_mass_scale > 0 ? spec.engine_reciprocating_mass_scale : 1;
            piston_mass = mass_scale * (spec.engine_piston_mass > 0 ? spec.engine_piston_mass : 0.42f * section * bore / 0.086f);
            rod_mass = mass_scale * (spec.engine_rod_mass > 0 ? spec.engine_rod_mass : 0.55f * section * rod_length / 0.146f);
            // Balance the entire rotating rod share and half the reciprocating
            // primary. The opposing weight sits at 66% of the crank radius.
            counterweight_mass = (rod_mass * (1 - rod_center) + 0.5f * (piston_mass + rod_mass * rod_center)) / weight_radius;
            const int rows = (count + banks - 1) / banks;
            int bank_rows[2] = {};
            float phase = 0;
            for (int i = 0; i < count; ++i)
            {
                auto& c = cylinders[i];
                c.bank = PxClamp(static_cast<int>(spec.engine_cylinder_bank[i]), 0, banks - 1);
                const float tilt = banks == 1 ? 0 : (c.bank - 0.5f) * bank_angle;
                c.direction = up * cosf(tilt) + across * sinf(tilt);
                c.side = axis.cross(c.direction);
                const float stagger = banks == 1 ? 0 : (c.bank - 0.5f) * 0.32f * bore;
                c.offset = axis * ((bank_rows[c.bank]++ - 0.5f * (rows - 1)) * pitch + stagger);
                const int firing = PxClamp(static_cast<int>(spec.engine_firing_order[i]), 0, count - 1);
                cylinders[firing].firing_phase = phase;
                phase += spec.engine_firing_intervals_deg[i] > 0 ?
                    spec.engine_firing_intervals_deg[i] * (PxPi / 180.0f) : cycle / count;
            }
        }

        crank_pose position(int index, float angle) const
        {
            const auto& c = cylinders[index];
            const float phase = angle - c.firing_phase;
            const float x = 0.5f * stroke * cosf(phase), y = 0.5f * stroke * sinf(phase);
            return {c.offset + c.direction * x + c.side * y,
                    c.offset + c.direction * (x + sqrtf(rod_length * rod_length - y * y)), phase};
        }

        void configure(const car_preset& spec)
        {
            configure_geometry(spec);
            reference_inertia = PxMax(spec.engine_inertia, 0.01f);
            idle_speed = PxMax(spec.engine_idle_rpm * (PxTwoPi / 60), 1.0f);
            table.resize(divisions + 1);
            const float radius = 0.5f * stroke;
            const float area = 0.25f * PxPi * bore * bore;
            const float compression = spec.engine_compression_ratio;
            const float rod_inertia = rod_mass * rod_length * rod_length * 0.11f;
            double means[terms] = {};
            double moving_inertia = 0;
            for (int i = 0; i < divisions; ++i)
            {
                auto& p = table[i];
                const float angle = i * radians;
                const float x = radius * cosf(angle), y = radius * sinf(angle);
                const float d = sqrtf(rod_length * rod_length - y * y);
                const float slope = y / d;
                // Derivatives with respect to crank radians, positive outward.
                const float dx = -y - x * slope;
                const float ddx = -x - (x * x - y * y + PxSqr(x * slope)) / d;
                const float rod_dx = rod_center * dx - (1 - rod_center) * y;
                const float rod_dy = (1 - rod_center) * x;
                const float rod_rate = -x / d;
                const float rod_accel = slope * (1 - PxSqr(rod_rate));
                p.inertia = piston_mass * dx * dx + rod_mass * (rod_dx * rod_dx + rod_dy * rod_dy)
                          + rod_inertia * rod_rate * rod_rate + counterweight_mass * PxSqr(weight_radius * radius);
                // Angular momentum about the crank is different from the
                // equivalent inertia seen by the clutch. The piston slides
                // through the axis. Only rod and counterweight carry spin.
                p.spin = rod_mass * ((x + rod_center * d) * rod_dy - (1 - rod_center) * y * rod_dx)
                       + rod_inertia * rod_rate + counterweight_mass * PxSqr(weight_radius * radius);
                moving_inertia += p.inertia;
                p.axial = piston_mass * dx + rod_mass * rod_dx + counterweight_mass * weight_radius * y;
                p.transverse = rod_mass * rod_dy - counterweight_mass * weight_radius * x;

                // Gauge pressure. Reversible polytropic compression around
                // firing TDC, then a finite burn and expansion to exhaust BDC.
                const float sweep = PxClamp((radius - x + rod_length - d) / stroke, 0.0f, 1.0f);
                const float volume = 1 + (compression - 1) * sweep;
                const float expansion = powf(volume, -1.32f);
                p.motored = i <= divisions / 4 || i >= 3 * divisions / 4 ?
                    101325.0f * PxMax(powf(compression, 1.32f) * expansion - 1, 0.0f) : 0;
                const float burn = 1 - expf(-PxSqr(angle / 0.23f));
                p.fired = i < divisions / 4 ? expansion * burn * (1 - sweep * sweep) : 0;

                // Taking moments of the rod about the crankpin gives the
                // guide reaction N = slope * pressure * area + K * omega^2.
                const float rod_ddx = rod_center * ddx - (1 - rod_center) * x;
                const float rod_ddy = -(1 - rod_center) * y;
                p.side_pressure = slope * area;
                p.side_speed = slope * piston_mass * ddx + rod_center * rod_mass * (rod_ddy + slope * rod_ddx)
                             + rod_inertia * rod_accel / d;
                auto& v = p.work;
                v[gas] = -p.fired * area * dx;
                v[air] = -p.motored * area * dx;
                // Ring pack tension plus pressure behind the top ring.
                const float travel = fabsf(dx);
                const float ring_area = PxPi * bore * 0.0015f;
                v[tension] = travel * 20.0f * bore / 0.086f;
                v[ring_gas] = travel * 0.045f * ring_area * p.fired;
                v[ring_air] = travel * 0.045f * ring_area * p.motored;
                // Smooth mixed lubrication estimate, quadratic in side load
                // (friction coefficient 0.04 at 3.5 kN). Expand N^2 so its
                // full-cycle integral is available at any rpm and filling.
                const float g = p.side_pressure * p.fired, a = p.side_pressure * p.motored, w = p.side_speed;
                const float k = travel * (0.04f / 3500.0f);
                v[gg] = k * g * g; v[aa] = k * a * a; v[ww] = k * w * w;
                v[ga] = 2 * k * g * a; v[gw] = 2 * k * g * w; v[aw] = 2 * k * a * w;
                for (int j = 0; j < terms; ++j) means[j] += v[j];
            }
            // The preset includes the moving assembly. Remove the stock
            // cycle mean before adding the actual instantaneous inertia.
            rotor = PxMax(reference_inertia - static_cast<float>(moving_inertia / divisions) * count / mass_scale, 0.001f);
            for (int j = 0; j < terms; ++j) mean[j] = static_cast<float>(means[j] / divisions);
            pressure_per_nm = 1.0f / (count * mean[gas]);

            // Store periodic primitives of the zero-mean components. A
            // subtraction integrates the entire swept arc even across TDC.
            table[divisions] = table[0];
            double work[terms] = {};
            for (int i = 0; i < divisions; ++i)
            {
                for (int j = 0; j < terms; ++j)
                {
                    const double value = 0.5 * (table[i].work[j] + table[i+1].work[j]) - means[j] / divisions;
                    table[i].work[j] = static_cast<float>(work[j]);
                    work[j] += radians * value;
                }
            }
            table[divisions] = table[0];
        }

        crank_step evaluate(float angle, float omega, float h, float gross_nm, float loss_nm, float charge,
            float external_nm, float full_load_nm, float full_charge) const
        {
            // Reserve half the measured full-load loss for valve train, bearings
            // and auxiliaries. Calibrate the rest against the stock assembly at
            // full load so unloading the cylinder actually reduces rubbing loss.
            const float fire = PxMax(full_load_nm, 0.0f) * pressure_per_nm;
            const float wall = ring(mean, fire, full_charge) + skirt(mean, fire, full_charge, omega * omega / mass_scale);
            const float scale = 0.5f * loss_nm / PxMax(count * wall, 1e-6f);
            // A piston can slow and reaccelerate the crank within a revolution.
            // Predict the endpoint, then evaluate the work over the same
            // trapezoidal angle the clutch solver will advance. Only the
            // corrected impulse is applied to the shaft.
            const auto predicted = integrate_arc(angle, omega, omega * h, gross_nm, loss_nm, charge, scale);
            const float torque = predicted.gas_torque + predicted.inertia_torque - predicted.friction_torque + external_nm;
            const float end = PxMax(0.0f, omega + h * torque / predicted.inertia);
            return integrate_arc(angle, omega, 0.5f * (omega + end) * h, gross_nm, loss_nm, charge, scale);
        }

    private:
        static float ring(const float* c, float fire, float filling)
        {
            return c[tension] + c[ring_gas] * fire + c[ring_air] * filling;
        }

        static float skirt(const float* c, float fire, float filling, float w)
        {
            return fire * (c[gg] * fire + c[ga] * filling + c[gw] * w)
                 + filling * (c[aa] * filling + c[aw] * w) + c[ww] * w * w;
        }

        crank_step integrate_arc(float angle, float omega, float arc, float gross_nm, float loss_nm, float charge, float scale) const
        {
            crank_step result;
            result.inertia = reference_inertia;
            if (table.empty() || !std::isfinite(angle) || !std::isfinite(arc) || arc < 0) return result;
            // Leakage at cranking speed. A stopped engine has no stored
            // pressure impulse that can start the crank without a starter.
            const float filling = charge * PxMin(PxSqr(omega / idle_speed), 1.0f);
            const float fire = PxMax(gross_nm, 0.0f) * pressure_per_nm;
            const float speed2 = omega * omega;
            const float sweep = PxMax(arc, 1e-4f);
            float initial = rotor, final = rotor;
            float delta[terms] = {};
            for (int i = 0; i < count; ++i)
            {
                const float phase = angle - cylinders[i].firing_phase;
                const interval before = sample(phase), after = sample(phase + sweep);
                initial += before.value(&node::inertia);
                final += after.value(&node::inertia);
                const float pressure = after.value(&node::fired) * fire + after.value(&node::motored) * filling;
                result.pressure_pa = PxMax(result.pressure_pa, pressure);
                result.side_load_n += fabsf(after.value(&node::side_pressure) * pressure + after.value(&node::side_speed) * speed2);
                for (int j = 0; j < terms; ++j)
                    delta[j] += after.work(j) - before.work(j);
            }

            // Split the change in 0.5 I omega^2 into the work of changing
            // inertia at the initial speed and accelerating the final inertia.
            result.inertia = final;
            result.inertia_torque = -0.5f * (final - initial) * speed2 / sweep;
            result.gas_torque = gross_nm + (delta[gas] * fire + delta[air] * filling) / sweep;

            const float mean_ring = count * ring(mean, fire, filling);
            const float mean_skirt = count * skirt(mean, fire, filling, speed2);
            result.ring_friction = scale * PxMax(mean_ring + ring(delta, fire, filling) / sweep, 0.0f);
            result.skirt_friction = scale * PxMax(mean_skirt + skirt(delta, fire, filling, speed2) / sweep, 0.0f);
            result.mean_friction = 0.5f * loss_nm + scale * (mean_ring + mean_skirt);
            result.friction_torque = 0.5f * loss_nm + result.ring_friction + result.skirt_friction;
            return result;
        }

    public:
        // Net block load at the crank centre in local coordinates. Gas
        // and guide forces are internal. Return axial momentum separately
        // so the powertrain can include gyroscopic precession.
        block_load reaction(float angle, float before, float after, float h) const
        {
            block_load result;
            const float sweep = 0.5f * (before + after) * h;
            if (table.empty() || h <= 0 || !std::isfinite(angle) || !std::isfinite(sweep)) return result;
            result.spin_change = rotor * (after - before);
            result.mean_spin = 0.5f * rotor * (after + before);
            for (int i = 0; i < count; ++i)
            {
                const auto& c = cylinders[i];
                const float phase = angle - c.firing_phase;
                const interval a = sample(phase), b = sample(phase + sweep);
                const PxVec3 impulse = c.direction * (before * a.value(&node::axial) - after * b.value(&node::axial))
                                     + c.side * (before * a.value(&node::transverse) - after * b.value(&node::transverse));
                result.force += impulse;
                result.moment += c.offset.cross(impulse);
                const float start_spin = before * a.value(&node::spin), end_spin = after * b.value(&node::spin);
                result.spin_change += end_spin - start_spin;
                result.mean_spin += 0.5f * (start_spin + end_spin);
            }
            result.force *= 1.0f / h;
            result.moment *= 1.0f / h;
            return result;
        }

    private:
        static constexpr float rod_center = 0.35f; // fraction from big end
        static constexpr float weight_radius = 0.66f;
        static constexpr float cycle = 2 * PxTwoPi;
        static constexpr int divisions = 720;
        static constexpr float radians = cycle / divisions;
        enum { gas, air, tension, ring_gas, ring_air, gg, aa, ww, ga, gw, aw, terms };
        struct node
        {
            float work[terms];
            float motored, fired, side_pressure, side_speed, axial, transverse, inertia, spin;
        };

        struct interval
        {
            const node* points;
            float t;
            float value(float node::*field) const
            {
                const float a = points[0].*field;
                return a + t * (points[1].*field - a);
            }
            float work(int j) const
            {
                const float a = points[0].work[j];
                return a + t * (points[1].work[j] - a);
            }
        };

        interval sample(float angle) const
        {
            const float phase = angle - cycle * floorf(angle / cycle);
            const float index = PxClamp(std::isfinite(phase) ? phase / radians : 0.0f, 0.0f, static_cast<float>(divisions));
            const int i = PxMin(static_cast<int>(index), divisions - 1);
            return {table.data() + i, index - i};
        }

        std::vector<node> table;
        float mean[terms] = {};
        float reference_inertia = 0.01f, rotor = 0, idle_speed = 1, pressure_per_nm = 0, mass_scale = 1;
    };
}
