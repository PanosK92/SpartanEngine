/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <algorithm>
#include <cmath>
#include "car_tire_deformation.h"

namespace car
{
    // The tread is split into rows across the width and patches along the arc. On soft ground every
    // patch finds its own balance between the squash of the tire and the sink of the soil.
    constexpr int tire_patch_columns = 25;
    constexpr int tire_strip_nodes = 64;
    constexpr float tire_contact_step = 0.001f; // s, the tire, hub and soil advance at 1000 Hz

    // Stress per metre of depth of a plate pushed through grains, relative to a flat plate pushed straight
    // down. Li, Zhang and Goldman, A Terradynamics of Legged Locomotion on Granular Media, Science 339,
    // 1408 (2013), equation S8 with the generic coefficients of table S2.
    // attack is the plate's tilt with its leading edge up, intrusion the direction it moves in, zero is
    // forward and pi / 2 straight down. lift points up, drag points against forward.
    struct granular_stress
    {
        float lift = 0.0f;
        float drag = 0.0f;
    };

    // the same law from the sine and cosine of twice the attack and of the intrusion
    inline granular_stress granular_response(float sin_b, float cos_b, float sin_g, float cos_g)
    {
        const float ss = sin_b * sin_g, sc = sin_b * cos_g, cs = cos_b * sin_g, cc = cos_b * cos_g;
        granular_stress result;
        result.lift = 0.206f + 0.169f * cos_b + 0.212f * (sc + cs) + 0.358f * sin_g + 0.055f * (cs - sc);
        result.drag = -0.124f * (cc - ss) + 0.253f * cos_g + 0.007f * (cc + ss) + 0.088f * sin_b;
        return result;
    }

    inline granular_stress granular_response(float attack, float intrusion)
    {
        return granular_response(std::sin(2.0f * attack), std::cos(2.0f * attack), std::sin(intrusion), std::cos(intrusion));
    }

    struct soil_sample
    {
        float depth  = 0.0f; // m, how far the ground here is already pressed in, negative on a berm
        float stress = 0.0f; // Pa per metre of depth under a flat plate pushed straight down
        float drag   = 1.0f; // scales the push against the tread
    };

    struct tire_patch_row
    {
        float load[tire_patch_columns] = {}; // N
        float sink[tire_patch_columns] = {}; // m below the untouched ground
        float pressed[tire_strip_nodes] = {}; // m, depth of the soil that yielded in this step, zero where it held
        float strip_start = 0.0f;            // m, first node ahead of the contact centre
        float strip_spacing = 0.0f;          // m between nodes
        float arc = 0.0f;                    // rad, half angle the patches cover
        float modulus = 0.0f;                // N/m per patch, kept between steps as the first guess
    };

    struct soft_contact
    {
        float force = 0.0f;       // N, what the squashed tire carries
        float deflection = 0.0f;  // m, deepest squash
        float sink = 0.0f;        // m, deepest sink under a loaded patch
        float drag = 0.0f;        // N at the tread, what it takes to keep rolling through the soil
        float soil_rate = 0.0f;   // N/m, tangent of the yielding soil under the loaded patches
    };

    inline float tire_patch_angle(int column, float arc)
    {
        return ((static_cast<float>(column) + 0.5f) / tire_patch_columns * 2.0f - 1.0f) * arc;
    }

    // What a row's patches keep for a whole body step, so the contact steps do no trigonometry.
    struct tire_patch_shape
    {
        float sine[tire_patch_columns];
        float cosine[tire_patch_columns];
        float lift[tire_patch_columns];
        float drag_ratio[tire_patch_columns];
        float direction;

