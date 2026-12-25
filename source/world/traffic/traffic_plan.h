// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "road_traffic.h"
#include "../world_systems.h"
#include <queue>

namespace spartan::road_traffic
{
    // Indexed by the incoming edge. GPS and race courses retain the original
    // network, including the internal links of compound junctions.
    enum class Control { Red, Amber, Green, Stop, Yield, Left, Right, Priority, None };

    struct Approach
    {
        size_t junction = invalid;
        size_t group = invalid;
        Control control = Control::None;
        float setback = 0; // upstream from the trimmed end of the lane
        bool place = false;
        Vector3 pole, forward;
        std::vector<size_t> exits;
        Path adjusted;

        // Leave a view of the high signal head from the first stopped car.
        // Both the transverse paint and the bumper target use this station.
        float LineSetback() const { return setback + (group == invalid ? 0.8f : 2.4f); }
    };

    struct Crossing
    {
        size_t incoming, outgoing;
        float stop, clear; // distances along this driver's path
        float stopped = 0;
        bool committed = false;
        bool braking_for_amber = false;
        int direction = 0; // -1 left, +1 right

        bool MustStop(Control control, float distance, float speed, float dt, float hold)
        {
            if (control == Control::Amber)
            {
                // Once braking, don't change the decision as the gap closes.
                braking_for_amber |= speed < 0.5f || distance >= speed * speed / 6.0f + speed * 0.3f;
                return braking_for_amber;
            }
            braking_for_amber = false;
            if (control == Control::Stop)
            {
                if (distance < 0.6f && speed < 0.12f) stopped += dt;
                return stopped < hold;
            }
            return control == Control::Red;
        }
    };

    inline Control Signal(const world_systems::TrafficRules& rules, size_t group, double seconds)
    {
        // Opposing arms share green. Four offsets avoid island-wide waves of red.
        const double phase = rules.green + rules.amber + rules.clearance;
        const double t = std::fmod(seconds + phase * ((group / 2) * 0.5 + (group % 2)), 2.0 * phase);
        return t < rules.green ? Control::Green : t < rules.green + rules.amber ? Control::Amber : Control::Red;
    }

    inline Vector3 Flat(Vector3 v)
    {
        v.y = 0;
        return v.Normalized();
    }

    // A sign stands about 5 degrees off square, or its smooth face mirrors the headlamps back at the driver.
    // Positive turns the face to the right as the driver sees it, away from the road for a sign on the right.
    inline Vector3 OffSquare(const Vector3& forward, float way = 1.0f)
    {
        return (forward - Vector3(forward.z, 0, -forward.x) * (0.087f * way)).Normalized();
    }

    // The generated road deck rounds the corners between the separate
    // approach strips. Keep the post and its footing off those flares too.
    struct JunctionDeck
    {
        Vector3 center;
        float radius = 0;
        std::vector<Vector3> boundary;

        bool Covers(const Vector3& point) const
        {
            if (fabsf(center.y - point.y) > 3.0f || boundary.empty()) return false;
            bool inside = false;
            Vector3 a = boundary.back() - point;
            a.y = 0;
            for (const auto& vertex : boundary)
            {
                Vector3 b = vertex - point;
                b.y = 0;
                if ((a.z > 0) != (b.z > 0) && a.x + a.z * (b.x - a.x) / (a.z - b.z) > 0)
                    inside = !inside;
                const Vector3 segment = b - a;
                const float t = std::clamp(-a.Dot(segment) / std::max(0.00001f, segment.LengthSquared()), 0.0f, 1.0f);
                if ((a + segment * t).LengthSquared() < 0.5f * 0.5f) return true;
                a = b;
            }
            return inside;
        }
    };

    class TrafficPlan
    {
    public:
        std::vector<Approach> lanes;

        const Path& Lane(const Network& network, size_t index) const
        {
            const Path& adjusted = lanes[index].adjusted;
            return adjusted.points.empty() ? network.edges[index].lane : adjusted;
        }

