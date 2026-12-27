// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "traffic_plan.h"
#include "../roads/road_race.h"
#include "../../rendering/renderer.h"
#include <algorithm>
#include <array>
#include <memory>

namespace spartan::road_traffic
{
    // The last level of detail of traffic. Far from the player a car is only a place on a lane and a speed, there is no
    // entity, no body and no physics, and after dark it is seen as a pair of lights, see distant_car.hlsl. It still
    // drives the same lanes as the real cars, keeps its distance, queues at red lights and gives way at junctions.
    class DistantTraffic
    {
    public:
        void Clear()
        {
            network.reset();
            plan = nullptr;
            cars.clear();
            lanes.clear();
            busy.clear();
        }

        bool IsEmpty() const { return cars.empty(); }

        // the plan belongs to the caller and has to outlive this, or be followed by a Clear
        void Build(std::shared_ptr<const Network> roads, const TrafficPlan& road_plan, uint32_t count)
        {
            Clear();
            if (!roads || roads->edges.empty() || road_plan.lanes.size() != roads->edges.size() || !count)
            {
                return;
            }
            network = std::move(roads);
            plan    = &road_plan;
            lanes.resize(network->edges.size());
            busy.assign(network->nodes.size(), 0.0);

            // long and wide roads carry the most cars
            std::vector<float> shares(lanes.size());
            float total = 0.0f;
            for (size_t i = 0; i < lanes.size(); i++)
            {
                const float width  = network->edges[i].width;
                const float length = plan->Lane(*network, i).Length();
                lanes[i].limit     = width >= 14.5f ? 21.0f : width >= 11.5f ? 14.0f : width >= 7.5f ? 16.5f : 11.0f;
                if (!plan->lanes[i].exits.empty() && length > 40.0f)
                {
                    total += length * width * width;
                }
                shares[i] = total;
            }
            if (total <= 0.0f)
            {
                Clear();
                return;
            }
            cars.reserve(count);
            for (uint32_t i = 0; i < count; i++)
            {
                Car car;
                car.edge  = std::min<size_t>(std::upper_bound(shares.begin(), shares.end(), Random() * total) - shares.begin(), lanes.size() - 1);
                car.seed  = Random();
                car.eager = 0.85f + Random() * 0.25f;
                const float room = plan->Lane(*network, car.edge).Length() - plan->lanes[car.edge].setback - 15.0f;
                car.progress = 5.0f + Random() * std::max(room - 5.0f, 0.0f);
                car.speed    = lanes[car.edge].limit * 0.8f;
                std::vector<uint32_t>& queue = lanes[car.edge].cars;
                const bool crowded = std::any_of(queue.begin(), queue.end(), [&](uint32_t other) { return fabsf(cars[other].progress - car.progress) < 14.0f; });
                if (crowded || plan->lanes[car.edge].exits.empty())
                {
                    continue;
                }
                PlanExit(car);
                Locate(car);
                queue.push_back(static_cast<uint32_t>(cars.size()));
                cars.push_back(car);
            }
            for (Lane& lane : lanes)
            {
                std::sort(lane.cars.begin(), lane.cars.end(), [&](uint32_t a, uint32_t b) { return cars[a].progress > cars[b].progress; });
            }
        }

        // every lane gets its turn about ten times a second, in between the cars coast
        void Tick(float delta_time, double signal_time, const world_systems::TrafficRules& rules)
        {
            if (cars.empty() || delta_time <= 0.0f)
            {
                return;
            }
            clock += delta_time;
            turns  = std::min(turns + delta_time / step_time * static_cast<float>(lanes.size()), static_cast<float>(lanes.size()));
            for (; turns >= 1.0f; turns -= 1.0f)
            {
                TickLane(next_lane, signal_time, rules);
                next_lane = next_lane + 1 < lanes.size() ? next_lane + 1 : 0;
            }
        }

        // visibility says how much of a car at a position is left to these lights
        template<typename Visibility>
        void Draw(std::vector<Renderer::DistantCar>& out, float darkness, Visibility&& visibility) const
        {
            for (const Car& car : cars)
            {
                // not everyone switches on in the same second
                if (car.reserved || darkness <= car.seed * 0.95f)
                {
                    continue;
                }
                const Vector3 position = car.position + car.forward * (car.speed * static_cast<float>(clock - car.time)) + Vector3(0.0f, lamp_height, 0.0f);
                const float strength   = visibility(position);
                if (strength > 0.0f)
                {
                    out.push_back({position, strength, car.forward, car.seed * 0.999f + (car.braking ? 1.0f : 0.0f)});
                }
            }
        }

    private:
        static constexpr float step_time   = 0.1f;
        static constexpr float lamp_height = 0.7f;
        static constexpr float car_length  = 6.5f; // with the gap that a queue leaves
        static constexpr float comfort     = 2.4f; // braking, m/s^2

