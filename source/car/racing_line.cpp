/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "racing_line.h"
#include "../world/entity.h"
#include "../world/world.h"
#include "../world/components/physics.h"
#include "../world/components/render.h"
#include "../world/components/spline.h"

using namespace std;
using namespace spartan::math;

namespace spartan
{
    namespace
    {
        constexpr float point_spacing    = 2.0f; // meters between racing line points
        constexpr float curvature_reach  = 4.0f; // meters on each side the curvature is measured over (tight enough for hairpins)
        constexpr float corner_threshold = 0.0045f; // rad/m (~220m radius) above which a segment counts as a corner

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
    }

    shared_ptr<RacingLine> RacingLine::Build(Entity* spline_entity, float edge_margin)
    {
        Spline* spline = spline_entity ? spline_entity->GetComponent<Spline>() : nullptr;
        if (!spline || spline->GetControlPointCount() < 3)
        {
            SP_LOG_ERROR("racing_line: '%s' needs a spline road with at least three control points", spline_entity ? spline_entity->GetObjectName().c_str() : "null");
            return nullptr;
        }

        // the generated deck is what the wheels touch, control points can sit off a road that conforms to terrain
        vector<Vector3> dense;
        vector<float> dense_t;
        vector<float> dense_banking;
        const vector<SplineFrame>& frames = spline->GetRoadFrames();
        if (frames.size() >= 3)
        {
            const Matrix world_matrix = spline_entity->GetMatrix();
            const Quaternion world_rotation = spline_entity->GetRotation();
            for (const SplineFrame& frame : frames)
            {
                dense.push_back(world_matrix * frame.position);
                dense_t.push_back(frame.t);
                const Vector3 world_right = world_rotation * frame.right;
                dense_banking.push_back(clamp(-world_right.y, -0.45f, 0.45f));
            }
        }
        else
        {
            const float length   = spline->GetLength(20);
            const uint32_t count = clamp(static_cast<uint32_t>(length / 0.5f), 16u, 200000u);
            for (uint32_t i = 0; i <= count; i++)
            {
                const float t = static_cast<float>(i) / static_cast<float>(count);
                dense.push_back(spline->GetPoint(t));
                dense_t.push_back(t);
                dense_banking.push_back(0.0f);
            }
        }

        if (!spline->GetClosedLoop())
        {
            vector<Sample> samples;
            samples.reserve(dense.size());
            for (size_t i = 0; i < dense.size(); ++i)
            {
                const float half_width = (spline->GetRoadWidth() + (spline->GetRoadWidthEnd() - spline->GetRoadWidth()) * dense_t[i]) * 0.5f;
                samples.push_back({dense[i], half_width, half_width, half_width});
            }
            return BuildRoute(samples, {spline_entity->GetObjectId()}, edge_margin);
        }

        // a closed loop repeats its first point at the end
        while (dense.size() > 3 && Vector3::Distance(dense.back(), dense.front()) < 0.25f)
        {
            dense.pop_back();
            dense_t.pop_back();
            dense_banking.pop_back();
        }

        // resample the closed polyline to even spacing so indices are meters
        float total = 0.0f;
        vector<float> dense_distance(dense.size() + 1, 0.0f);
        for (size_t i = 0; i < dense.size(); i++)
        {
            total                 += Vector3::Distance(dense[i], dense[(i + 1) % dense.size()]);
            dense_distance[i + 1]  = total;
        }
        const size_t count = static_cast<size_t>(total / point_spacing);
        if (count < 32)
        {
            SP_LOG_ERROR("racing_line: '%s' is too short (%.0f m)", spline_entity->GetObjectName().c_str(), total);
            return nullptr;
        }
        const float spacing = total / static_cast<float>(count);

        shared_ptr<RacingLine> line = make_shared<RacingLine>();
        line->m_road_entity_ids.push_back(spline_entity->GetObjectId());
        line->m_points.resize(count);

        const float width_start = spline->GetRoadWidth();
        const float width_end   = spline->GetRoadWidthEnd();
        size_t segment          = 0;
        for (size_t i = 0; i < count; i++)
        {
            const float distance = spacing * static_cast<float>(i);
            while (segment + 1 < dense.size() && dense_distance[segment + 1] < distance)
            {
                segment++;
            }
            const float span     = max(dense_distance[segment + 1] - dense_distance[segment], 1e-4f);
            const float fraction = (distance - dense_distance[segment]) / span;
            const size_t next    = (segment + 1) % dense.size();
            const float t        = dense_t[segment] + ((next == 0 ? 1.0f : dense_t[next]) - dense_t[segment]) * fraction;

            Point& point     = line->m_points[i];
            point.center     = Vector3::Lerp(dense[segment], dense[next], fraction);
            point.half_width = (width_start + (width_end - width_start) * clamp(t, 0.0f, 1.0f)) * 0.5f;
            point.room_left  = point.half_width;
            point.room_right = point.half_width;
            point.banking    = dense_banking[segment] + (dense_banking[next] - dense_banking[segment]) * fraction;
        }

        // Scan static trackside obstacles from World entities (works regardless of PhysX distance streaming)
        // so both the racing line and overtaking corridors smoothly clear gantry pillars, barriers, and walls.
        {
            struct ObstacleBox
            {
                Vector3 bmin;
                Vector3 bmax;
                Vector3 center;
                float radius_xz = 0.0f;
            };
            vector<ObstacleBox> obstacles;
            for (Entity* entity : World::GetEntities())
            {
                if (!entity || !entity->IsActive() || entity == spline_entity)
                {
                    continue;
                }
                Physics* phys = entity->GetComponent<Physics>();
                if (!phys || !phys->IsStatic() || entity->GetComponent<Spline>())
                {
                    continue;
                }
                Render* render = entity->GetComponent<Render>();
                if (!render)
                {
                    continue;
                }
                const BoundingBox& box = render->GetBoundingBox();
                const Vector3 size     = box.GetSize();
                // Ignore ground/terrain sheets, flat strips, and huge enclosures; keep solid trackside props/pillars/walls
                if (!isfinite(size.x) || !isfinite(size.y) || !isfinite(size.z) || size.y < 0.25f || size.x > 45.0f || size.z > 45.0f)
                {
                    continue;
                }
                ObstacleBox ob;
                ob.bmin      = box.GetMin();
                ob.bmax      = box.GetMax();
                ob.center    = box.GetCenter();
                ob.radius_xz = 0.5f * sqrtf(size.x * size.x + size.z * size.z);
                obstacles.push_back(ob);
            }

            vector<float> clear_left(count, 0.0f);
            vector<float> clear_right(count, 0.0f);
            uint32_t trimmed_points = 0;
            for (size_t i = 0; i < count; i++)
            {
                const Point& prev = line->m_points[line->Wrap(static_cast<int64_t>(i) - 1)];
                const Point& next = line->m_points[line->Wrap(static_cast<int64_t>(i) + 1)];
                const Vector3 dir = planar_direction(next.center - prev.center);
                const Vector3 rgt = Vector3::Up.Cross(dir);
                const Vector3 pt  = line->m_points[i].center;
                float rl          = line->m_points[i].room_left;
                float rr          = line->m_points[i].room_right;
                const float max_reach = max(rl, rr) + 2.0f;

                for (const ObstacleBox& ob : obstacles)
                {
                    // Vertical overlap with a car body [0.15 m .. 2.3 m above road]
                    if (ob.bmax.y < pt.y + 0.15f || ob.bmin.y > pt.y + 2.30f)
                    {
                        continue;
                    }
                    const float dx = ob.center.x - pt.x;
                    const float dz = ob.center.z - pt.z;
                    const float dist_limit = max_reach + ob.radius_xz;
                    if (dx * dx + dz * dz > dist_limit * dist_limit)
                    {
                        continue;
                    }

                    // Project the 4 XZ corners of the obstacle into point i's local (along, lateral) frame
                    float min_along = 1e9f, max_along = -1e9f;
                    float min_lat   = 1e9f, max_lat   = -1e9f;
                    const float xs[2] = { ob.bmin.x, ob.bmax.x };
                    const float zs[2] = { ob.bmin.z, ob.bmax.z };
                    for (int xi = 0; xi < 2; ++xi)
                    {
                        for (int zi = 0; zi < 2; ++zi)
                        {
                            const Vector3 d(xs[xi] - pt.x, 0.0f, zs[zi] - pt.z);
                            const float a = d.Dot(dir);
                            const float l = d.Dot(rgt);
                            min_along = min(min_along, a);
                            max_along = max(max_along, a);
                            min_lat   = min(min_lat, l);
                            max_lat   = max(max_lat, l);
                        }
                    }
                    if (max_along < -1.8f || min_along > 1.8f)
                    {
                        continue;
                    }
                    // Trim whichever side of the road the obstacle intrudes from
                    const float center_lat = 0.5f * (min_lat + max_lat);
                    if (center_lat > 1.0f && min_lat < rr)
                    {
                        rr = min(rr, max(min_lat - 0.85f, 2.5f));
                    }
                    else if (center_lat < -1.0f && max_lat > -rl)
                    {
                        rl = min(rl, max(-max_lat - 0.85f, 2.5f));
                    }
                }
                if (rl < line->m_points[i].room_left - 0.05f || rr < line->m_points[i].room_right - 0.05f)
                {
                    trimmed_points++;
                }
                clear_left[i]  = rl;
                clear_right[i] = rr;
            }
            // Propagate local pinch points smoothly over +/-18 m so high-speed lines bend cleanly around pillars
            const int64_t pad = 9;
            for (size_t i = 0; i < count; i++)
            {
                float rl = clear_left[i];
                float rr = clear_right[i];
                for (int64_t d = -pad; d <= pad; d++)
                {
                    if (d == 0)
                    {
                        continue;
                    }
                    const size_t j    = line->Wrap(static_cast<int64_t>(i) + d);
                    const float blend = static_cast<float>(llabs(d)) / static_cast<float>(pad + 1);
                    rl = min(rl, clear_left[j]  + (line->m_points[i].half_width - clear_left[j])  * blend * blend);
                    rr = min(rr, clear_right[j] + (line->m_points[i].half_width - clear_right[j]) * blend * blend);
                }
                line->m_points[i].room_left  = rl;
                line->m_points[i].room_right = rr;
            }
            if (trimmed_points > 0)
            {
                SP_LOG_INFO("racing_line: trimmed %u trackside clearance points from %zu static obstacles", trimmed_points, obstacles.size());
            }
        }

        // Preserve kerb and trackside gantry/barrier clearance on closed circuits.
        line->Finish(max(edge_margin, 2.8f));
        SP_LOG_INFO("racing_line: '%s' %.0f m, %zu points", spline_entity->GetObjectName().c_str(), line->m_length, count);
        return line;
    }

