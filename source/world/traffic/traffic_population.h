// Copyright(c) 2015-2027 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "traffic_plan.h"
#include "../roads/road_race.h"
#include "../../core/thread_pool.h"
#include "../../rendering/renderer.h"
#include <algorithm>
#include <array>
#include <memory>
#include <queue>
#include <unordered_map>

namespace spartan::road_traffic
{
    // Every car of the world, all the time. Each has a destination, drives there and then picks another one. Only the
    // detail changes with the distance to whoever is looking:
    // - unseen, it slides along its lanes at a steady pace, about once a second
    // - watched, it keeps its distance, stops at lights and signs and is drawn as a pair of lights, see distant_car.hlsl
    // - real, the traffic component gives it a body and drives it, here it only holds its place in the lane
    class Population
    {
    public:
        struct Vehicle
        {
            size_t edge = invalid, next = invalid;
            size_t body = invalid;   // the car it was when somebody last met it
            uint32_t destination = 0;
            float progress = 0.0f;   // past the length of the lane it is on the way to the next one
            float speed    = 0.0f;
            float seed     = 0.0f;   // 0 to 1, its colours and habits
            float waited   = 0.0f;
            float turn_speed = 0.0f;
            float link     = 1.0f;   // length of the way across the junction
            size_t point   = 1;      // of the lane, where the last lookup ended
            double time    = 0.0;
            bool real      = false;
            bool committed = false;  // past the line, or allowed to pass it
            bool braking   = false;
            bool reserved  = false;  // its road is closed for a race
            std::array<Vector3, 4> curve;
            Vector3 position, forward;
        };

        bool IsEmpty() const { return vehicles.empty(); }
        size_t GetCount() const { return vehicles.size(); }
        const Vehicle& Get(size_t id) const { return vehicles[id]; }
        bool IsLit(size_t id, float darkness) const { return darkness > vehicles[id].seed * 0.95f; } // not everyone switches on in the same second

        // the plan belongs to the caller and has to outlive this
        void Build(std::shared_ptr<const Network> roads, const TrafficPlan& road_plan, const world_systems::TrafficRules& rules, uint32_t minimum)
        {
            *this = {};
            if (!roads || roads->edges.empty() || road_plan.lanes.size() != roads->edges.size())
            {
                return;
            }
            network = std::move(roads);
            plan    = &road_plan;
            lanes.resize(network->edges.size());
            busy.assign(network->nodes.size(), 0.0);

            std::vector<float> shares(lanes.size());
            float share = 0.0f, metres = 0.0f;
            for (size_t i = 0; i < lanes.size(); i++)
            {
                Lane& lane             = lanes[i];
                const Path& path       = plan->Lane(*network, i);
                const Approach& end    = plan->lanes[i];
                const float width      = network->edges[i].width;
                lane.length            = path.Length();
                lane.limit             = width >= 11.5f ? 14.5f : width >= 7.5f ? 13.5f : 11.0f;
                const float wait       = end.group != invalid ? 9.0f : end.control == Control::Stop ? 4.0f : end.control == Control::Yield ? 2.0f : 0.0f;
                lane.pace              = lane.length / (lane.length / lane.limit + wait);
                Vector3 low = path.points.front(), high = low;
                for (const Vector3& point : path.points)
                {
                    low  = Vector3(std::min(low.x, point.x), std::min(low.y, point.y), std::min(low.z, point.z));
                    high = Vector3(std::max(high.x, point.x), std::max(high.y, point.y), std::max(high.z, point.z));
                }
                lane.center = (low + high) * 0.5f;
                lane.radius = (high - low).Length() * 0.5f + 15.0f;
                if (!end.exits.empty() && lane.length > 40.0f)
                {
                    metres += lane.length;
                    share  += lane.length * std::min(width, 15.0f);
                }
                shares[i] = share;
            }
            if (share <= 0.0f)
            {
                *this = {};
                return;
            }
            BuildZones();
            BuildRoutes();
            BuildBlindLanes();

            const uint32_t count = std::clamp(static_cast<uint32_t>(metres / std::max(rules.car_spacing, 20.0f)), minimum, 20000u);
            vehicles.reserve(count);
            for (uint32_t i = 0; i < count; i++)
            {
                Vehicle car;
                car.edge   = std::min<size_t>(std::upper_bound(shares.begin(), shares.end(), Random() * share) - shares.begin(), lanes.size() - 1);
                Lane& lane = lanes[car.edge];
                car.seed   = Random();
                const float room = lane.length - plan->lanes[car.edge].setback - 15.0f;
                car.progress     = 5.0f + Random() * std::max(room - 5.0f, 0.0f);
                car.speed        = lane.pace;
                const bool crowded = std::any_of(lane.cars.begin(), lane.cars.end(), [&](uint32_t other) { return fabsf(vehicles[other].progress - car.progress) < 14.0f; });
                if (crowded || plan->lanes[car.edge].exits.empty())
                {
                    continue;
                }
                PickDestination(car, car.edge);
                SetNext(car, Continue(car, car.edge));
                Locate(car);
                lane.cars.push_back(static_cast<uint32_t>(vehicles.size()));
                vehicles.push_back(car);
            }
            spacing = metres / std::max(static_cast<float>(vehicles.size()), 1.0f);
            CountZones();
            for (Lane& lane : lanes)
            {
                std::sort(lane.cars.begin(), lane.cars.end(), [&](uint32_t a, uint32_t b) { return vehicles[a].progress > vehicles[b].progress; });
            }
            SP_LOG_INFO("Traffic population: %u cars on %.0f km of lanes, %u lanes, %u destinations",
                static_cast<uint32_t>(vehicles.size()), metres * 0.001f, static_cast<uint32_t>(lanes.size()), static_cast<uint32_t>(goals.size()));
        }