        // forward_speed is the hub's, tread_speed the wheel spin times radius, sink_speed is positive downwards
        void prepare(float arc, float forward_speed, float tread_speed, float sink_speed)
        {
            direction = forward_speed < 0.0f ? -1.0f : 1.0f;
            for (int i = 0; i < tire_patch_columns; ++i)
            {
                const float angle = tire_patch_angle(i, arc);
                sine[i] = std::sin(angle);
                cosine[i] = std::cos(angle);

                // the tread moves with the hub and turns around it, at rest it only presses down
                const float along = (forward_speed - tread_speed * cosine[i]) * direction;
                const float down = std::max(sink_speed + tread_speed * sine[i], 0.0f);
                const float speed = std::sqrt(along * along + down * down);
                // grains only shear once the tread really slides, a creeping tire keeps pressing straight down
                const float sliding = std::min(speed / 0.5f, 1.0f);
                const float cos_g = speed > 1e-4f ? along / speed * sliding : 0.0f;
                const float sin_g = std::sqrt(std::max(1.0f - cos_g * cos_g, 0.0f));
                const granular_stress stress = granular_response(2.0f * sine[i] * cosine[i] * direction, 1.0f - 2.0f * sine[i] * sine[i], sin_g, cos_g);
                lift[i] = std::max(stress.lift, 0.15f);
                drag_ratio[i] = stress.drag / lift[i] * sliding;
            }
        }
    };

    // half angle of the tread below the untouched ground
    inline float tire_patch_arc(float radius, float overlap)
    {
        return std::clamp(std::acos(std::clamp(1.0f - overlap / std::max(radius, 0.05f), -1.0f, 1.0f)), 0.08f, 1.3f);
    }

    // One row of tread on soft ground. overlap is how far the round tire reaches below the untouched
    // ground. The soil is plastic, it yields until it can carry the patch and never comes back up, so the
    // samples are updated in place.
    inline soft_contact solve_soft_row(tire_patch_row& row, const tire_patch_shape& shape, soil_sample* soil, float radius, float rim_radius, float width, float overlap,
        float stiffness, float reference_stiffness, float share)
    {
        soft_contact result;
        std::fill(std::begin(row.load), std::end(row.load), 0.0f);
        for (int i = 0; i < tire_patch_columns; ++i) row.sink[i] = soil[i].depth;
        if (overlap <= 0.0f) return result;

        const float limit = tire_compression_limit(radius, rim_radius);
        const float area = radius * 2.0f * row.arc / tire_patch_columns * width;
        float reach[tire_patch_columns], capacity[tire_patch_columns], surface[tire_patch_columns];
        for (int i = 0; i < tire_patch_columns; ++i)
        {
            reach[i] = radius * shape.cosine[i] - (radius - overlap);
            surface[i] = std::min(soil[i].depth, 0.0f);
            capacity[i] = std::max(soil[i].stress, 1.0f) * shape.lift[i] * area;
        }

        const float rigid = std::max(stiffness * share, 1.0f);
        float modulus = row.modulus > 0.0f ? row.modulus : rigid / (tire_patch_columns * 0.5f);
        float squash[tire_patch_columns] = {};
        for (int iteration = 0; iteration < 4; ++iteration)
        {
            float sum = 0.0f, deepest = 0.0f;
            for (int i = 0; i < tire_patch_columns; ++i)
            {
                const float yielded = (modulus * reach[i] + capacity[i] * surface[i]) / (modulus + capacity[i]);
                row.sink[i] = std::max(soil[i].depth, yielded);
                squash[i] = std::max(reach[i] - row.sink[i], 0.0f);
                sum += squash[i];
                deepest = std::max(deepest, squash[i]);
            }
            if (sum <= 1e-7f)
            {
                deepest = 0.0f;
                result.deflection = 0.0f;
                break;
            }
            // the patches together must carry what the whole tire carries at this squash
            result.deflection = std::min(deepest, limit);
            result.force = tire_spring_force(result.deflection, stiffness, reference_stiffness, radius, rim_radius) * share;
            const float target = result.force / sum;
            const bool settled = std::fabs(target - modulus) < 0.01f * modulus;
            modulus = settled || iteration == 3 ? target : std::sqrt(modulus * target);
            if (settled) break;
        }
        row.modulus = modulus;
        if (result.deflection <= 0.0f)
        {
            result.force = 0.0f;
            return result;
        }

        for (int i = 0; i < tire_patch_columns; ++i)
        {
            if (squash[i] <= 0.0f)
            {
                row.sink[i] = soil[i].depth;
                continue;
            }
            row.load[i] = modulus * squash[i];
            // the rut only carries the tire from the middle forward, that load leans against the roll
            result.drag += row.load[i] * shape.sine[i] * shape.direction * soil[i].drag;
            result.sink = std::max(result.sink, row.sink[i]);
            if (row.sink[i] > soil[i].depth)
            {
                result.soil_rate += capacity[i];
                result.drag += shape.drag_ratio[i] * row.load[i] * shape.cosine[i] * soil[i].drag;
                soil[i].depth = row.sink[i];
            }
        }
        result.drag = std::max(result.drag, 0.0f);
        return result;
    }

