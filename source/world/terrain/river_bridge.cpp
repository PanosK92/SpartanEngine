/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================
#include "pch.h"
#include "river_bridge.h"
#include "river_network.h"
//============================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        constexpr float wall         = 0.38f; // parapet thickness
        constexpr float parapet      = 0.72f; // above the road
        constexpr float coping       = 0.13f;
        constexpr float crown        = 0.38f; // stone over the top of an arch
        constexpr float pier         = 1.1f;
        constexpr float ring         = 0.42f; // height of the voussoirs
        constexpr float ring_relief  = 0.06f;
        constexpr float foundation   = 2.4f;  // below the water
        constexpr float metres_per_repeat = 2.4f;
        constexpr uint32_t arch_steps = 14;

        struct Builder
        {
            vector<RHI_Vertex_PosTexNorTan>& vertices;
            vector<uint32_t>& indices;
            Vector3 origin;

            // corners in order around the face, the uv runs along u_axis and up v_axis in metres
            void Quad(const Vector3& a, const Vector3& b, const Vector3& c, const Vector3& d, const Vector3& outward, const Vector2 (&uv)[4])
            {
                Vector3 normal = Vector3::Cross(b - a, c - a);
                if (normal.LengthSquared() < 1e-10f)
                {
                    normal = Vector3::Cross(c - a, d - a);
                    if (normal.LengthSquared() < 1e-10f)
                    {
                        return;
                    }
                }
                normal.Normalize();
                const bool flip = normal.Dot(outward) < 0.0f;
                if (flip)
                {
                    normal = normal * -1.0f;
                }

                Vector3 tangent = b - a;
                tangent = tangent.LengthSquared() > 1e-8f ? tangent.Normalized() : (c - d).Normalized();
                const uint32_t base = static_cast<uint32_t>(vertices.size());
                const Vector3* corners[4] = { &a, &b, &c, &d };
                for (uint32_t i = 0; i < 4; ++i)
                {
                    vertices.emplace_back(*corners[i] - origin, uv[i] / metres_per_repeat, normal, tangent);
                }
                if (flip)
                {
                    indices.insert(indices.end(), { base, base + 2, base + 1, base, base + 3, base + 2 });
                }
                else
                {
                    indices.insert(indices.end(), { base, base + 1, base + 2, base, base + 2, base + 3 });
                }
            }
        };

        struct Column
        {
            float s      = 0.0f; // along the road
            float bottom = 0.0f;
        };
    }

    bool RiverBridge::Build(const Vector3& origin, vector<RHI_Vertex_PosTexNorTan>& vertices, vector<uint32_t>& indices) const
    {
        if (frames.size() < 9)
        {
            return false;
        }

        const float reach = 0.5f * step * static_cast<float>(frames.size() - 1);
        auto frame_at = [&](float s)
        {
            const float f    = clamp((s + reach) / step, 0.0f, static_cast<float>(frames.size() - 1));
            const size_t i   = min(static_cast<size_t>(f), frames.size() - 2);
            const float t    = f - static_cast<float>(i);
            const Frame& a   = frames[i];
            const Frame& b   = frames[i + 1];
            Frame result;
            result.position   = a.position + (b.position - a.position) * t;
            result.direction  = (a.direction + (b.direction - a.direction) * t).Normalized();
            result.half_width = lerp(a.half_width, b.half_width, t);
            return result;
        };
        // w runs across the road in half widths plus metres, so walls stay parallel to a widening road
        auto place = [&](float s, float side, float offset)
        {
            const float w     = side * (frame_at(s).half_width + offset);
            const Frame frame = frame_at(s + w * skew);
            return Vector3(frame.position.x + frame.direction.y * w, frame.position.y, frame.position.z - frame.direction.x * w);
        };
        auto at_height = [](Vector3 p, float y) { p.y = y; return p; };
        auto outward_at = [&](float s, float side)
        {
            const Vector2 d = frame_at(s).direction;
            return Vector3(d.y * side, 0.0f, -d.x * side);
        };

        const float deck      = frame_at(0.0f).position.y;
        const float headroom  = deck - bed_drop - crown - (level + 0.25f);
        if (headroom < 0.35f || opening + 1.5f > reach)
        {
            return false;
        }

        // low roads get a row of small arches, high ones a single bold span
        const float total     = 2.0f * opening;
        const float span_max  = clamp(headroom / 0.24f, 4.5f, 15.0f);
        const uint32_t arches = max(1u, static_cast<uint32_t>(ceilf((total + pier) / (span_max + pier))));
        const float span      = (total - pier * static_cast<float>(arches - 1)) / static_cast<float>(arches);
        const float low       = level - foundation;
        const float wing      = min(RiverNetwork::WingLength(deck - level), reach - opening);

        Builder builder{ vertices, indices, origin };
        vector<Column> columns;
        auto add_plain = [&](float from, float to)
        {
            const uint32_t count = max(1u, static_cast<uint32_t>(ceilf((to - from) / 1.0f)));
            for (uint32_t i = 0; i <= count; ++i)
            {
                columns.push_back({ lerp(from, to, static_cast<float>(i) / static_cast<float>(count)), low });
            }
        };

        add_plain(-opening - wing, -opening);
        for (uint32_t arch = 0; arch < arches; ++arch)
        {
            const float start   = -opening + static_cast<float>(arch) * (span + pier);
            const float middle  = start + span * 0.5f;
            const float top     = frame_at(middle).position.y - bed_drop - crown;
            const float rise    = min(span * 0.5f, top - (level + 0.25f));
            const float spring  = top - rise;
            auto intrados = [&](uint32_t i)
            {
                // even angles put more stones where the curve is tight
                const float angle = pi * (1.0f - static_cast<float>(i) / static_cast<float>(arch_steps));
                return Vector2(middle + cosf(angle) * span * 0.5f, spring + sinf(angle) * rise);
            };
            auto normal_of = [&](uint32_t i)
            {
                const float angle = pi * (1.0f - static_cast<float>(i) / static_cast<float>(arch_steps));
                return Vector2(cosf(angle) * rise, sinf(angle) * span * 0.5f).Normalized();
            };

            for (uint32_t i = 0; i <= arch_steps; ++i)
            {
                const Vector2 p = intrados(i);
                columns.push_back({ p.x, p.y });
            }

            // the barrel, seen from the water
            float length = 0.0f;
            for (uint32_t i = 0; i < arch_steps; ++i)
            {
                const Vector2 p = intrados(i);
                const Vector2 q = intrados(i + 1);
                const Vector2 n = (normal_of(i) + normal_of(i + 1)) * 0.5f;
                const Vector2 d = frame_at((p.x + q.x) * 0.5f).direction;
                const float next = length + (q - p).Length();
                const Vector3 a  = at_height(place(p.x, -1.0f, wall + ring_relief), p.y);
                const Vector3 b  = at_height(place(p.x, 1.0f, wall + ring_relief), p.y);
                const Vector3 c  = at_height(place(q.x, 1.0f, wall + ring_relief), q.y);
                const Vector3 e  = at_height(place(q.x, -1.0f, wall + ring_relief), q.y);
                const float across = (b - a).Length();
                builder.Quad(a, b, c, e, Vector3(-n.x * d.x, -n.y, -n.x * d.y), { { 0.0f, length }, { across, length }, { across, next }, { 0.0f, next } });

                // a raised ring of cut stones around the opening
                for (float side : { -1.0f, 1.0f })
                {
                    const Vector2 p_out = p + normal_of(i) * ring;
                    const Vector2 q_out = q + normal_of(i + 1) * ring;
                    const Vector3 r0 = at_height(place(p.x, side, wall + ring_relief), p.y);
                    const Vector3 r1 = at_height(place(q.x, side, wall + ring_relief), q.y);
                    const Vector3 r2 = at_height(place(q_out.x, side, wall + ring_relief), q_out.y);
                    const Vector3 r3 = at_height(place(p_out.x, side, wall + ring_relief), p_out.y);
                    builder.Quad(r0, r1, r2, r3, outward_at(p.x, side), { { length, 0.0f }, { next, 0.0f }, { next, ring }, { length, ring } });
                    const Vector3 r4 = at_height(place(q_out.x, side, wall - 0.02f), q_out.y);
                    const Vector3 r5 = at_height(place(p_out.x, side, wall - 0.02f), p_out.y);
                    builder.Quad(r3, r2, r4, r5, Vector3(n.x * d.x, n.y, n.x * d.y), { { length, 0.0f }, { next, 0.0f }, { next, 0.1f }, { length, 0.1f } });
                }
                length = next;
            }

            // the faces the arch stands on
            for (float end : { -1.0f, 1.0f })
            {
                const float s   = middle + end * span * 0.5f;
                const Vector2 d = frame_at(s).direction;
                const Vector3 a = place(s, -1.0f, wall + ring_relief);
                const Vector3 b = place(s, 1.0f, wall + ring_relief);
                const float across = Vector2(b.x - a.x, b.z - a.z).Length();
                builder.Quad(at_height(a, low), at_height(b, low), at_height(b, spring), at_height(a, spring),
                    Vector3(-end * d.x, 0.0f, -end * d.y), { { 0.0f, low }, { across, low }, { across, spring }, { 0.0f, spring } });
            }

            if (arch + 1 < arches)
            {
                const float left  = start + span;
                const float right = left + pier;
                add_plain(left, right);

                // cutwaters split the current on both sides of a pier
                const float head = spring + min(0.5f, (deck - spring) * 0.4f);
                for (float side : { -1.0f, 1.0f })
                {
                    const Vector3 a   = place(left, side, wall);
                    const Vector3 b   = place(right, side, wall);
                    const Vector3 tip = place((left + right) * 0.5f, side, wall + 0.95f);
                    const Vector3 cap = at_height(place((left + right) * 0.5f, side, wall), head + 0.45f);
                    const Vector3 out = outward_at(left, side);
                    const Vector2 d   = frame_at(left).direction;
                    const Vector3 along(d.x, 0.0f, d.y);
                    builder.Quad(at_height(a, low), at_height(tip, low), at_height(tip, head), at_height(a, head), out - along, { { 0.0f, low }, { 1.1f, low }, { 1.1f, head }, { 0.0f, head } });
                    builder.Quad(at_height(b, low), at_height(tip, low), at_height(tip, head), at_height(b, head), out + along, { { 2.2f, low }, { 1.1f, low }, { 1.1f, head }, { 2.2f, head } });
                    builder.Quad(at_height(a, head), at_height(tip, head), cap, cap, out - along + Vector3::Up, { { 0.0f, 0.0f }, { 1.1f, 0.0f }, { 0.5f, 1.0f }, { 0.5f, 1.0f } });
                    builder.Quad(at_height(b, head), at_height(tip, head), cap, cap, out + along + Vector3::Up, { { 0.0f, 0.0f }, { 1.1f, 0.0f }, { 0.5f, 1.0f }, { 0.5f, 1.0f } });
                }
            }
        }
        add_plain(opening, opening + wing);

        for (float side : { -1.0f, 1.0f })
        {
            auto open = [&](float s)
            {
                const Vector3 p = place(s, side, wall * 0.5f);
                return !blocked || !blocked(p.x, p.z);
            };
            // a horizontal band with a front, a top and a bottom, the string course and the coping
            auto band = [&](float s0, float s1, float inner, float outer, float bottom, float top, bool back)
            {
                const Vector3 a = place(s0, side, outer);
                const Vector3 b = place(s1, side, outer);
                const Vector3 c = place(s0, side, inner);
                const Vector3 d = place(s1, side, inner);
                auto up = [](Vector3 p, float h) { p.y += h; return p; };
                const Vector3 out = outward_at(s0, side);
                const float height = top - bottom;
                const float depth  = outer - inner;
                builder.Quad(up(a, bottom), up(b, bottom), up(b, top), up(a, top), out, { { s0, 0.0f }, { s1, 0.0f }, { s1, height }, { s0, height } });
                builder.Quad(up(a, top), up(b, top), up(d, top), up(c, top), Vector3::Up, { { s0, 0.0f }, { s1, 0.0f }, { s1, depth }, { s0, depth } });
                builder.Quad(up(a, bottom), up(b, bottom), up(d, bottom), up(c, bottom), Vector3::Up * -1.0f, { { s0, 0.0f }, { s1, 0.0f }, { s1, depth }, { s0, depth } });
                if (back)
                {
                    builder.Quad(up(c, bottom), up(d, bottom), up(d, top), up(c, top), out * -1.0f, { { s0, 0.0f }, { s1, 0.0f }, { s1, height }, { s0, height } });
                }
            };

            for (size_t i = 0; i + 1 < columns.size(); ++i)
            {
                const Column& p = columns[i];
                const Column& q = columns[i + 1];
                if (q.s - p.s < 1e-4f)
                {
                    continue;
                }

                const bool standing = open(p.s) && open(q.s);
                const Vector3 a     = place(p.s, side, wall);
                const Vector3 b     = place(q.s, side, wall);
                const float top_a   = a.y + (standing ? parapet : -bed_drop);
                const float top_b   = b.y + (standing ? parapet : -bed_drop);
                const Vector3 out   = outward_at(p.s, side);
                builder.Quad(at_height(a, p.bottom), at_height(b, q.bottom), at_height(b, top_b), at_height(a, top_a), out,
                    { { p.s, p.bottom }, { q.s, q.bottom }, { q.s, top_b }, { p.s, top_a } });
                if (!standing)
                {
                    continue;
                }

                const Vector3 c = place(p.s, side, 0.0f);
                const Vector3 d = place(q.s, side, 0.0f);
                builder.Quad(at_height(c, c.y - 0.7f), at_height(d, d.y - 0.7f), at_height(d, d.y + parapet), at_height(c, c.y + parapet), out * -1.0f,
                    { { p.s, c.y - 0.7f }, { q.s, d.y - 0.7f }, { q.s, d.y + parapet }, { p.s, c.y + parapet } });
                band(p.s, q.s, wall - 0.02f, wall + 0.09f, -0.22f, -0.04f, false);
                band(p.s, q.s, -0.05f, wall + 0.06f, parapet, parapet + coping, true);
            }

            // a square post closes each end of the parapet
            for (float end : { -1.0f, 1.0f })
            {
                const float s = end * (opening + wing);
                if (!open(s))
                {
                    continue;
                }
                const float s0 = s - 0.32f;
                const float s1 = s + 0.32f;
                const float bottom = -1.6f;
                const float top    = parapet + 0.32f;
                band(s0, s1, -0.12f, wall + 0.12f, bottom, top, true);
                for (float face : { s0, s1 })
                {
                    Vector3 a = place(face, side, -0.12f);
                    Vector3 b = place(face, side, wall + 0.12f);
                    const Vector2 d   = frame_at(face).direction;
                    const float sign  = face == s0 ? -1.0f : 1.0f;
                    const float depth = wall + 0.24f;
                    builder.Quad(at_height(a, a.y + bottom), at_height(b, b.y + bottom), at_height(b, b.y + top), at_height(a, a.y + top),
                        Vector3(d.x * sign, 0.0f, d.y * sign), { { 0.0f, 0.0f }, { depth, 0.0f }, { depth, top - bottom }, { 0.0f, top - bottom } });
                }
            }
        }

        return !indices.empty();
    }
}