        // every lane gets its turn about ten times a second, in between the cars coast
        // watch(center, radius) says whether anybody would notice what happens on a lane
        template<typename Watch>
        void Tick(float delta_time, double signal_time, const world_systems::TrafficRules& rules, Watch&& watch)
        {
            if (vehicles.empty() || delta_time <= 0.0f)
            {
                return;
            }
            clock += delta_time;
            if (clock - counted >= count_time)
            {
                CountZones();
            }
            turns  = std::min(turns + delta_time / step_time * static_cast<float>(lanes.size()), static_cast<float>(lanes.size()));
            for (; turns >= 1.0f; turns -= 1.0f)
            {
                Lane& lane = lanes[next_lane];
                lane.watched = watch(lane.center, lane.radius);
                if (!lane.cars.empty())
                {
                    if (lane.watched)
                    {
                        TickLane(next_lane, signal_time, rules);
                    }
                    else if (clock - lane.time >= unseen_time)
                    {
                        SlideLane(next_lane);
                    }
                }
                next_lane = next_lane + 1 < lanes.size() ? next_lane + 1 : 0;
            }
        }

        // Time stands still but the viewer moves on. Whoever comes into view is put where it is by now.
        template<typename Watch>
        void Look(Watch&& watch)
        {
            for (Lane& lane : lanes)
            {
                const bool before = lane.watched;
                lane.watched      = !lane.cars.empty() && watch(lane.center, lane.radius);
                if (!lane.watched || before)
                {
                    continue;
                }
                for (uint32_t id : lane.cars)
                {
                    if (!vehicles[id].real)
                    {
                        vehicles[id].point = 1;
                        Locate(vehicles[id]);
                    }
                }
            }
        }