    shared_ptr<RacingLine> RacingLine::BuildRoute(const vector<Sample>& samples, const vector<uint64_t>& roads, float edge_margin, bool closed, bool traffic)
    {
        if (samples.size() < 2)
        {
            SP_LOG_ERROR("racing_line: a route needs at least two points");
            return nullptr;
        }

        float total = 0.0f;
        vector<float> distances(samples.size(), 0.0f);
        for (size_t i = 1; i < samples.size(); i++)
        {
            total        += Vector3::Distance(samples[i - 1].center, samples[i].center);
            distances[i]  = total;
        }
        const size_t count = static_cast<size_t>(total / point_spacing) + 1;
        if (count < 8)
        {
            SP_LOG_ERROR("racing_line: the route is too short (%.0f m)", total);
            return nullptr;
        }
        const float spacing = total / static_cast<float>(count - 1);

        shared_ptr<RacingLine> line = make_shared<RacingLine>();
        line->m_closed              = closed;
        line->m_has_traffic         = traffic;
        line->m_road_entity_ids     = roads;
        line->m_points.resize(count - (closed ? 1 : 0));
        size_t segment = 0;
        for (size_t i = 0; i < line->m_points.size(); i++)
        {
            const float distance = spacing * static_cast<float>(i);
            while (segment + 2 < samples.size() && distances[segment + 1] < distance)
            {
                segment++;
            }
            const float span     = max(distances[segment + 1] - distances[segment], 1e-4f);
            const float fraction = clamp((distance - distances[segment]) / span, 0.0f, 1.0f);
            const Sample& a      = samples[segment];
            const Sample& b      = samples[segment + 1];
            Point& point         = line->m_points[i];
            point.center         = Vector3::Lerp(a.center, b.center, fraction);
            point.half_width     = a.half_width + (b.half_width - a.half_width) * fraction;
            point.room_left      = max(a.room_left + (b.room_left - a.room_left) * fraction, point.half_width);
            point.room_right     = max(a.room_right + (b.room_right - a.room_right) * fraction, point.half_width);
        }

        line->Finish(edge_margin);
        SP_LOG_INFO("racing_line: route %.0f m, %zu points, %zu roads", line->m_length, count, roads.size());
        return line;
    }

