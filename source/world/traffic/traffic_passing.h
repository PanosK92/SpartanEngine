// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "road_traffic.h"

namespace spartan::road_traffic
{
    // The routed lane is the outer one. A pass stays on its current edge,
    // using a lateral offset rather than building a second navigation graph.
    class Passing
    {
        enum class State { Follow, Leave, Pass, Return };
        State state = State::Follow;
        float check = 0;
        float warning = 0;
        float inside = 0;
        float available = 0;
        float bias = 0;
        float obstacle = 1000;
        float probe = 0;
        static constexpr float clear_distance = 60.0f;

        struct Gaps
        {
            float lead = 1000;
            float lead_speed = 0;
            bool inner_blocked = false;
            bool outer_blocked = false;
        };

        template<typename Driver, typename Users>
        static Gaps Scan(const Driver& car, const Pose& current, const Users& users, float shift)
        {
            Gaps gaps;
            for (const auto& other : users)
            {
                if (other.owner == &car) continue;
                const Vector3 delta = other.position - current.position;
                if (delta.LengthSquared() > 125.0f * 125.0f) continue;
                const float along = delta.Dot(current.tangent);
                if (along < -120.0f || along > 90.0f) continue;
                // Measure against the lane at the other vehicle. Even a gentle
                // bend can look like a full lane change in the driver's frame.
                const Pose road = car.road_path.Sample(car.road_progress + along);
                const Vector3 offset = other.position - road.position;
                if (fabsf(offset.y) > 3.0f) continue;
                const Vector3 right = Vector3::Up.Cross(road.tangent);
                const float side = offset.Dot(right);
                const float speed = other.velocity.Dot(road.tangent);
                const float extent = car.limits.half_width + other.width + 0.4f + fabsf(other.half_axis.Dot(right));
                const float lateral = other.velocity.Dot(right) * 1.5f;
                const float low = side + std::min(0.0f, lateral) - extent;
                const float high = side + std::max(0.0f, lateral) + extent;
                const float length = car.limits.half_length + other.width + fabsf(other.half_axis.Dot(road.tangent));
                // Require a headway plus room for closing speed throughout the
                // lane change. A fast racer behind has priority over the pass.
                const float follower = along < 0 ? speed : car.spline_speed;
                const float leader = along < 0 ? car.spline_speed : speed;
                const bool blocked = fabsf(along) < length + 2.0f + std::max(0.0f, follower) +
                    4.0f * std::max(0.0f, follower - leader);
                if (low < shift && high > shift && blocked) gaps.inner_blocked = true;
                if (low < 0 && high > 0)
                {
                    if (blocked) gaps.outer_blocked = true;
                    if (along >= 0 && along < gaps.lead)
                    {
                        gaps.lead = along;
                        gaps.lead_speed = speed;
                    }
                }
            }
            return gaps;
        }

        static bool Straight(const Path& lane, float progress, Vector3 heading, float distance)
        {
            Vector3 previous = heading;
            for (float d = 10; d < distance + 10; d += 10)
            {
                const Vector3 tangent = lane.Sample(progress + d).tangent;
                if (tangent.Dot(heading) < 0.98f || tangent.Dot(previous) < 0.995f) return false;
                previous = tangent;
            }
            return true;
        }

    public:
        float lateral_speed = 0;
        float speed_limit = 1000;
        int indicator = 0;
        bool outer_clear = true;
        bool Active() const { return state != State::Follow; }