        // the lights of everyone without a body
        void Draw(std::vector<Renderer::DistantCar>& out, float darkness) const
        {
            for (const Vehicle& car : vehicles)
            {
                if (car.real || car.reserved || !lanes[car.edge].watched || darkness <= car.seed * 0.95f)
                {
                    continue;
                }
                const Vector3 position = car.position + car.forward * (car.speed * static_cast<float>(clock - car.time)) + Vector3(0.0f, lamp_height, 0.0f);
                out.push_back({position, 1.0f, car.forward, car.seed * 0.999f + (car.braking ? 1.0f : 0.0f)});
            }
        }

        // everyone without a body where near(center, radius) says so, visit(id, vehicle)
        template<typename Near, typename Visit>
        void Around(Near&& near_viewer, Visit&& visit) const
        {
            for (const Lane& lane : lanes)
            {
                if (lane.cars.empty() || !lane.watched || !near_viewer(lane.center, lane.radius))
                {
                    continue;
                }
                for (uint32_t id : lane.cars)
                {
                    const Vehicle& car = vehicles[id];
                    if (!car.real && !car.reserved && near_viewer(car.position, 0.0f))
                    {
                        visit(id, car);
                    }
                }
            }
        }

        void Claim(size_t id, size_t body)
        {
            vehicles[id].real = true;
            vehicles[id].body = body;
        }

        // from here on it drives on without a body
        void Release(size_t id)
        {
            Vehicle& car  = vehicles[id];
            car.real      = false;
            car.time      = clock;
            car.point     = 1;
            car.waited    = 0.0f;
            car.committed = car.progress > StopLine(car.edge) + 0.5f;
            if (car.next == invalid) // on a long lane the turn at its end was not decided yet
            {
                SetNext(car, Continue(car, car.edge));
            }
            Locate(car);
        }

        // where a real car is, across is how much of the junction to the next lane is behind it, 0 to 1
        void Place(size_t id, size_t edge, float progress, size_t next, float across, float speed)
        {
            Vehicle& car = vehicles[id];
            if (car.edge != edge)
            {
                std::erase(lanes[car.edge].cars, static_cast<uint32_t>(id));
                lanes[edge].cars.push_back(static_cast<uint32_t>(id));
                car.edge = edge;
                car.next = invalid;
            }
            if (next != invalid && car.next != next)
            {
                SetNext(car, next);
            }
            car.progress = across > 0.0f ? lanes[edge].length + std::min(across, 0.999f) * car.link : std::min(progress, lanes[edge].length);
            car.speed    = speed;
            car.time     = clock;

            // it can be passed, or join a lane ahead of somebody
            std::vector<uint32_t>& queue = lanes[edge].cars;
            size_t i = std::find(queue.begin(), queue.end(), static_cast<uint32_t>(id)) - queue.begin();
            for (; i > 0 && vehicles[queue[i - 1]].progress < car.progress; i--)
            {
                std::swap(queue[i], queue[i - 1]);
            }
            for (; i + 1 < queue.size() && vehicles[queue[i + 1]].progress > car.progress; i++)
            {
                std::swap(queue[i], queue[i + 1]);
            }
        }

        // the way out of a lane on the trip of a car, which picks its next destination here once it has arrived
        size_t Continue(size_t id, size_t edge) { return Continue(vehicles[id], edge); }

    private:
        static constexpr float step_time    = 0.1f;
        static constexpr float unseen_time  = 1.0f;
        static constexpr float count_time   = 5.0f;
        static constexpr float zone_size    = 600.0f;
        static constexpr float lamp_height  = 0.7f;
        static constexpr float car_length   = 6.5f; // with the gap that a queue leaves
        static constexpr float comfort      = 2.4f; // braking, m/s^2
        static constexpr size_t goal_count  = 768;
        static constexpr uint8_t no_way     = 255;

        struct Lane
        {
            std::vector<uint32_t> cars; // the leader is the first
            float length = 0.0f;
            float limit  = 0.0f;
            float pace   = 0.0f; // with the usual wait at its end
            Vector3 center;
            float radius = 0.0f;
            double time  = 0.0;
            bool watched = false;
            size_t zone  = 0;
            std::vector<uint32_t> blind; // the ways out of the dead ends that begin where this one ends
        };