    void RacingLine::Finish(float edge_margin)
    {
        for (size_t i = 0; i < m_points.size(); i++)
        {
            const Vector3 tangent = planar_direction(m_points[Wrap(static_cast<int64_t>(i) + 1)].center - m_points[Wrap(static_cast<int64_t>(i) - 1)].center);
            m_points[i].right     = Vector3::Up.Cross(tangent);
        }
        BuildLine(edge_margin);
    }

    void RacingLine::BuildLine(float edge_margin)
    {
        const size_t count = m_points.size();
        for (Point& point : m_points)
        {
            point.offset = 0.0f;
            point.position = point.center;
        }

        // A live course follows the home lane. At sharp junctions leave
        // extra room for the front and rear corners as the chassis rotates.
        // Only the passing planner can borrow the rest of the road.
        vector<float> margins(count, edge_margin);
        if (m_has_traffic)
        {
            for (size_t i = 0; i < count; ++i)
            {
                const Vector3& before = m_points[Wrap(static_cast<int64_t>(i) - 1)].right;
                const Vector3& after  = m_points[Wrap(static_cast<int64_t>(i) + 1)].right;
                margins[i] += min(0.75f, 1.6f * (after - before).Length());
            }
        }

        // A race from one place to another deserves the same line as a circuit.
        // Its two ends stay where they were asked for.
        if (m_closed || !m_has_traffic)
        {
            const size_t first = m_closed ? 0 : 1;
            const size_t last  = m_closed ? count : count - 1;
            // Long roads settle in fewer sweeps, the coarse stencils have done most of the work.
            const uint32_t sweeps = static_cast<uint32_t>(clamp<size_t>(250000 / count, 30, 100));

            // Minimize integrated squared curvature, not path length. The latter
            // hugs the inside of bends instead of opening the entry and exit.
            auto bending = [](const Vector3& a, const Vector3& b, const Vector3& c)
            {
                const Vector3 ab = planar(b - a), bc = planar(c - b), ac = planar(c - a);
                const double ab2 = ab.LengthSquared(), bc2 = bc.LengthSquared(), ac2 = ac.LengthSquared();
                const double cross = ab.Cross(bc).y;
                return 4.0 * cross * cross / max(ab2 * bc2 * ac2, 1e-12) * (sqrt(ab2) + sqrt(bc2)) * 0.5;
            };

            // Compute centerline curvature & straight-ahead length so exits onto long straights get late-apex priority.
            vector<double> exit_weight(count, 1.0);
            {
                vector<float> center_curv(count, 0.0f);
                const int64_t r = max(static_cast<int64_t>(curvature_reach / point_spacing), int64_t(1));
                for (size_t i = 0; i < count; i++)
                {
                    const Vector3 a = planar(m_points[Wrap(static_cast<int64_t>(i) - r)].center);
                    const Vector3 b = planar(m_points[i].center);
                    const Vector3 c = planar(m_points[Wrap(static_cast<int64_t>(i) + r)].center);
                    const float ab = Vector3::Distance(a, b), bc = Vector3::Distance(b, c), ac = Vector3::Distance(a, c);
                    center_curv[i] = ab * bc * ac > 1e-6f ? fabsf(2.0f * (b - a).Cross(c - b).y / (ab * bc * ac)) : 0.0f;
                }
                for (size_t i = 0; i < count; i++)
                {
                    // Measure how long of a straight starts just downstream of point i
                    float straight_m = 0.0f;
                    for (int64_t step_i = 1; step_i <= 120; ++step_i)
                    {
                        const size_t idx = Wrap(static_cast<int64_t>(i) + step_i);
                        if (center_curv[idx] > corner_threshold)
                        {
                            break;
                        }
                        straight_m += point_spacing;
                    }
                    // If exiting a corner onto a long straight, weight exit straightness higher -> pulls apex slightly later
                    const float upstream_curv = center_curv[Wrap(static_cast<int64_t>(i) - 6)];
                    if (upstream_curv > corner_threshold && straight_m > 35.0f)
                    {
                        const double bonus = clamp((straight_m - 35.0) / 140.0, 0.0, 1.0);
                        exit_weight[i] = 1.0 + 0.55 * bonus;
                    }
                }
            }

            // Wide stencils plan the whole corner; progressively smaller ones
            // refine transitions. All work happens once when the road changes.
            for (int64_t reach : {64, 32, 16, 8, 4, 2, 1})
            {
                if (reach * 4 >= static_cast<int64_t>(count))
                {
                    continue;
                }
                for (uint32_t iteration = 0; iteration < sweeps; ++iteration)
                {
                    float largest_move = 0.0f;
                    for (size_t order = first; order < last; ++order)
                    {
                        const size_t i = iteration % 2 ? count - 1 - order : order;
                        Point& point = m_points[i];
                        const size_t idx_b = Wrap(static_cast<int64_t>(i) - reach);
                        const size_t idx_d = Wrap(static_cast<int64_t>(i) + reach);
                        const Vector3 a = m_points[Wrap(static_cast<int64_t>(i) - reach * 2)].position;
                        const Vector3 b = m_points[idx_b].position;
                        const Vector3 d = m_points[idx_d].position;
                        const Vector3 e = m_points[Wrap(static_cast<int64_t>(i) + reach * 2)].position;
                        const double wb = exit_weight[idx_b];
                        const double wc = exit_weight[i];
                        const double wd = exit_weight[idx_d];
                        auto cost = [&](float offset)
                        {
                            const Vector3 c = point.center + point.right * offset;
                            return wb * bending(a, b, c) + wc * bending(b, c, d) + wd * bending(c, d, e);
                        };
                        constexpr float probe = 0.25f;
                        const double current = cost(point.offset);
                        const double lower = cost(point.offset - probe), upper = cost(point.offset + probe);
                        const double gradient = (upper - lower) / (2.0 * probe);
                        const double hessian = (upper - 2.0 * current + lower) / (probe * probe);
                        float step = hessian > 1e-12 ? static_cast<float>(-gradient / hessian) : (gradient > 0 ? -probe : probe);
                        step = clamp(step, -1.0f, 1.0f);
                        const float min_off = -max((m_has_traffic ? point.half_width : point.room_left) - margins[i], 0.0f);
                        const float max_off = max((m_has_traffic ? point.half_width : point.room_right) - margins[i], 0.0f);
                        for (int trial = 0; trial < 6; ++trial)
                        {
                            const float candidate = clamp(point.offset + step, min_off, max_off);
                            if (cost(candidate) < current)
                            {
                                largest_move = max(largest_move, fabsf(candidate - point.offset));
                                point.offset = candidate;
                                point.position = point.center + point.right * point.offset;
                                break;
                            }
                            step *= 0.5f;
                        }
                    }
                    if (largest_move < 0.0001f)
                    {
                        break;
                    }
                }
            }
        }
        else
        {
            const int64_t reaches[] = { 64, 32, 16, 8, 4, 2, 1 };
            for (int64_t reach : reaches)
            {
                if (reach * 4 > static_cast<int64_t>(count))
                {
                    continue;
                }
                for (uint32_t iteration = 0; iteration < 100; iteration++)
                {
                    // an open line keeps its start and finish where they were asked for
                    const size_t first = m_closed ? 0 : 1;
                    const size_t last  = m_closed ? count : count - 1;
                    for (size_t i = first; i < last; i++)
                    {
                        Point& point         = m_points[i];
                        const Vector3& back  = m_points[Wrap(static_cast<int64_t>(i) - reach)].position;
                        const Vector3& ahead = m_points[Wrap(static_cast<int64_t>(i) + reach)].position;
                        const Vector3 chord  = (back + ahead) * 0.5f;
                        const float margin   = max(point.half_width - margins[i], 0.0f);
                        const float pull     = planar(chord - point.position).Dot(point.right);
                        point.offset         = clamp(point.offset + pull * 0.6f, -margin, margin);
                        point.position       = point.center + point.right * point.offset;
                    }
                }
            }
        }

        float distance = 0.0f;
        for (size_t i = 0; i < count; i++)
        {
            Point& point       = m_points[i];
            const Point& next  = m_points[Wrap(static_cast<int64_t>(i) + 1)];
            const Point& prev  = m_points[Wrap(static_cast<int64_t>(i) - 1)];
            point.distance     = distance;
            point.step         = Vector3::Distance(point.position, next.position);
            point.line_right   = Vector3::Up.Cross(planar_direction(next.position - prev.position));
            point.segment      = planar(next.position - point.position);
            point.inverse_segment_length_squared = 1.0f / max(point.segment.LengthSquared(), 1e-6f);
            point.direction    = !m_closed && i + 2 >= count
                ? planar_direction(point.position - m_points[Wrap(static_cast<int64_t>(i) - 2)].position)
                : planar_direction(m_points[Wrap(static_cast<int64_t>(i) + 2)].position - point.position);
            const float dy     = next.position.y - prev.position.y;
            const float ds     = max(Vector3::Distance(next.position, prev.position), 0.1f);
            point.grade        = clamp(dy / ds, -0.5f, 0.5f);
            distance          += point.step;
        }
        m_length = distance;

        // signed curvature through three points, positive when the line bends right
        const int64_t reach = max(static_cast<int64_t>(curvature_reach / point_spacing), int64_t(1));
        vector<float> curvature(count, 0.0f);
        for (size_t i = 0; i < count; i++)
        {
            const Vector3 a  = planar(m_points[Wrap(static_cast<int64_t>(i) - reach)].position);
            const Vector3 b  = planar(m_points[i].position);
            const Vector3 c  = planar(m_points[Wrap(static_cast<int64_t>(i) + reach)].position);
            const float ab   = Vector3::Distance(a, b);
            const float bc   = Vector3::Distance(b, c);
            const float ac   = Vector3::Distance(a, c);
            const float turn = (b - a).Cross(c - b).y;
            curvature[i]     = ab * bc * ac > 1e-6f ? 2.0f * turn / (ab * bc * ac) : 0.0f;
        }
        for (size_t i = 0; i < count; i++)
        {
            const float c_prev = curvature[Wrap(static_cast<int64_t>(i) - 1)];
            const float c_here = curvature[i];
            const float c_next = curvature[Wrap(static_cast<int64_t>(i) + 1)];
            m_points[i].curvature = 0.25f * c_prev + 0.5f * c_here + 0.25f * c_next;
        }

        // Peak signed curvature over +-2 points (+-4 m) preserves sharp hairpins & chicanes for speed planning
        for (size_t i = 0; i < count; i++)
        {
            float peak = m_points[i].curvature;
            for (int64_t k = -2; k <= 2; k++)
            {
                const float c = m_points[Wrap(static_cast<int64_t>(i) + k)].curvature;
                if (fabsf(c) > fabsf(peak))
                {
                    peak = c;
                }
            }
            m_points[i].peak_curvature = peak;
            m_points[i].in_corner      = fabsf(peak) >= corner_threshold;
        }

        // Precompute straight_ahead, corner_distance and upcoming corner_direction for DRS & overtaking racecraft
        const int64_t max_scan = static_cast<int64_t>(min<size_t>(count, 200u));
        for (size_t i = 0; i < count; i++)
        {
            Point& point = m_points[i];
            if (point.in_corner)
            {
                point.straight_ahead   = 0.0f;
                point.corner_distance  = 0.0f;
                point.corner_direction = point.peak_curvature >= 0.0f ? 1.0f : -1.0f;
            }
            else
            {
                float ahead = 0.0f;
                float dir   = 0.0f;
                for (int64_t k = 1; k < max_scan; k++)
                {
                    const size_t idx = Wrap(static_cast<int64_t>(i) + k);
                    ahead += m_points[Wrap(static_cast<int64_t>(i) + k - 1)].step;
                    if (m_points[idx].in_corner)
                    {
                        dir = m_points[idx].peak_curvature >= 0.0f ? 1.0f : -1.0f;
                        break;
                    }
                    if (!m_closed && idx + 1 >= count)
                    {
                        break;
                    }
                }
                point.straight_ahead   = ahead;
                point.corner_distance  = ahead;
                point.corner_direction = dir;
            }
        }
    }