        void Build(const Network& network, const world_systems::TrafficRules& rules, const std::vector<JunctionDeck>& decks = {})
        {
            const auto& nodes = network.nodes;
            const auto& edges = network.edges;
            lanes.assign(edges.size(), {});
            std::vector<bool> grouped(nodes.size());
            // A pair of spline cuts a few metres apart can represent one
            // intersection. Skip the tiny internal links for both signs and AI.
            for (size_t start = 0; start < nodes.size(); ++start)
            {
                if (grouped[start]) continue;
                std::vector<size_t> junction{start};
                grouped[start] = true;
                for (size_t i = 0; i < junction.size(); ++i)
                {
                    if (nodes[junction[i]].exits.size() < 2) continue;
                    for (size_t exit : nodes[junction[i]].exits)
                    {
                        const auto& edge = edges[exit];
                        if (grouped[edge.to] || nodes[edge.to].exits.size() < 2 || edge.lane.Length() > edge.width * 0.5f)
                            continue;
                        if (Vector3::DistanceSquared(nodes[start].position, nodes[edge.to].position) > edge.width * edge.width)
                            continue;
                        grouped[edge.to] = true;
                        junction.push_back(edge.to);
                    }
                }
                std::vector<size_t> arms;
                for (size_t node : junction)
                    for (size_t exit : nodes[node].exits)
                        if (junction.size() == 1 || std::find(junction.begin(), junction.end(), edges[exit].to) == junction.end())
                            arms.push_back(exit);
                Configure(network, rules, start, arms, decks);
            }

            // Peel dead branches in the direction of travel. Cars can still
            // leave cul-de-sacs, but will never plan a U-turn at the blind end.
            bool changed;
            do
            {
                changed = false;
                for (auto& lane : lanes)
                {
                    changed |= std::erase_if(lane.exits, [&](size_t exit) { return lanes[exit].exits.empty(); }) != 0;
                }
            } while (changed);
            for (size_t i = 0; i < edges.size(); ++i)
                if (!lanes[i].exits.empty()) lanes[i].adjusted = EaseHairpins(network, i);
        }

        // Bound the search even in a dense town. Pick a reachable destination
        // among the more distant settled lanes and keep its shortest route.
        // The vector is consumed from the back, one junction at a time.
        void Route(const Network& network, size_t start, uint32_t& seed, std::vector<size_t>& route) const
        {
            route.clear();
            if (lanes[start].exits.empty()) return;
            using Visit = std::pair<float, size_t>;
            std::priority_queue<Visit, std::vector<Visit>, std::greater<Visit>> open;
            std::vector<float> cost(lanes.size(), std::numeric_limits<float>::max());
            std::vector<size_t> parent(lanes.size(), invalid);
            std::vector<size_t> destinations;
            cost[start] = 0;
            open.emplace(0.0f, start);
            while (!open.empty() && destinations.size() < 96)
            {
                const auto [distance, index] = open.top();
                open.pop();
                if (distance > cost[index]) continue;
                if (index != start) destinations.push_back(index);
                if (distance > 1500.0f) continue;
                const auto& lane = network.edges[index].lane;
                const Vector3 from = lane.Sample(lane.Length()).tangent;
                for (size_t next : lanes[index].exits)
                {
                    const auto& to = network.edges[next].lane;
                    const float turn = 1.0f - from.Dot(to.Sample(0).tangent);
                    const float total = distance + to.Length() + 12.0f + turn * 35.0f;
                    if (total >= cost[next]) continue;
                    parent[next] = index;
                    cost[next] = total;
                    open.emplace(total, next);
                }
            }
            seed = seed * 1664525u + 1013904223u;
            if (destinations.empty()) // a closed spline with a single edge
            {
                route.push_back(start);
                return;
            }
            const size_t pool = (destinations.size() + 1) / 2;
            size_t goal = destinations[destinations.size() - 1 - ((seed >> 8) % pool)];
            for (; goal != start; goal = parent[goal]) route.push_back(goal);
        }