        // a neighbourhood, drivers prefer to go where few others are so that none of them runs empty
        struct Zone
        {
            float metres  = 0.0f; // of lane
            uint32_t cars = 0;
            float load    = 1.0f; // 1 with its fair share of the traffic
        };

        void BuildZones()
        {
            std::unordered_map<int64_t, size_t> cells;
            for (Lane& lane : lanes)
            {
                const int64_t x = static_cast<int64_t>(std::floor(lane.center.x / zone_size));
                const int64_t z = static_cast<int64_t>(std::floor(lane.center.z / zone_size));
                const auto [cell, added] = cells.try_emplace((x << 32) ^ (z & 0xffffffff), zones.size());
                if (added)
                {
                    zones.emplace_back();
                }
                lane.zone = cell->second;
                zones[lane.zone].metres += lane.length;
            }
        }

        // The plan sends nobody into a dead end, there is no room to turn around. Cars only ever leave those and nobody comes back,
        // so whoever passes unseen can have been in there: it appears at the blind end and drives out.
        void BuildBlindLanes()
        {
            for (size_t i = 0; i < lanes.size(); i++)
            {
                if (plan->lanes[i].exits.empty())
                {
                    continue;
                }
                std::vector<size_t> open = {i}, seen = {i};
                while (!open.empty())
                {
                    const size_t from = open.back();
                    open.pop_back();
                    for (size_t exit : network->nodes[network->edges[from].to].exits)
                    {
                        const size_t back = network->edges[exit].reverse;
                        if (!plan->lanes[exit].exits.empty() || back == from || std::find(seen.begin(), seen.end(), exit) != seen.end())
                        {
                            continue;
                        }
                        seen.push_back(exit);
                        open.push_back(exit);
                        if (back < lanes.size() && !plan->lanes[back].exits.empty() && lanes[back].length > 40.0f)
                        {
                            lanes[i].blind.push_back(static_cast<uint32_t>(back));
                        }
                    }
                }
            }
        }

        // the unseen car goes to the emptiest dead end around the corner, if that lacks one
        bool Visit(Lane& lane, size_t i)
        {
            const uint32_t id = lane.cars[i];
            const auto quiet  = std::min_element(lane.blind.begin(), lane.blind.end(), [&](uint32_t a, uint32_t b) { return LaneLoad(a) < LaneLoad(b); });
            if (quiet == lane.blind.end() || lanes[*quiet].watched || LaneLoad(*quiet) > 0.5f)
            {
                return false;
            }
            Lane& to = lanes[*quiet];
            if (!to.cars.empty() && vehicles[to.cars.back()].progress < 5.0f + car_length)
            {
                return false;
            }
            lane.cars.erase(lane.cars.begin() + i);
            to.cars.push_back(id);
            Vehicle& car  = vehicles[id];
            car.edge      = *quiet;
            car.progress  = 5.0f;
            car.point     = 1;
            car.waited    = 0.0f;
            car.time      = clock;
            car.committed = false;
            SetNext(car, Continue(car, car.edge));
            return true;
        }

        void CountZones()
        {
            counted = clock;
            for (Zone& zone : zones)
            {
                zone.cars = 0;
            }
            for (const Vehicle& car : vehicles)
            {
                zones[lanes[car.edge].zone].cars++;
            }
            for (Zone& zone : zones)
            {
                zone.load = static_cast<float>(zone.cars) * spacing / std::max(zone.metres, spacing);
            }
        }

        float LaneLoad(size_t edge) const { return static_cast<float>(lanes[edge].cars.size()) * spacing / std::max(lanes[edge].length, spacing); }

        float StopLine(size_t edge) const { return std::max(lanes[edge].length - plan->lanes[edge].LineSetback() - 2.8f, 0.0f); }

