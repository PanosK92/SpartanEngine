/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "../math/vector3.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace spartan::car_camera
{
    inline float smooth_step(float low, float high, float value)
    {
        const float t = std::clamp((value - low) / (high - low), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    // Smooth random signal that never repeats, about 0.5 rms and within -2 to 2.
    // Most of its energy sits a little below one cycle per unit of time. A sum of
    // sines at fixed rates is heard and seen as a machine, turbulence is not.
    inline float smooth_noise(double time, uint32_t seed)
    {
        const double cell = std::floor(time);
        const float t = static_cast<float>(time - cell);
        const auto gradient = [seed](int64_t index)
        {
            uint32_t h = static_cast<uint32_t>(index) * 0x9e3779b1u ^ seed * 0x85ebca77u;
            h = (h ^ (h >> 15)) * 0x2c1b3c6du;
            h = (h ^ (h >> 12)) * 0x297a2d39u;
            h ^= h >> 15;
            return static_cast<float>(h) * (2.0f / 4294967295.0f) - 1.0f;
        };
        const int64_t index = static_cast<int64_t>(cell);
        const float a = gradient(index) * t;
        const float b = gradient(index + 1) * (t - 1.0f);
        const float blend = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
        return (a + (b - a) * blend) * 4.0f;
    }

    // A mass on a spring, solved exactly so a long frame can neither blow it up nor
    // change how it rings.
    struct Mode
    {
        float value = 0.0f;
        float velocity = 0.0f;

        float Step(float target, float frequency, float damping, float dt)
        {
            const float omega = 2.0f * math::pi * frequency;
            const float omega_damped = omega * sqrtf(1.0f - damping * damping);
            const float offset = value - target;
            const float decay = expf(-damping * omega * dt);
            const float c = cosf(omega_damped * dt);
            const float s = sinf(omega_damped * dt);
            value = target + decay * (offset * c + (velocity + damping * omega * offset) / omega_damped * s);
            velocity = decay * (velocity * c - (omega * omega * offset + damping * omega * velocity) / omega_damped * s);
            return value;
        }

        void Limit(float limit)
        {
            if (fabsf(value) > limit)
            {
                value = std::copysign(limit, value);
                velocity = value * velocity > 0.0f ? 0.0f : velocity;
            }
        }
    };

    // How an engine shakes the car around it. Rock is the slow uneven lope felt at
    // idle, buzz is the fine tremble that climbs with the revs. 1 is a 2 litre four.
    struct EngineCharacter
    {
        float rock = 1.0f;
        float buzz = 1.0f;
        float firing_order = 2.0f; // power strokes per crank turn
        bool transverse = false;   // the crank lies across the car, torque pitches it instead of rolling it

        static EngineCharacter From(int cylinders, int banks, float bank_angle, float displacement, float peak_torque, float redline, float firing_unevenness)
        {
            // what the crank and the overlapping power strokes fail to cancel
            const bool vee = banks > 1 && bank_angle < 170.0f;
            float imbalance = 1.0f;
            if (cylinders <= 3)       imbalance = 1.25f;
            else if (cylinders == 4)  imbalance = banks > 1 ? 0.85f : 1.0f;
            else if (cylinders == 5)  imbalance = 0.85f;
            else if (cylinders == 6)  imbalance = vee ? 0.6f : 0.4f;
            else if (cylinders == 8)  imbalance = 0.75f;
            else if (cylinders == 10) imbalance = 0.55f;
            else                      imbalance = 0.3f;

            const float size = sqrtf(std::max(displacement, 0.3f) / 2.0f);
            const float strength = powf(std::max(peak_torque, 40.0f) / 200.0f, 0.4f);
            // an engine built to rev sits on stiff mounts that let the fine shake through
            const float stiffness = 0.75f + 0.65f * smooth_step(5500.0f, 9000.0f, redline);

            EngineCharacter character;
            character.rock = std::clamp((imbalance + 0.4f * firing_unevenness) * size * strength, 0.2f, 2.2f);
            character.buzz = std::clamp((0.45f + 0.55f * imbalance) * strength * stiffness, 0.3f, 2.2f);
            character.firing_order = std::max(cylinders, 1) * 0.5f;
            return character;
        }
    };

    // What the car is doing this frame, in SI units.
    struct VibrationInput
    {
        math::Vector3 position = math::Vector3(0.0f);
        math::Vector3 velocity = math::Vector3(0.0f);
        math::Vector3 right = math::Vector3(1.0f, 0.0f, 0.0f);
        math::Vector3 up = math::Vector3(0.0f, 1.0f, 0.0f);
        math::Vector3 forward = math::Vector3(0.0f, 0.0f, 1.0f);
        float velocity_dt = 0.0f; // time the physics advanced, zero on frames it did not step

        EngineCharacter engine;
        bool running = false;
        bool cranking = false;
        bool limiter = false;
        int gear = 0;
        float rpm = 0.0f;
        float idle_rpm = 800.0f;
        float redline_rpm = 7000.0f;
        float torque = 0.0f; // share of the peak torque, negative on engine braking

        // front left, front right, rear left, rear right
        float compression[4] = {}; // metres
        bool grounded[4] = {};
        float roughness[4] = {};   // 0 a smooth road, 1 loose gravel
        bool abs = false;
    };

    // Turns the car's own motion into what a camera bolted to it, or a driver sitting
    // in it, would see. All results are in the car's frame: x right, y up, z forward,
    // metres and radians, positive x turns down, positive z tips to the left.
    // Movement does most of the work, rotation stays tiny because it makes people sick.
    struct CabinVibration
    {
        // the structure: engine, wheels and wind, for anything fixed to the car
        math::Vector3 body_offset = math::Vector3(0.0f);
        math::Vector3 body_angle = math::Vector3(0.0f);
        // the same from the driver's seat, which keeps most of the engine out
        math::Vector3 cabin_offset = math::Vector3(0.0f);
        math::Vector3 cabin_angle = math::Vector3(0.0f);
        // the driver's head on its neck, on top of the cabin
        math::Vector3 head_offset = math::Vector3(0.0f);
        math::Vector3 head_angle = math::Vector3(0.0f);

        void Update(const VibrationInput& input, float dt)
        {
            // a paused game holds the pose it stopped in
            if (!std::isfinite(dt) || dt <= 0.0f)
            {
                return;
            }

            const float speed = input.velocity.Length();
            const float jump = std::max(20.0f, speed * dt * 3.0f);
            if (!m_initialized || (input.position - m_position).LengthSquared() > jump * jump)
            {
                *this = {};
                m_initialized = true;
                m_velocity = input.velocity;
                m_gear = input.gear;
                m_running = input.running;
                m_pitch = asinf(std::clamp(input.forward.y, -1.0f, 1.0f));
                m_roll = asinf(std::clamp(input.right.y, -1.0f, 1.0f));
                std::copy(std::begin(input.compression), std::end(input.compression), std::begin(m_compression));
            }
            m_position = input.position;
            dt = std::min(dt, 0.1f);

            // Anything faster than the display can draw folds into a slow false wobble.
            m_frame_time += (dt - m_frame_time) * (1.0f - expf(-dt / 0.5f));
            const float frequency_limit = std::clamp(0.28f / m_frame_time, 7.0f, 21.0f);

            UpdateEngine(input, frequency_limit, dt);
            UpdateRoad(input, speed, frequency_limit, dt);
            UpdateHead(input, dt);

            // wind leans on the whole shell, slow and only just there
            const float pressure = std::min(speed * speed / (65.0f * 65.0f), 1.4f);
            m_wind_time += dt * (0.8f + 0.4f * pressure);
            const float wind_side = pressure * (0.6f * smooth_noise(m_wind_time * 1.7, 41) + 0.4f * smooth_noise(m_wind_time * 6.0, 42));
            const float wind_lift = pressure * (0.5f * smooth_noise(m_wind_time * 2.3, 43) + 0.5f * smooth_noise(m_wind_time * 7.0, 44));

            const math::Vector3 shell_offset = m_road_offset + math::Vector3(wind_side * 0.0012f, wind_lift * 0.0008f, 0.0f);
            const math::Vector3 shell_angle = m_road_angle + math::Vector3(wind_lift * 0.0004f, 0.0f, wind_side * 0.0008f);
            body_offset = shell_offset + m_engine_offset;
            body_angle = shell_angle + m_engine_angle;
            cabin_offset = shell_offset + m_cabin_engine_offset;
            cabin_angle = shell_angle + m_cabin_engine_angle;
        }

    private:
        void UpdateEngine(const VibrationInput& input, float frequency_limit, float dt)
        {
            const bool turning = input.running || input.cranking;
            const float level_target = input.running ? 1.0f : (input.cranking ? 1.6f : 0.0f);
            m_engine_level += (level_target - m_engine_level) * (1.0f - expf(-dt / (turning ? 0.05f : 0.18f)));

            const float turns_per_second = std::max(input.rpm, 0.0f) / 60.0f;
            m_crank_turns = std::fmod(m_crank_turns + turns_per_second * dt, 2.0); // one full cycle
            m_engine_time += dt;

            const float revs = std::clamp((input.rpm - input.idle_rpm) / std::max(input.redline_rpm - input.idle_rpm, 1.0f), 0.0f, 1.0f);
            const float load_target = std::clamp(fabsf(input.torque), 0.0f, 1.0f);
            m_load += (load_target - m_load) * (1.0f - expf(-dt / 0.06f));

            // The real orders of the crank, for as long as the display can show them.
            // Rubber mounts pass and even amplify the slow ones around their own 9 Hz,
            // which is why an engine rocks the car most at idle and smooths out above it.
            const auto order = [&](float multiple, float phase)
            {
                const float frequency = multiple * turns_per_second;
                const float ratio = frequency / 9.0f;
                const float mount = 1.0f / sqrtf((1.0f - ratio * ratio) * (1.0f - ratio * ratio) + 0.36f * ratio * ratio);
                const float visible = 1.0f - smooth_step(0.65f, 1.0f, frequency / frequency_limit);
                return sinf(static_cast<float>(2.0 * math::pi * multiple * m_crank_turns) + phase) * mount * visible;
            };
            // no two cycles burn alike, an idle wanders and stumbles
            const float uneven = 1.0f + 0.7f * smooth_noise(m_engine_time * 2.1, 11);
            const float rock = input.engine.rock * m_engine_level * uneven * (0.6f + 0.6f * m_load);
            const float half = order(0.5f, 0.0f);
            const float first = order(1.0f, 1.1f);
            const float firing = order(input.engine.firing_order, 2.3f);
            const float sway = rock * (0.60f * half + 0.30f * first);
            const float bounce = rock * (0.35f * half + 0.35f * first + 0.30f * firing);

            // Above that the hands and the seat only feel a tremble. It is strongest where
            // the dash and the shell answer the engine, and those two spots pass by as it revs.
            const float resonance = 1.0f + 0.55f * expf(-powf((revs - 0.38f) / 0.07f, 2.0f)) + 0.35f * expf(-powf((revs - 0.80f) / 0.06f, 2.0f));
            const float buzz = input.engine.buzz * m_engine_level * resonance * (0.10f + 0.90f * powf(revs, 1.2f)) * (0.40f + 0.60f * m_load);
            m_buzz_time += dt * frequency_limit * (0.65f + 0.35f * revs);
            const float buzz_x = buzz * smooth_noise(m_buzz_time, 21);
            const float buzz_y = buzz * smooth_noise(m_buzz_time * 1.07, 22);
            const float buzz_z = buzz * smooth_noise(m_buzz_time * 0.93, 23);

            // the block leans on its mounts against the torque it makes, and swings back when it stops
            const float torque_target = std::clamp(input.torque, -0.4f, 1.2f) * input.engine.rock * m_engine_level;
            if (input.running && !m_running)
            {
                m_block.velocity += 9.0f * input.engine.rock; // it catches and jumps
            }
            m_running = input.running;
            m_block.Step(torque_target, 5.0f, 0.24f, dt);
            m_block.Limit(2.5f);

            // a gear going in shoves the car once, a hard shift more than a gentle one
            if (input.gear != m_gear)
            {
                m_shove.velocity += 0.035f + 0.075f * m_load;
                m_gear = input.gear;
            }
            // the limiter cuts and returns the spark, the car stutters against it
            m_limiter_level += ((input.limiter ? 1.0f : 0.0f) - m_limiter_level) * (1.0f - expf(-dt / (input.limiter ? 0.02f : 0.12f)));
            m_limiter_phase = std::fmod(m_limiter_phase + dt * std::min(11.0f, frequency_limit * 0.7f), 1.0f);
            const float stutter = m_limiter_level * input.engine.buzz * sinf(2.0f * math::pi * m_limiter_phase);
            m_shove.Step(0.0f, 6.5f, 0.30f, dt);
            m_shove.Limit(0.006f);

            // how much of each motion arrives, 1 is a camera bolted to the shell
            const auto feel = [&](float slow, float fine, math::Vector3& offset, math::Vector3& angle)
            {
                const float rocking = sway * slow;
                const float trembling = stutter * fine;
                const float x = buzz_x * fine;
                const float y = buzz_y * fine;
                offset = math::Vector3(
                    rocking * 0.0014f + x * 0.0018f,
                    bounce * slow * 0.0013f + y * 0.0022f + trembling * 0.0009f,
                    buzz_z * fine * 0.0011f + trembling * 0.0020f - m_shove.value * slow) * 1.35f;
                angle = math::Vector3(y * 0.0004f + trembling * 0.0004f, x * 0.00025f, x * 0.0003f);
                (input.engine.transverse ? angle.x : angle.z) += m_block.value * slow * 0.0022f + rocking * 0.0008f;
            };
            feel(1.0f, 1.0f, m_engine_offset, m_engine_angle);
            // The seat and the driver's body soak up most of it, the fast tremble far more than
            // the slow rock. What is left at the eyes is well under a millimetre most of the time.
            feel(0.22f, 0.14f, m_cabin_engine_offset, m_cabin_engine_angle);
        }

        void UpdateRoad(const VibrationInput& input, float speed, float frequency_limit, float dt)
        {
            // Speed each wheel is being pushed up into the car. Physics may step several times
            // or not at all in a frame, only a frame that stepped has news.
            const bool stepped = std::isfinite(input.velocity_dt) && input.velocity_dt > 1e-5f;
            float texture = 0.0f;
            for (int i = 0; i < 4; i++)
            {
                if (stepped)
                {
                    m_wheel_speed[i] = std::clamp((input.compression[i] - m_compression[i]) / input.velocity_dt, -2.5f, 2.5f);
                    m_compression[i] = input.compression[i];
                }
                texture += input.grounded[i] ? input.roughness[i] * 0.25f : 0.0f;
            }
            const float* wheel = m_wheel_speed;
            const float heave = (wheel[0] + wheel[1] + wheel[2] + wheel[3]) * 0.25f;
            const float pitch = (wheel[2] + wheel[3] - wheel[0] - wheel[1]) * 0.25f;
            const float roll = (wheel[0] + wheel[2] - wheel[1] - wheel[3]) * 0.25f;

            // the axles hop on their tires near 12 Hz, and the shell rings along after a hit
            const float hop = std::min(12.0f, frequency_limit * 0.75f);
            m_road_heave.Step(heave * 0.0045f, hop, 0.20f, dt);
            m_road_pitch.Step(pitch * 0.0030f, hop * 0.85f, 0.22f, dt);
            m_road_roll.Step(roll * 0.0038f, hop * 0.70f, 0.22f, dt);
            m_road_heave.Limit(0.012f);
            m_road_pitch.Limit(0.007f);
            m_road_roll.Limit(0.008f);

            // the grain of the surface, too fine for the wheels to follow
            m_texture += (texture * smooth_step(1.0f, 24.0f, speed) - m_texture) * (1.0f - expf(-dt / 0.08f));
            m_abs_level += ((input.abs ? 1.0f : 0.0f) - m_abs_level) * (1.0f - expf(-dt / 0.04f));
            const float grain = m_texture + 0.25f * m_abs_level;
            m_road_time += dt * std::min(frequency_limit, 9.0f + speed * 0.25f);
            const float grain_x = grain * smooth_noise(m_road_time * 0.80, 31);
            const float grain_y = grain * smooth_noise(m_road_time, 32);
            const float grain_z = grain * smooth_noise(m_road_time * 0.70, 33);

            m_road_offset = math::Vector3(grain_x * 0.0022f + m_road_roll.value * 0.25f, grain_y * 0.0040f + m_road_heave.value, grain_z * 0.0012f);
            m_road_angle = math::Vector3(m_road_pitch.value + grain_y * 0.0008f, 0.0f, m_road_roll.value + grain_x * 0.0009f);
        }

        void UpdateHead(const VibrationInput& input, float dt)
        {
            if (std::isfinite(input.velocity_dt) && input.velocity_dt > 1e-5f)
            {
                const math::Vector3 change = (input.velocity - m_velocity) / input.velocity_dt;
                m_velocity = input.velocity;
                const math::Vector3 local(change.Dot(input.right), change.Dot(input.up), change.Dot(input.forward));
                const float blend = 1.0f - expf(-input.velocity_dt / 0.025f);
                m_acceleration.x += (std::clamp(local.x, -45.0f, 45.0f) - m_acceleration.x) * blend;
                m_acceleration.y += (std::clamp(local.y, -45.0f, 45.0f) - m_acceleration.y) * blend;
                m_acceleration.z += (std::clamp(local.z, -45.0f, 45.0f) - m_acceleration.z) * blend;
            }

            // The car moves first and the head follows: back under power, forward on the
            // brakes, outward in a corner. The seat is stiffer than the neck.
            m_head_x.Step(m_acceleration.x * -0.0021f, 1.9f, 0.55f, dt);
            m_head_y.Step(m_acceleration.y * -0.0010f, 3.4f, 0.38f, dt);
            m_head_z.Step(m_acceleration.z * -0.0023f, 1.7f, 0.60f, dt);
            m_head_x.Limit(0.040f);
            m_head_y.Limit(0.030f);
            m_head_z.Limit(0.045f);
            head_offset = math::Vector3(m_head_x.value, m_head_y.value, m_head_z.value);

            // Eyes hold on to the horizon, so quick pitch and roll show up as the cabin rocking
            // around the driver and not as the world rocking outside. Hills and banking pass through.
            const float pitch = asinf(std::clamp(input.forward.y, -1.0f, 1.0f));
            const float roll = asinf(std::clamp(input.right.y, -1.0f, 1.0f));
            const float settle = 1.0f - expf(-dt / 0.40f);
            m_pitch += (pitch - m_pitch) * settle;
            m_roll += (roll - m_roll) * settle;
            constexpr float gaze = 0.5f;
            constexpr float gaze_limit = 0.05f;
            head_angle = math::Vector3(
                gaze * std::clamp(pitch - m_pitch, -gaze_limit, gaze_limit) + m_head_z.value * 0.35f,
                0.0f,
                -gaze * std::clamp(roll - m_roll, -gaze_limit, gaze_limit) + m_head_x.value * 0.35f);
        }

        bool m_initialized = false;
        math::Vector3 m_position = math::Vector3(0.0f);
        float m_frame_time = 1.0f / 60.0f;

        // engine
        double m_crank_turns = 0.0;
        double m_engine_time = 0.0;
        double m_buzz_time = 0.0;
        float m_engine_level = 0.0f;
        float m_load = 0.0f;
        float m_limiter_level = 0.0f;
        float m_limiter_phase = 0.0f;
        bool m_running = false;
        int m_gear = 0;
        Mode m_block;
        Mode m_shove;
        math::Vector3 m_engine_offset = math::Vector3(0.0f);
        math::Vector3 m_engine_angle = math::Vector3(0.0f);
        math::Vector3 m_cabin_engine_offset = math::Vector3(0.0f);
        math::Vector3 m_cabin_engine_angle = math::Vector3(0.0f);

        // road
        double m_road_time = 0.0;
        float m_texture = 0.0f;
        float m_abs_level = 0.0f;
        float m_compression[4] = {};
        float m_wheel_speed[4] = {};
        Mode m_road_heave;
        Mode m_road_pitch;
        Mode m_road_roll;
        math::Vector3 m_road_offset = math::Vector3(0.0f);
        math::Vector3 m_road_angle = math::Vector3(0.0f);

        // wind and head
        double m_wind_time = 0.0;
        math::Vector3 m_velocity = math::Vector3(0.0f);
        math::Vector3 m_acceleration = math::Vector3(0.0f);
        float m_pitch = 0.0f;
        float m_roll = 0.0f;
        Mode m_head_x;
        Mode m_head_y;
        Mode m_head_z;
    };

    // Air tearing at a camera that chases the car. It arrives in gusts, and the camera
    // is a mass on a flexible arm, so each gust pushes it and it swings back and settles.
    struct WindBuffet
    {
        float side = 0.0f;   // metres
        float lift = 0.0f;   // metres
        float yaw = 0.0f;    // radians
        float pitch = 0.0f;  // radians
        float roll = 0.0f;   // radians

        void Update(float speed, float road, float dt)
        {
            if (dt <= 0.0f)
            {
                return;
            }

            m_speed += (speed - m_speed) * (1.0f - expf(-2.5f * dt));
            m_road += (road - m_road) * (1.0f - expf(-8.0f * dt));
            // the push of the air grows with the square of the speed, below 50 km/h there is none to feel
            const float pressure = std::min(m_speed * m_speed / (65.0f * 65.0f), 1.5f) * smooth_step(12.0f, 28.0f, m_speed);

            // faster air carries its eddies past sooner
            m_time += dt * (0.75f + 0.45f * std::min(m_speed / 65.0f, 1.3f));
            const float swell = 0.62f + 0.45f * smooth_noise(m_time * 0.55, 1);
            const float burst = smooth_step(0.35f, 1.3f, smooth_noise(m_time * 0.80, 2));
            const float gust = std::max(swell, 0.15f) + 0.7f * burst;

            const auto turbulence = [&](uint32_t seed)
            {
                return 0.60f * smooth_noise(m_time * 1.3, seed) + 0.50f * smooth_noise(m_time * 3.7, seed + 1) + 0.26f * smooth_noise(m_time * 8.5, seed + 2);
            };
            const float force = pressure * gust;
            m_side.Step(force * turbulence(10), 3.0f, 0.34f, dt);
            m_lift.Step(force * turbulence(20), 3.8f, 0.36f, dt);
            m_twist.Step(force * turbulence(30), 2.6f, 0.38f, dt);
            // turned by eddies of its own, tied to the sideways push the two would cancel out in the frame
            m_yaw.Step(force * turbulence(50), 3.3f, 0.34f, dt);
            m_nod.Step(force * turbulence(60), 4.2f, 0.36f, dt);

            // the fine flutter of the camera body itself only wakes up at real speed
            const float flutter = pressure * pressure * gust;
            const float flutter_yaw = flutter * smooth_noise(m_time * 14.0, 40);
            const float flutter_pitch = flutter * smooth_noise(m_time * 15.5, 41);
            const float grain = m_road * smooth_noise(m_time * 11.0, 42);

            // the arm stiffens as it bends, a rare gust piles up without throwing the shot
            const auto bend = [](const Mode& mode) { return mode.value / (1.0f + 0.35f * fabsf(mode.value)); };
            side = bend(m_side) * 0.040f;
            lift = bend(m_lift) * 0.026f + grain * 0.010f;
            yaw = bend(m_yaw) * 0.0080f + flutter_yaw * 0.0007f;
            pitch = bend(m_nod) * 0.0060f + flutter_pitch * 0.0007f + grain * 0.0010f;
            roll = bend(m_twist) * 0.0060f;
        }

    private:
        double m_time = 0.0;
        float m_speed = 0.0f;
        float m_road = 0.0f;
        Mode m_side;
        Mode m_lift;
        Mode m_twist;
        Mode m_yaw;
        Mode m_nod;
    };
}