    size_t RacingLine::Wrap(int64_t index) const
    {
        const int64_t count = static_cast<int64_t>(m_points.size());
        if (!m_closed)
        {
            return static_cast<size_t>(clamp(index, int64_t(0), count - 1));
        }
        return static_cast<size_t>(((index % count) + count) % count);
    }

    size_t RacingLine::IndexAt(float distance, float& fraction) const
    {
        if (m_closed)
        {
            distance = fmodf(distance, m_length);
            if (distance < 0.0f)
            {
                distance += m_length;
            }
        }
        else
        {
            distance = clamp(distance, 0.0f, m_length);
        }
        const auto it  = upper_bound(m_points.begin(), m_points.end(), distance, [](float value, const Point& point) { return value < point.distance; });
        const size_t i = it == m_points.begin() ? 0 : static_cast<size_t>(it - m_points.begin()) - 1;
        fraction       = clamp((distance - m_points[i].distance) / max(m_points[i].step, 1e-4f), 0.0f, 1.0f);
        return i;
    }

    float RacingLine::CurvatureAt(float distance) const
    {
        float fraction = 0.0f;
        const size_t i = IndexAt(distance, fraction);
        return m_points[i].curvature + (m_points[Wrap(static_cast<int64_t>(i) + 1)].curvature - m_points[i].curvature) * fraction;
    }