        float Random()
        {
            random = random * 1664525u + 1013904223u;
            return static_cast<float>(random >> 8) / 16777216.0f;
        }

        // The way to every destination from everywhere, worked out once. A trip is then a lookup at each junction.
        // Every neighbourhood gets a destination before any gets a second one, so somebody always has a reason to go there.
        void BuildRoutes()
        {
            std::vector<std::vector<size_t>> choices(zones.size());
            for (size_t i = 0; i < lanes.size(); i++)
            {
                if (!plan->lanes[i].exits.empty() && lanes[i].length > 25.0f)
                {
                    choices[lanes[i].zone].push_back(i);
                }
            }
            std::vector<size_t> order(zones.size());
            for (size_t i = 0; i < order.size(); i++)
            {
                order[i] = i;
            }
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return zones[a].metres > zones[b].metres; });
            for (bool found = true; found && goals.size() < goal_count;)
            {
                found = false;
                for (size_t zone : order)
                {
                    std::vector<size_t>& left = choices[zone];
                    if (left.empty() || goals.size() >= goal_count)
                    {
                        continue;
                    }
                    const size_t pick = std::min(static_cast<size_t>(Random() * static_cast<float>(left.size())), left.size() - 1);
                    goals.push_back(left[pick]);
                    left[pick] = left.back();
                    left.pop_back();
                    found = true;
                }
            }

            struct Link
            {
                uint32_t from;
                uint8_t exit;
                float cost; // seconds
            };
            std::vector<std::vector<Link>> links(lanes.size());
            for (size_t i = 0; i < lanes.size(); i++)
            {
                const std::vector<size_t>& exits = plan->lanes[i].exits;
                const Vector3 heading            = plan->Lane(*network, i).Sample(lanes[i].length).tangent;
                for (size_t k = 0; k < exits.size() && k < no_way; k++)
                {
                    const float turn = 1.0f - heading.Dot(plan->Lane(*network, exits[k]).Sample(0.0f).tangent);
                    links[exits[k]].push_back({static_cast<uint32_t>(i), static_cast<uint8_t>(k), lanes[i].length / std::max(lanes[i].pace, 1.0f) + 1.0f + turn * 3.0f});
                }
            }