        struct Car
        {
            size_t edge = invalid, next = invalid;
            float progress = 0.0f; // past the length of the lane it is on the way to the next one
            float speed    = 0.0f;
            float seed     = 0.0f;
            float eager    = 1.0f;
            float waited   = 0.0f;
            float turn_speed = 0.0f;
            float link     = 1.0f; // length of the way across the junction
            size_t point   = 1;    // of the lane, where the last lookup ended
            double time    = 0.0;
            bool committed = false; // past the line, or allowed to pass it
            bool braking   = false;
            bool reserved  = false; // its road is closed for a race
            std::array<Vector3, 4> curve;
            Vector3 position, forward;
        };

        struct Lane
        {
            std::vector<uint32_t> cars; // the leader is the first
            float limit = 0.0f;
        };

        float Random()
        {
            random = random * 1664525u + 1013904223u;
            return static_cast<float>(random >> 8) / 16777216.0f;
        }

        // main roads and straight ahead are the usual choice
        void PlanExit(Car& car)
        {
            const std::vector<size_t>& exits = plan->lanes[car.edge].exits;
            const Path& lane = plan->Lane(*network, car.edge);
            const Pose from  = lane.Sample(lane.Length());
            float total      = 0.0f;
            auto weight = [&](size_t exit)
            {
                const float width = network->edges[exit].width;
                const float onward = plan->lanes[exit].exits.empty() ? 0.02f : 1.0f;
                return width * width * onward * (from.tangent.Dot(plan->Lane(*network, exit).Sample(0.0f).tangent) > 0.9f ? 2.0f : 1.0f);
            };
            for (size_t exit : exits)
            {
                total += weight(exit);
            }
            float pick = Random() * total;
            car.next   = exits.empty() ? network->edges[car.edge].reverse : exits.back(); // a dead end is left the way it came
            if (car.next >= lanes.size())
            {
                car.next = car.edge;
            }
            for (size_t exit : exits)
            {
                pick -= weight(exit);
                if (pick <= 0.0f)
                {
                    car.next = exit;
                    break;
                }
            }
            const Pose to      = plan->Lane(*network, car.next).Sample(0.0f);
            const float chord  = (to.position - from.position).Length();
            const float ahead  = from.tangent.Dot(to.tangent);
            car.curve          = {from.position, from.position + from.tangent * (chord * 0.5f), to.position - to.tangent * (chord * 0.5f), to.position};
            car.link           = std::max(chord * (ahead > 0.9f ? 1.0f : 1.1f), 0.5f);
            car.turn_speed     = ahead > 0.95f ? 100.0f : ahead > 0.6f ? 9.0f : 5.5f;
            car.committed      = false;
            car.waited         = 0.0f;
            car.point          = 1;
        }

        void Locate(Car& car) const
        {
            const Path& lane   = plan->Lane(*network, car.edge);
            const float length = lane.Length();
            if (car.progress >= length)
            {
                const float t     = std::clamp((car.progress - length) / car.link, 0.0f, 1.0f);
                const float u     = 1.0f - t;
                const auto& p     = car.curve;
                const Vector3 way = (p[1] - p[0]) * (u * u) + (p[2] - p[1]) * (2.0f * u * t) + (p[3] - p[2]) * (t * t);
                car.position      = p[0] * (u * u * u) + p[1] * (3.0f * u * u * t) + p[2] * (3.0f * u * t * t) + p[3] * (t * t * t);
                car.forward       = way.LengthSquared() > 0.0001f ? way.Normalized() : car.forward;
                return;
            }
            if (lane.points.size() < 2)
            {
                return;
            }
            car.point         = std::clamp(car.point, size_t(1), lane.points.size() - 1);
            while (car.point + 1 < lane.points.size() && lane.distances[car.point] < car.progress)
            {
                car.point++;
            }
            const Vector3 from = lane.points[car.point - 1], step = lane.points[car.point] - from;
            const float span   = std::max(lane.distances[car.point] - lane.distances[car.point - 1], 0.001f);
            car.position       = from + step * std::clamp((car.progress - lane.distances[car.point - 1]) / span, 0.0f, 1.0f);
            car.forward        = step / span;
        }

        // the speed that the road ahead allows, a hairpin is not taken at the speed of a straight
        float BendSpeed(const Car& car, const Path& lane) const
        {
            if (lane.points.size() < 5)
            {
                return 100.0f;
            }
            const size_t last = lane.points.size() - 1;
            const size_t near_point = std::min(car.point + 2, last), far_point = std::min(car.point + 11, last);
            if (far_point < near_point + 3)
            {
                return 100.0f;
            }
            const Vector3 a   = Flat(lane.points[near_point] - lane.points[near_point - 1]);
            const Vector3 b   = Flat(lane.points[far_point] - lane.points[far_point - 1]);
            const float angle = std::acos(std::clamp(a.Dot(b), -1.0f, 1.0f));
            const float arc   = lane.distances[far_point] - lane.distances[near_point];
            return angle < 0.05f ? 100.0f : std::max(sqrtf(2.6f * arc / angle), 4.0f);
        }