    float RacingLine::PeakCurvatureAt(float distance) const
    {
        float fraction = 0.0f;
        const size_t i = IndexAt(distance, fraction);
        return m_points[i].peak_curvature + (m_points[Wrap(static_cast<int64_t>(i) + 1)].peak_curvature - m_points[i].peak_curvature) * fraction;
    }

    float RacingLine::GradeAt(float distance) const
    {
        float fraction = 0.0f;
        const size_t i = IndexAt(distance, fraction);
        return m_points[i].grade + (m_points[Wrap(static_cast<int64_t>(i) + 1)].grade - m_points[i].grade) * fraction;
    }

    float RacingLine::BankingAt(float distance) const
    {
        float fraction = 0.0f;
        const size_t i = IndexAt(distance, fraction);
        return m_points[i].banking + (m_points[Wrap(static_cast<int64_t>(i) + 1)].banking - m_points[i].banking) * fraction;
    }

    Vector3 RacingLine::DirectionAt(size_t index) const
    {
        return m_points[index].direction;
    }

    RacingLine::Projection RacingLine::Project(const Vector3& position, size_t hint, bool full_search) const
    {
        const int64_t count = static_cast<int64_t>(m_points.size());
        int64_t from        = full_search ? 0 : static_cast<int64_t>(hint) - 8;
        int64_t to          = full_search ? count : static_cast<int64_t>(hint) + 60;
        if (!m_closed)
        {
            from = max(from, int64_t(0));
            to   = min(to, count - 1);
        }
        const Vector3 p     = planar(position);

        float best_distance = numeric_limits<float>::max();
        size_t best_index   = Wrap(static_cast<int64_t>(hint));
        float best_t        = 0.0f;
        for (int64_t j = from; j < to; j++)
        {
            const size_t i       = Wrap(j);
            const Vector3 a      = planar(m_points[i].position);
            const Vector3& ab    = m_points[i].segment;
            const float t        = clamp((p - a).Dot(ab) * m_points[i].inverse_segment_length_squared, 0.0f, 1.0f);
            const float distance = (a + ab * t - p).LengthSquared();
            if (distance < best_distance)
            {
                best_distance = distance;
                best_index    = i;
                best_t        = t;
            }
        }

        const Point& point = m_points[best_index];
        Projection projection;
        projection.index         = best_index;
        projection.distance      = point.distance + point.step * best_t;
        const Point& next        = m_points[Wrap(static_cast<int64_t>(best_index) + 1)];
        const float t            = m_has_traffic ? best_t : 0.0f;
        projection.line_error    = (position - Vector3::Lerp(point.position, next.position, t)).Dot(point.line_right);
        projection.center_offset = (position - Vector3::Lerp(point.center, next.center, t)).Dot(point.right);
        return projection;
    }

    void RacingLine::KeepCollisionLoaded() const
    {
        // the road mesh rebuilds its physics component on edits, so this is asked again every frame
        for (uint64_t id : m_road_entity_ids)
        {
            Entity* entity = World::GetEntityById(id);
            if (Physics* physics = entity ? entity->GetComponent<Physics>() : nullptr; physics && physics->GetDistanceStreaming())
            {
                physics->SetDistanceStreaming(false);
            }
        }
    }

    void RacingLine::RestoreCollisionStreaming() const
    {
        for (uint64_t id : m_road_entity_ids)
        {
            Entity* entity = World::GetEntityById(id);
            if (Physics* physics = entity ? entity->GetComponent<Physics>() : nullptr; physics && !physics->GetDistanceStreaming())
            {
                physics->SetDistanceStreaming(true);
            }
        }
    }
}