        template<typename Driver, typename Users, typename Clearance>
        void Update(float dt, Driver& car, const Pose& current, float width, float edge_length,
            const Users& users, Clearance&& clearance)
        {
            const Path& path = car.road_path;
            const float left = path.Length() - car.road_progress;
            const float speed = car.spline_speed;
            speed_limit = 1000;
            if (Active())
            {
                // PrepareRoute can append an entirely different edge at 95 m.
                // Retain the distance reserved on the original straight.
                available -= speed * dt;
                obstacle -= speed * dt;
                probe -= std::max(speed, 4.0f) * dt;
                warning = std::max(0.0f, warning - dt);
            }
            check -= dt;
            if (check <= 0)
            {
                check = Active() ? 0.2f : 0.45f;
                bias = 0;
                const bool clear = (!car.physics_active || outer_clear) && car.road_offset == 0.0f;
                const bool on_edge = edge_length - left > 15.0f && left > 95.0f;
                if (!Active() && on_edge && width >= 7.0f &&
                    path.Sample(car.road_progress + 14).tangent.Dot(current.tangent) > 0.985f)
                    bias = car.lane_bias * std::clamp((left - 95.0f) / 25.0f, 0.0f, 1.0f);

                if (!Active() && on_edge && road_cross_section::FourLanes(width) && speed >= 7.0f &&
                    left > 180.0f && clear && fabsf(car.road_shift) < 0.25f)
                {
                    inside = -road_cross_section::DividerOffset(width);
                    const Gaps gaps = Scan(car, current, users, inside);
                    const float gain = car.cruise_speed - gaps.lead_speed;
                    const float closing = std::max(0.0f, speed - gaps.lead_speed);
                    if (!gaps.inner_blocked && gaps.lead >= 11.0f + closing * 2.6f && gaps.lead < 34.0f &&
                        gaps.lead_speed > 4.0f && gain >= 2.5f)
                    {
                        // Budget for signaling, moving out, gaining a safe gap
                        // in front of the leader and getting back before a bend.
                        const float needed = car.cruise_speed * (8.0f + (gaps.lead + 7.0f + gaps.lead_speed) / gain) + 45.0f;
                        if (needed < left && needed < car.stop_distance &&
                            Straight(path, car.road_progress, current.tangent, needed) &&
                            (!car.physics_active || clearance(inside) > clear_distance))
                        {
                            state = State::Leave;
                            available = needed;
                            warning = 0.75f;
                            check = 0.2f;
                            obstacle = 1000;
                            probe = 3.0f;
                        }
                    }
                }
                else if (Active())
                {
                    const Gaps gaps = Scan(car, current, users, inside);
                    if (car.physics_active && probe <= 0.0f)
                    {
                        obstacle = clearance(inside);
                        probe = 3.0f;
                    }
                    const bool abort = gaps.inner_blocked || obstacle < clear_distance || available < car.cruise_speed * 5.0f + 45.0f ||
                        gaps.lead_speed >= car.cruise_speed - 0.5f;
                    const bool can_return = !gaps.outer_blocked && clear;
                    if (state == State::Leave && car.road_shift > inside * 0.5f && abort)
                    {
                        state = State::Follow;
                        check = 3.0f;
                    }
                    else if (state == State::Return && !can_return && car.road_shift < inside * 0.5f)
                        state = State::Pass;
                    else if (state == State::Pass && can_return && (abort || gaps.lead > 35.0f))
                    {
                        state = State::Return;
                        warning = 0.75f;
                    }
                }
            }

            indicator = state == State::Leave ? -1 : state == State::Return ? 1 : 0;
            float aim = car.road_offset != 0 ? car.road_offset : bias;
            if (Active())
            {
                const bool outward = state == State::Leave && warning > 0;
                const bool returning = state == State::Return && warning <= 0;
                aim = outward || returning ? 0.0f : inside;
                if (state != State::Return)
                {
                    // Yield behind a vehicle that has accelerated alongside
                    // instead of squeezing it out as the straight ends.
                    speed_limit = std::max(4.0f, (available - 52.0f) * 0.20f);
                    car.stop_distance = std::min(car.stop_distance, std::max(0.0f, available - 65.0f));
                }
                if (obstacle < clear_distance && car.road_shift < -0.5f)
                {
                    // Leave room to steer out again once the outer lane opens.
                    const float room = obstacle - car.limits.half_length - (returning ? 1.0f : 20.0f);
                    car.stop_distance = std::min(car.stop_distance, std::max(0.0f, room));
                    speed_limit = std::min(speed_limit, 4.0f);
                }
            }

            // A bounded lateral acceleration rounds both ends of the move.
            // Limit lateral travel by forward motion so stopped cars never slide.
            const float gap = aim - car.road_shift;
            const float limit = std::min(Active() ? 1.45f : 1.2f, speed * 0.22f);
            // Reserve the braking distance to the target, including a step
            // of latency. This prevents snapping the yaw straight at the end.
            const float brake = 1.7f * (0.05f + dt);
            const float desired = fabsf(gap) < 0.00001f ? 0.0f :
                std::copysign(std::min(limit, sqrtf(brake * brake + 3.4f * fabsf(gap)) - brake), gap);
            lateral_speed += std::clamp(desired - lateral_speed, -1.7f * dt, 1.7f * dt);
            lateral_speed = std::clamp(lateral_speed, -limit, limit);
            const float move = lateral_speed * dt;
            if (fabsf(move) >= fabsf(gap) && move * gap >= 0)
            {
                car.road_shift = aim;
                lateral_speed = 0;
            }
            else car.road_shift += move;
            if (warning == 0 && fabsf(aim - car.road_shift) < 0.04f)
            {
                if (state == State::Leave) state = State::Pass;
                if (state == State::Return)
                {
                    state = State::Follow;
                    check = 3.0f;
                }
            }
        }
    };
}