    private:
        // A constant lateral offset can fold the inner lane back on itself
        // around a hairpin. Ease towards the inside travel lane locally, with
        // the two original samples at each end retained for the junction.
        static Path EaseHairpins(const Network& network, size_t index)
        {
            const auto& edge = network.edges[index];
            const auto& lane = edge.lane.points;
            const auto& reverse = network.edges[edge.reverse].lane.points;
            const int count = static_cast<int>(lane.size());
            if (count < 5 || lane.size() != reverse.size()) return {};
            std::vector<float> weights;
            for (int k = 1; k < count; ++k)
            {
                const Vector3 step = lane[k] - lane[k - 1];
                if (fabsf(step.y) < 0.28f * step.Length() &&
                    (k == 1 || Flat(step).Dot(Flat(lane[k - 1] - lane[k - 2])) > 0.725f)) continue;
                if (weights.empty()) weights.resize(count);
                // Two metre samples, roughly 18 m to move across one lane.
                for (int q = std::max(2, k - 11); q <= std::min(count - 3, k + 11); ++q)
                {
                    const float t = std::clamp((fabsf(q - k + 0.5f) - 2.0f) / 9.0f, 0.0f, 1.0f);
                    weights[q] = std::max(weights[q], 1.0f - t * t * (3.0f - 2.0f * t));
                }
            }
            if (weights.empty()) return {};
            auto center = [&](int k) { return (lane[k] + reverse[count - 1 - k]) * 0.5f; };
            auto adjusted = lane;
            for (int k = 2; k < count - 2; ++k)
            {
                if (weights[k] == 0) continue;
                const Vector3 d = Flat(center(k + 2) - center(k - 2));
                const Vector3 target = center(k) + Vector3(d.z, 0, -d.x) * std::min(1.7f, road_cross_section::TrafficOffset(edge.width));
                adjusted[k] += (target - adjusted[k]) * weights[k];
            }
            Path result;
            result.Add(adjusted.front());
            for (int k = 1; k < count - 1; ++k)
            {
                const Vector3 a = adjusted[k] - adjusted[k - 1], b = adjusted[k + 1] - adjusted[k];
                if (Flat(a).Dot(Flat(b)) < 0.86f)
                {
                    const float cut = 0.3f * std::min(a.Length(), b.Length());
                    result.Add(adjusted[k] - a.Normalized() * cut);
                    result.Add(adjusted[k] + b.Normalized() * cut);
                }
                else result.Add(adjusted[k]);
            }
            result.Add(adjusted.back());
            return result;
        }