    // The ground a row rolls over in one body step, sampled once and pressed by every contact step.
    struct soil_strip
    {
        soil_sample nodes[tire_strip_nodes];

        // covers the footprint and the way the hub travels in the step
        static void place(tire_patch_row& row, float radius, float travel)
        {
            const float reach = radius * std::sin(row.arc);
            row.strip_start = -reach + std::min(travel, 0.0f);
            row.strip_spacing = (2.0f * reach + std::fabs(travel)) / (tire_strip_nodes - 1);
        }

        void read(const tire_patch_row& row, const tire_patch_shape& shape, float radius, float shift, soil_sample* soil) const
        {
            const float scale = 1.0f / row.strip_spacing;
            for (int i = 0; i < tire_patch_columns; ++i)
            {
                const float x = (radius * shape.sine[i] + shift - row.strip_start) * scale;
                const int node = std::clamp(static_cast<int>(x), 0, tire_strip_nodes - 2);
                const float t = std::clamp(x - node, 0.0f, 1.0f);
                soil[i] = nodes[node];
                soil[i].depth += (nodes[node + 1].depth - nodes[node].depth) * t;
            }
        }

        // the ground between two loaded patches takes the depth between them
        void press(tire_patch_row& row, const tire_patch_shape& shape, float radius, float shift)
        {
            const float scale = 1.0f / row.strip_spacing;
            for (int i = 0; i + 1 < tire_patch_columns; ++i)
            {
                if (row.load[i] <= 0.0f && row.load[i + 1] <= 0.0f) continue;
                const float from = (radius * shape.sine[i] + shift - row.strip_start) * scale;
                const float to = (radius * shape.sine[i + 1] + shift - row.strip_start) * scale;
                const float inverse = 1.0f / std::max(to - from, 1e-4f);
                const int last = std::min(static_cast<int>(to), tire_strip_nodes - 1);
                for (int node = std::max(static_cast<int>(std::ceil(from)), 0); node <= last; ++node)
                {
                    const float t = (node - from) * inverse;
                    if (row.load[t < 0.5f ? i : i + 1] <= 0.0f) continue;
                    const float sink = row.sink[i] * (1.0f - t) + row.sink[i + 1] * t;
                    if (sink > nodes[node].depth) row.pressed[node] = nodes[node].depth = sink;
                }
            }
        }
    };

    // depth pressed at a point of the footprint, u forward and v along the axle from its centre
    inline float tire_pressed_depth(const tire_patch_row* rows, int row_count, float width, float u, float v)
    {
        const tire_patch_row& row = rows[std::clamp(static_cast<int>((v / std::max(width, 0.01f) + 0.5f) * row_count), 0, row_count - 1)];
        if (row.strip_spacing <= 0.0f) return 0.0f;
        const float x = (u - row.strip_start) / row.strip_spacing;
        if (x < 0.0f || x > tire_strip_nodes - 1) return 0.0f;
        const int node = std::min(static_cast<int>(x), tire_strip_nodes - 2);
        const float t = x - node;
        return row.pressed[node] * (1.0f - t) + row.pressed[node + 1] * t;
    }

    // The frame between the axles is a torsion spring. The angle is the front relative to the rear,
    // solved implicitly so a stiff monocoque stays stable at any step.
    struct chassis_torsion
    {
        float angle = 0.0f; // rad
        float rate  = 0.0f; // rad/s

        void advance(float front_moment, float rear_moment, float stiffness_nm_per_deg, float roll_inertia, float dt)
        {
            const float stiffness = stiffness_nm_per_deg * 57.29578f;
            // two halves of the body in series
            const float inertia = std::max(roll_inertia * 0.25f, 1.0f);
            const float damping = 2.0f * 0.08f * std::sqrt(stiffness * inertia);
            const float moment = 0.5f * (front_moment - rear_moment);
            rate = (inertia * rate + dt * (moment - stiffness * angle)) / (inertia + dt * damping + dt * dt * stiffness);
            angle += rate * dt;
            if (!std::isfinite(angle) || !std::isfinite(rate)) angle = rate = 0.0f;
        }
    };
}