            ways.assign(goals.size() * lanes.size(), no_way);
            ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
            {
                using Visit = std::pair<float, size_t>;
                for (uint32_t goal = begin; goal < end; goal++)
                {
                    uint8_t* way = ways.data() + goal * lanes.size();
                    std::vector<float> cost(lanes.size(), std::numeric_limits<float>::max());
                    std::priority_queue<Visit, std::vector<Visit>, std::greater<Visit>> open;
                    cost[goals[goal]] = 0.0f;
                    open.emplace(0.0f, goals[goal]);
                    while (!open.empty())
                    {
                        const auto [spent, index] = open.top();
                        open.pop();
                        if (spent > cost[index])
                        {
                            continue;
                        }
                        for (const Link& link : links[index])
                        {
                            if (spent + link.cost < cost[link.from])
                            {
                                cost[link.from] = spent + link.cost;
                                way[link.from]  = link.exit;
                                open.emplace(cost[link.from], link.from);
                            }
                        }
                    }
                }
            }, static_cast<uint32_t>(goals.size()));
        }

        bool Reaches(uint32_t goal, size_t edge) const { return goal < goals.size() && goals[goal] != edge && ways[goal * lanes.size() + edge] != no_way; }

        // most trips are short, some cross the whole map, and a quiet neighbourhood attracts more of them than a busy one
        void PickDestination(Vehicle& car, size_t edge)
        {
            const int looks = Random() < 0.35f ? 1 : 4;
            float best      = std::numeric_limits<float>::max();
            for (int i = 0, found = 0; i < 24 && found < looks; i++)
            {
                const uint32_t goal = std::min(static_cast<uint32_t>(Random() * static_cast<float>(goals.size())), static_cast<uint32_t>(goals.size() - 1));
                if (!Reaches(goal, edge))
                {
                    continue;
                }
                found++;
                const float pull     = 0.1f + zones[lanes[goals[goal]].zone].load;
                const float distance = (lanes[goals[goal]].center - lanes[edge].center).LengthSquared() * pull * pull * pull * pull;
                if (distance < best)
                {
                    best            = distance;
                    car.destination = goal;
                }
            }
        }

        size_t Continue(Vehicle& car, size_t edge)
        {
            const std::vector<size_t>& exits = plan->lanes[edge].exits;
            if (exits.empty())
            {
                const size_t back = network->edges[edge].reverse; // a dead end is left the way it came
                return back < lanes.size() ? back : edge;
            }
            if (!Reaches(car.destination, edge))
            {
                PickDestination(car, edge);
            }
            auto any_exit = [&]() { return exits[std::min(static_cast<size_t>(Random() * static_cast<float>(exits.size())), exits.size() - 1)]; };
            size_t next   = Reaches(car.destination, edge) ? exits[ways[car.destination * lanes.size() + edge]] : any_exit();

            // some take the quiet street instead of the usual way, from there the trip goes on as before
            if (exits.size() > 1 && Random() < 0.6f)
            {
                const size_t quiet = *std::min_element(exits.begin(), exits.end(), [&](size_t a, size_t b) { return LaneLoad(a) < LaneLoad(b); });
                if (LaneLoad(quiet) + 0.6f < LaneLoad(next))
                {
                    next = quiet;
                }
            }

            // drivers go around a street that is full, which also keeps a block of full streets from locking up
            auto full = [&](size_t lane) { return static_cast<float>(lanes[lane].cars.size()) * car_length > lanes[lane].length * 0.6f + car_length; };
            for (int i = 0; i < 4 && full(next); i++)
            {
                next = any_exit();
            }
            return next;
        }

        void SetNext(Vehicle& car, size_t next)
        {
            const Pose from = plan->Lane(*network, car.edge).Sample(lanes[car.edge].length);
            const Pose to   = plan->Lane(*network, next).Sample(0.0f);
            const float chord = (to.position - from.position).Length();
            const float ahead = from.tangent.Dot(to.tangent);
            car.next       = next;
            car.curve      = {from.position, from.position + from.tangent * (chord * 0.5f), to.position - to.tangent * (chord * 0.5f), to.position};
            car.link       = std::max(chord * (ahead > 0.9f ? 1.0f : 1.1f), 0.5f);
            car.turn_speed = ahead > 0.95f ? 100.0f : ahead > 0.6f ? 9.0f : 5.5f;
        }

        void Locate(Vehicle& car) const
        {
            const Path& lane   = plan->Lane(*network, car.edge);
            const float length = lanes[car.edge].length;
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
            car.point = std::clamp(car.point, size_t(1), lane.points.size() - 1);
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
        float BendSpeed(const Vehicle& car, const Path& lane) const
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
        bool MustStop(Vehicle& car, const Approach& approach, float distance, float dt, double signal_time, const world_systems::TrafficRules& rules)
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

        // Moves a car that has crossed the junction to its next lane. False if there is no room for it yet.
        bool Enter(Lane& lane, size_t i)
        {
            const uint32_t id = lane.cars[i];
            Vehicle& car      = vehicles[id];
            Lane& to          = lanes[car.next];
            float progress    = std::max(car.progress - lane.length - car.link, 0.0f);
            if (&to != &lane && !to.cars.empty())
            {
                const float space = vehicles[to.cars.back()].progress - car_length;
                if (space < 0.0f)
                {
                    return false;
                }
                progress = std::min(progress, space);
            }
            lane.cars.erase(lane.cars.begin() + i);
            car.edge      = car.next;
            car.progress  = progress;
            car.point     = 1;
            car.waited    = 0.0f;
            car.committed = false;
            SetNext(car, Continue(car, car.edge));
            to.cars.push_back(id);
            return true;
        }

        // nobody is looking, everyone on the lane moves at the same pace so the order and the gaps stay right
        void SlideLane(size_t index)
        {
            Lane& lane       = lanes[index];
            const float line = StopLine(index);
            lane.time        = clock;
            for (size_t i = 0; i < lane.cars.size();)
            {
                Vehicle& car = vehicles[lane.cars[i]];
                if (car.real)
                {
                    i++;
                    continue;
                }
                const float before = car.progress;
                float progress     = before + lane.pace * static_cast<float>(clock - car.time);
                if (i > 0)
                {
                    progress = std::max(std::min(progress, vehicles[lane.cars[i - 1]].progress - car_length), before);
                }
                car.time     = clock;
                car.point    = 1;
                car.speed    = lane.pace;
                car.braking  = false;
                car.progress = progress;
                if (progress >= lane.length + car.link)
                {
                    if (Visit(lane, i))
                    {
                        continue;
                    }
                    if (Enter(lane, i))
                    {
                        if (car.edge == index)
                        {
                            break; // a loop, it waits for the next turn
                        }
                        continue;
                    }
                    car.progress = std::max(before, line);
                }
                car.committed = car.progress > line + 0.5f;
                i++;
            }
        }

        void TickLane(size_t index, double signal_time, const world_systems::TrafficRules& rules)
        {
            Lane& lane               = lanes[index];
            const Path& path         = plan->Lane(*network, index);
            const Approach& approach = plan->lanes[index];
            const float length       = lane.length;
            const float line         = StopLine(index);
            lane.time                = clock;
            for (size_t i = 0; i < lane.cars.size();)
            {
                Vehicle& car   = vehicles[lane.cars[i]];
                const float dt = std::min(static_cast<float>(clock - car.time), 0.3f);
                if (car.real || dt <= 0.0f)
                {
                    i++;
                    continue;
                }

                // the car in front, on this lane or already on the next one
                float room = 1000.0f, lead = 0.0f;
                if (i > 0)
                {
                    const Vehicle& other = vehicles[lane.cars[i - 1]];
                    room = other.progress - car.progress - car_length;
                    lead = other.speed;
                }
                else if (car.next != index && !lanes[car.next].cars.empty())
                {
                    const Vehicle& other = vehicles[lanes[car.next].cars.back()];
                    room = length - car.progress + car.link + other.progress - car_length;
                    lead = other.speed;
                }

                float target = lane.limit * (0.88f + frac_of(car.seed * 31.7f) * 0.22f);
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
                const bool left = car.progress >= length + car.link && Enter(lane, i);
                if (!left && car.progress >= length + car.link)
                {
                    car.progress = length + car.link * 0.999f;
                    car.speed    = 0.0f;
                }
                Locate(car);
                // a lane that leads nowhere starts over, nobody should see that
                car.reserved = road_race::Reserves(car.position) || (car.next == car.edge && car.progress > lanes[car.edge].length);
                if (left && car.edge == index)
                {
                    break; // a loop, it waits for the next turn
                }
                i += left ? 0 : 1;
            }
        }

        static float frac_of(float value) { return value - std::floor(value); }

        std::shared_ptr<const Network> network;
        const TrafficPlan* plan = nullptr;
        std::vector<Vehicle> vehicles;
        std::vector<Lane> lanes;
        std::vector<Zone> zones;
        std::vector<double> busy;   // until when somebody is crossing a junction without signals
        std::vector<size_t> goals;
        std::vector<uint8_t> ways;  // for each goal, the exit to take from every lane
        double clock     = 0.0;
        double counted   = 0.0;
        float spacing    = 120.0f; // metres of lane for each car
        float turns      = 0.0f;
        size_t next_lane = 0;
        uint32_t random  = 0x2f6e2b1u;
    };
}
