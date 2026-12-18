/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../math/vector3.h"
#include <array>
#include <vector>

namespace spartan::steering_grip
{
    // In the rotating wheel frame X points left, Y is twelve o'clock and
    // Z points towards the driver. Depth is relative to the nominal rim.
    struct RimContact
    {
        float radius;
        float depth;
        float tube;
        float slope;     // radial change per metre along the circular tangent
        float curvature; // inverse local bend radius, zero on a straight grip
    };

    class SteeringRim
    {
        static constexpr int count = 144;
        static constexpr float step = math::pi_2 / count;
        std::array<RimContact, count> samples = {};
        bool valid = false;

        // A radial plane cuts a triangle in a line segment. Keep the cuts
        // from all materials together: a seam often runs down the grip.
        struct Point { float r, z; };
        struct Cut { Point a, b; };

        static bool measure(const std::vector<Cut>& cuts, float radius, float tube, RimContact& out)
        {
            // Cast inwards through the near and far halves of the rim.
            // The outermost hit stays well defined even at a spoke.
            float outer = 0.0f;
            for (const auto& [a, b] : cuts)
            {
                if (a.z == b.z)
                    continue;
                for (float z : { -0.5f * tube, 0.0f, 0.5f * tube, tube })
                {
                    const float t = (z - a.z) / (b.z - a.z);
                    if (t >= 0.0f && t <= 1.0f)
                        outer = std::max(outer, a.r + t * (b.r - a.r));
                }
            }
            if (outer < 0.60f * radius || outer > 1.45f * radius)
                return false;

            // Probe through the tube along the column. Buttons, paddles and
            // the hub should not determine the height of the palm.
            float front = -2.0f * tube;
            float back  =  2.0f * tube;
            for (const auto& [a, b] : cuts)
            {
                if (a.r == b.r)
                    continue;
                const float t = (outer - tube - a.r) / (b.r - a.r);
                if (t >= 0.0f && t <= 1.0f)
                {
                    const float z = a.z + t * (b.z - a.z);
                    if (std::abs(z) < 1.85f * tube)
                    {
                        front = std::max(front, z);
                        back  = std::min(back, z);
                    }
                }
            }
            if (front - back < tube)
                return false;
            out = { outer, (front + back) * 0.5f, std::clamp((front - back) * 0.5f, tube * 0.75f, tube * 1.3f) };
            return true;
        }

    public:
        // Run once when the wheel changes. Only the profile survives the build.
        bool build(const std::vector<math::Vector3>& triangles, float radius, float tube)
        {
            valid = false;
            std::array<std::vector<Cut>, count> sections;
            std::array<Point, count> directions;
            for (int i = 0; i < count; ++i)
                directions[i] = { std::cos(i * step), std::sin(i * step) };

            for (size_t v = 0; v + 2 < triangles.size(); v += 3)
            {
                const math::Vector3* p = &triangles[v];
                float angle[3];
                int corners = 0;
                for (; corners < 3; ++corners)
                {
                    const auto& q = p[corners];
                    if (!(std::abs(q.z) < 4.0f * tube && q.x * q.x + q.y * q.y < 2.56f * radius * radius))
                        break;
                    angle[corners] = std::atan2(q.y, q.x) / step;
                    // Unwrap across the seam at nine o'clock.
                    angle[corners] = angle[0] + std::remainder(angle[corners] - angle[0], float(count));
                }
                if (corners != 3)
                    continue;

                const auto range = std::minmax_element(angle, angle + 3);
                for (int i = int(std::floor(*range.first)) + 1; i <= *range.second; ++i)
                {
                    const int index = (i + count) % count;
                    const auto [x, y] = directions[index];
                    Point hit[2];
                    int hits = 0;
                    for (int a = 0, b = 2; a < 3; b = a++)
                    {
                        if ((angle[a] < i) == (angle[b] < i))
                            continue;
                        const float da = p[a].y * x - p[a].x * y;
                        const float db = p[b].y * x - p[b].x * y;
                        if (da == db)
                            continue;
                        const auto q = math::Vector3::Lerp(p[a], p[b], std::clamp(da / (da - db), 0.0f, 1.0f));
                        hit[hits++] = { q.x * x + q.y * y, q.z };
                    }
                    if (hits == 2)
                        sections[index].push_back({ hit[0], hit[1] });
                }
            }

            std::array<RimContact, count> rim = {};
            int good = 0;
            for (int i = 0; i < count; ++i)
                good += measure(sections[i], radius, tube, rim[i]);
            if (good < count * 9 / 10)
                return false;

            // Bridge small holes at material seams, then average over a
            // fingertip to remove faceting without rounding off the flats.
            for (int i = 0; i < count; ++i)
            {
                RimContact s = {};
                float sum = 0.0f;
                for (int j = -2; j <= 2; ++j)
                {
                    const RimContact& r = rim[(i + j + count) % count];
                    const float w = r.radius > 0.0f ? 3.0f - std::abs(j) : 0.0f;
                    s.radius += w * r.radius;
                    s.depth  += w * r.depth;
                    s.tube   += w * r.tube;
                    sum += w;
                }
                if (sum == 0.0f)
                    return false;
                samples[i] = { s.radius / sum, s.depth / sum, s.tube / sum };
            }

            // Estimate the tangent over a palm width. On an angled side the
            // distance from the outside to the centre along a ray exceeds
            // the tube radius. Curvature describes the bend under the fingers.
            constexpr int span = 5;
            const float c = std::cos(span * step);
            const float s = std::sin(span * step);
            for (int i = 0; i < count; ++i)
            {
                const float a = samples[(i + count - span) % count].radius;
                const float b = samples[(i + span) % count].radius;
                samples[i].slope = (b - a) * c / ((a + b) * s);
            }
            for (RimContact& r : samples)
                r.radius -= r.tube * std::sqrt(1.0f + r.slope * r.slope);
            for (int i = 0; i < count; ++i)
            {
                const float a = samples[(i + count - span) % count].radius;
                const float b = samples[(i + span) % count].radius;
                const float r = samples[i].radius;
                const float dx = (b - a) * c, dy = (a + b) * s;
                const float sag = r * dy - 2.0f * a * b * c * s;
                const float chord2 = dx * dx + dy * dy;
                samples[i].curvature = std::clamp(8.0f * sag / (chord2 * std::sqrt(chord2)), 0.0f, 1.0f / 0.065f);
            }
            valid = true;
            return true;
        }

        RimContact sample(float radians, float radius, float tube) const
        {
            if (!valid)
                return { radius, 0.0f, tube, 0.0f, 1.0f / radius };
            const float u = radians / step;
            const int base = int(std::floor(u));
            const float t = u - base;
            const int i = (base % count + count) % count;
            const RimContact& a = samples[i];
            const RimContact& b = samples[(i + 1) % count];
            return { math::lerp(a.radius, b.radius, t), math::lerp(a.depth, b.depth, t),
                     math::lerp(a.tube, b.tube, t), math::lerp(a.slope, b.slope, t),
                     math::lerp(a.curvature, b.curvature, t) };
        }
    };
}