        void Configure(const Network& network, const world_systems::TrafficRules& rules, size_t node,
            const std::vector<size_t>& arms, const std::vector<JunctionDeck>& decks)
        {
            const auto& edges = network.edges;
            const size_t count = arms.size();
            if (count < 2) return;
            std::vector<Vector3> directions;
            int arterials = 0;
            bool regular = count == 3 || count == 4;
            float widest = 0;
            for (size_t id : arms)
            {
                const Edge& edge = edges[id];
                const auto& path = edge.lane;
                const auto dir = Flat(path.Sample(6).position - path.points.front());
                for (const Vector3& other : directions)
                    if (dir.Dot(other) > 0.7071f) regular = false;
                directions.push_back(dir);
                widest = std::max(widest, edge.width);
                if (edge.width >= rules.arterial_width) ++arterials;
                if (path.Length() < rules.minimum_arm) regular = false;
            }

            // Prefer a wide, continuous through road, then the straightest
            // pair. Only pair opposing approaches in the same signal phase.
            size_t a = 0, b = 1;
            float best = -1000;
            for (size_t i = 0; i < count; ++i)
            for (size_t j = i + 1; j < count; ++j)
            {
                const auto& first = edges[arms[i]];
                const auto& second = edges[arms[j]];
                const float score = std::min(first.width, second.width) - 8 * directions[i].Dot(directions[j])
                    + (first.road == second.road ? 1.0f : 0.0f);
                if (score > best) { best = score; a = i; b = j; }
            }
            regular &= directions[a].Dot(directions[b]) < -0.75f;
            if (count == 4)
            {
                size_t c = 0;
                while (c == a || c == b) ++c;
                regular &= directions[c].Dot(directions[6 - a - b - c]) < -0.75f;
            }
            const bool signals = regular && arterials >= (count == 3 ? rules.signal_t : rules.signal_cross);
            std::vector<const JunctionDeck*> nearby;
            for (const auto& deck : decks)
            {
                const float range = deck.radius + 2 * widest + 26.0f;
                if ((deck.center - network.nodes[node].position).LengthSquared() <= range * range) nearby.push_back(&deck);
            }
            for (size_t i = 0; i < count; ++i)
            {
                const size_t incoming = edges[arms[i]].reverse;
                const Edge& entry = edges[incoming];
                const Path& lane = entry.lane;
                const Pose end = lane.Sample(lane.Length());
                Approach& plan = lanes[incoming];
                for (size_t j = 0; j < count; ++j)
                {
                    if (i == j) continue;
                    const Pose exit = edges[arms[j]].lane.Sample(0);
                    const Vector3 bisector = (end.tangent + exit.tangent).Normalized();
                    // Reject a connector that doubles back, or has less than
                    // a compact car's turning chord along its bisector.
                    const float chord = 3.8f * (end.tangent - exit.tangent).Length();
                    const Vector3 span = exit.position - end.position;
                    if (end.tangent.Dot(exit.tangent) > -0.8f && span.Dot(bisector) >= chord &&
                        span.Dot(bisector) > 0.9f * span.Length())
                        plan.exits.push_back(arms[j]);
                }
                if (count == 2)
                {
                    // A mandatory arrow belongs only on a genuine elbow with
                    // one legal continuation, never on an arbitrary AI route.
                    if (rules.directory.empty() || plan.exits.empty() || lane.Length() < 12.0f ||
                        fabsf(directions[0].Dot(directions[1])) > 0.42f) continue;
                    plan.control = (-directions[i]).Cross(directions[1 - i]).y > 0 ? Control::Right : Control::Left;
                }
                else
                {
                    plan.junction = node;
                    const bool through = i == a || i == b;
                    if (rules.directory.empty()) plan.control = Control::Priority;
                    else if (signals)
                    {
                        plan.control = Control::Red;
                        plan.group = 2 * (node % 4) + (through ? 0 : 1);
                    }
                    else if (through) plan.control = Control::Priority;
                    else plan.control = widest >= rules.arterial_width || !regular ? Control::Stop : Control::Yield;
                }

                // At skewed junctions, especially a narrow feeder into a wide
                // road, the trimmed lane can end *inside* the crossing road.
                // Walk the shoulder upstream until both post and nose are clear.
                const float offset = entry.width * 0.5f + 0.85f - road_cross_section::TrafficOffset(entry.width);
                const float limit = std::min(lane.Length() * 0.55f, 24.0f);
                for (float setback = std::min(limit, count == 2 ? 8.0f : 1.0f); ; setback = std::min(limit, setback + 1.0f))
                {
                    const Pose pose = lane.Sample(lane.Length() - setback);
                    plan.forward = Flat(pose.tangent);
                    plan.pole = pose.position + Vector3(plan.forward.z, 0, -plan.forward.x) * offset;
                    plan.setback = setback;
                    bool clear = std::none_of(nearby.begin(), nearby.end(), [&](const JunctionDeck* deck) { return deck->Covers(plan.pole); });
                    for (size_t j = 0; j < count && clear; ++j)
                    {
                        if (i == j) continue;
                        const auto& arm = edges[arms[j]];
                        // Reconstruct the centre of the actual curved pavement
                        // from the paired lanes, including the trimmed ends.
                        const auto& points = arm.lane.points;
                        const auto& opposite = edges[arm.reverse].lane.points;
                        const size_t samples = std::min(points.size(), opposite.size());
                        Vector3 start = network.nodes[arm.from].position;
                        const float radius = arm.width * 0.5f + 1.0f;
                        for (size_t k = 0; k <= samples && k < 32 && clear; ++k)
                        {
                            const Vector3 finish = k == samples ? network.nodes[arm.to].position :
                                (points[k] + opposite[opposite.size() - 1 - k]) * 0.5f;
                            const Vector3 segment = finish - start;
                            for (const Vector3& point : {pose.position, plan.pole})
                            {
                                const Vector3 delta = point - start;
                                const float t = std::clamp(delta.Dot(segment) / std::max(0.00001f, segment.LengthSquared()), 0.0f, 1.0f);
                                if ((delta - segment * t).LengthSquared() < radius * radius) clear = false;
                            }
                            start = finish;
                        }
                    }
                    if (clear || setback == limit)
                    {
                        plan.place = clear;
                        if (!clear && plan.control == Control::Stop) plan.control = Control::Yield;
                        break;
                    }
                }
            }
            // Never leave a junction with only some of its signal heads.
            if (signals && std::any_of(arms.begin(), arms.end(), [&](size_t arm) { return !lanes[edges[arm].reverse].place; }))
            {
                for (size_t i = 0; i < count; ++i)
                {
                    Approach& plan = lanes[edges[arms[i]].reverse];
                    plan.group = invalid;
                    plan.control = i == a || i == b ? Control::Priority : plan.place ? Control::Stop : Control::Yield;
                }
            }
        }
    };
}