        // whether the car has to be able to stop at its line
        bool MustStop(Car& car, const Approach& approach, float distance, float dt, double signal_time, const world_systems::TrafficRules& rules)
        {
            const Control control = approach.group == invalid ? approach.control : Signal(rules, approach.group, signal_time);
            if (control == Control::Red)
            {
                return true;
            }
            if (control == Control::Amber)
            {
                return distance >= car.speed * car.speed / 6.0f + car.speed * 0.3f;
            }
            double& until = busy[approach.junction];
            if (control == Control::Priority)
            {
                // the side roads see it coming
                if (distance < 30.0f && car.speed > 1.0f)
                {
                    until = std::max(until, clock + distance / car.speed + 1.0);
                }
                return false;
            }
            if (control != Control::Stop && control != Control::Yield)
            {
                return false;
            }
            if (distance < 1.0f && car.speed < 0.4f)
            {
                car.waited += dt;
            }
            const bool held = control == Control::Stop && car.waited < rules.stop_hold;
            const bool free = clock >= until || car.waited > 12.0f;
            if (distance > 12.0f && control == Control::Yield)
            {
                return !free;
            }
            if (held || !free)
            {
                return true;
            }
            car.committed = true;
            until         = clock + 2.5;
            return false;
        }

        void TickLane(size_t index, double signal_time, const world_systems::TrafficRules& rules)
        {
            Lane& lane = lanes[index];
            if (lane.cars.empty())
            {
                return;
            }
            const Path& path         = plan->Lane(*network, index);
            const Approach& approach = plan->lanes[index];
            const float length       = path.Length();
            const float line         = std::max(length - approach.LineSetback() - 2.8f, 0.0f);
            for (size_t i = 0; i < lane.cars.size();)
            {
                Car& car       = cars[lane.cars[i]];
                const float dt = std::min(static_cast<float>(clock - car.time), 0.3f);
                if (dt <= 0.0f)
                {
                    i++;
                    continue;
                }

                // the car in front, on this lane or already on the next one
                float room = 1000.0f, lead = 0.0f;
                if (i > 0)
                {
                    const Car& other = cars[lane.cars[i - 1]];
                    room = other.progress - car.progress - car_length;
                    lead = other.speed;
                }
                else if (car.next != index && !lanes[car.next].cars.empty())
                {
                    const Car& other = cars[lanes[car.next].cars.back()];
                    room = length - car.progress + car.link + other.progress - car_length;
                    lead = other.speed;
                }

                float target = lane.limit * car.eager;
                if (car.progress < length)
                {
                    target = std::min({target, BendSpeed(car, path), sqrtf(car.turn_speed * car.turn_speed + 2.0f * comfort * (length - car.progress))});
                }
                else
                {
                    target = std::min(target, car.turn_speed);
                }
                const float distance = line - car.progress;
                if (approach.junction != invalid && !car.committed && distance < 90.0f)
                {
                    if (distance < -0.5f)
                    {
                        car.committed = true;
                    }
                    else if (MustStop(car, approach, std::max(distance, 0.0f), dt, signal_time, rules) && distance < room)
                    {
                        room = distance;
                        lead = 0.0f;
                    }
                }
                if (room < 900.0f)
                {
                    const float open = std::max(room - 0.1f, 0.0f);
                    target = std::min({target, sqrtf(lead * lead + 2.0f * comfort * open), lead + std::max(open - lead * 1.2f, 0.0f) * 0.7f});
                }

                const float acceleration = std::clamp((target - car.speed) / 0.5f, -6.0f, 1.9f);
                car.speed    = std::max(car.speed + acceleration * dt, 0.0f);
                car.braking  = acceleration < -0.7f || car.speed < 0.2f;
                car.progress += std::min(car.speed * dt, std::max(room, 0.0f));
                car.time     = clock;
                if (car.progress < length + car.link)
                {
                    Locate(car);
                    // a lane that leads nowhere starts over, nobody should see that
                    car.reserved = road_race::Reserves(car.position) || (car.next == index && car.progress > length);
                    i++;
                    continue;
                }

                const uint32_t id = lane.cars[i];
                car.progress     -= length + car.link;
                car.edge          = car.next;
                lane.cars.erase(lane.cars.begin() + i);
                PlanExit(car);
                Locate(car);
                lanes[car.edge].cars.push_back(id);
                if (car.edge == index)
                {
                    break; // a loop, it waits for the next turn
                }
            }
        }

        std::shared_ptr<const Network> network;
        const TrafficPlan* plan = nullptr;
        std::vector<Car> cars;
        std::vector<Lane> lanes;
        std::vector<double> busy; // until when somebody is crossing a junction without signals
        double clock     = 0.0;
        float turns      = 0.0f;
        size_t next_lane = 0;
        uint32_t random  = 0x2f6e2b1u;
    };
}
