/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================
#include "pch.h"
#include "river_network.h"
#include "../../geometry/generated_cache.h"
SP_WARNINGS_OFF
#include "../../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//============================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        constexpr float cell_size  = 32.0f;
        constexpr float river_reach = 64.0f; // the deepest valley still meets the ground inside this

        float hash_lattice(int32_t x, int32_t z)
        {
            uint32_t h = static_cast<uint32_t>(x) * 0x8da6b343u ^ static_cast<uint32_t>(z) * 0xd8163841u;
            h ^= h >> 13;
            h *= 0x5bd1e995u;
            h ^= h >> 15;
            return static_cast<float>(h & 0xffffu) / 65535.0f;
        }

        // smooth value noise, -1..1
        float noise(float x, float z)
        {
            const float fx = floorf(x);
            const float fz = floorf(z);
            const int32_t ix = static_cast<int32_t>(fx);
            const int32_t iz = static_cast<int32_t>(fz);
            float u = x - fx;
            float v = z - fz;
            u = u * u * (3.0f - 2.0f * u);
            v = v * v * (3.0f - 2.0f * v);
            const float a = lerp(hash_lattice(ix, iz), hash_lattice(ix + 1, iz), u);
            const float b = lerp(hash_lattice(ix, iz + 1), hash_lattice(ix + 1, iz + 1), u);
            return lerp(a, b, v) * 2.0f - 1.0f;
        }

        float fade(float low, float high, float value)
        {
            const float t = clamp((value - low) / (high - low), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        // rounds the lip where a bank meets the meadow
        float smooth_min(float a, float b, float k)
        {
            const float h = max(k - fabsf(a - b), 0.0f) / k;
            return min(a, b) - h * h * k * 0.25f;
        }
    }

    shared_ptr<const RiverNetwork> RiverNetwork::Load(const string& path, float sea_level)
    {
        pugi::xml_document document;
        if (!document.load_file(path.c_str()))
        {
            return nullptr;
        }

        auto network = make_shared<RiverNetwork>();
        const pugi::xml_node root   = document.child("rivers");
        network->m_sea_level        = sea_level;
        network->m_bridge_material  = root.attribute("bridge_material").as_string();
        network->m_fish             = root.attribute("fish").as_string();

        generated_cache::Hash hash;
        hash.Add(uint32_t(7)); // the shape in Evaluate and the banks beside the bridges
        hash.Add(sea_level);
        for (const pugi::xml_node node : root.children("river"))
        {
            River river;
            river.name  = node.attribute("name").as_string();
            river.joins = node.attribute("joins").as_string();
            const char* cursor = node.attribute("points").as_string();
            for (;;)
            {
                float values[4];
                bool complete = true;
                for (float& value : values)
                {
                    char* end = nullptr;
                    value     = strtof(cursor, &end);
                    if (end == cursor || !isfinite(value))
                    {
                        complete = false;
                        break;
                    }
                    cursor = end;
                }
                if (!complete)
                {
                    break;
                }

                Point point;
                point.position = Vector3(values[0], values[1], values[2]);
                point.radius   = max(values[3], 0.3f);
                river.points.push_back(point);
                hash.Bytes(values, sizeof(values));
            }

            auto& points = river.points;
            if (points.size() < 3 || points.size() > 60000 || network->m_rivers.size() > 60000)
            {
                SP_LOG_WARNING("river '%s' needs between 3 and 60000 points", river.name.c_str());
                continue;
            }

            for (size_t i = 0; i < points.size(); ++i)
            {
                const Vector3& a = points[i ? i - 1 : 0].position;
                const Vector3& b = points[min(i + 1, points.size() - 1)].position;
                Vector2 tangent(b.x - a.x, b.z - a.z);
                const float length = tangent.Length();
                points[i].tangent  = length > 1e-4f ? tangent / length : Vector2(1.0f, 0.0f);
                if (i)
                {
                    const Vector3 step = points[i].position - points[i - 1].position;
                    points[i].distance = points[i - 1].distance + sqrtf(step.x * step.x + step.z * step.z);
                    points[i].pool     = points[i - 1].pool + (points[i].distance - points[i - 1].distance) * 0.48f / max(points[i].radius, 1.0f);
                }
            }

            // the current cuts the outside of a bend and drops its load on the inside
            vector<float> bends(points.size());
            for (size_t i = 0; i < points.size(); ++i)
            {
                const Point& a    = points[i >= 2 ? i - 2 : 0];
                const Point& b    = points[min(i + 2, points.size() - 1)];
                const float span  = max(b.distance - a.distance, 1.0f);
                const Vector2 turn = (b.tangent - a.tangent) / span;
                const Vector2 side = points[i].Side();
                bends[i] = clamp(-(turn.x * side.x + turn.y * side.y) * points[i].radius * 6.0f, -1.0f, 1.0f);
            }
            for (size_t i = 0; i < points.size(); ++i)
            {
                float sum = 0.0f;
                float weight = 0.0f;
                for (int32_t k = -4; k <= 4; ++k)
                {
                    const int32_t j = static_cast<int32_t>(i) + k;
                    if (j < 0 || j >= static_cast<int32_t>(points.size())) continue;
                    const float w = 5.0f - static_cast<float>(abs(k));
                    sum    += bends[j] * w;
                    weight += w;
                }
                points[i].bend = sum / weight;
            }

            network->m_rivers.push_back(move(river));
        }

        for (const pugi::xml_node node : root.children("scatter"))
        {
            Scatter scatter;
            scatter.name      = node.attribute("name").as_string("river_scatter");
            scatter.model     = node.attribute("model").as_string();
            scatter.zone      = node.attribute("zone").as_string("bar");
            scatter.density   = node.attribute("density").as_float(scatter.density);
            scatter.scale_min = node.attribute("scale_min").as_float(scatter.scale_min);
            scatter.scale_max = node.attribute("scale_max").as_float(scatter.scale_max);
            scatter.cluster   = node.attribute("cluster").as_float(scatter.cluster);
            scatter.sink      = node.attribute("sink").as_float(scatter.sink);
            scatter.tilt      = node.attribute("tilt").as_float(scatter.tilt);
            scatter.distance  = node.attribute("distance").as_float(scatter.distance);
            scatter.shadows   = node.attribute("shadows").as_bool(scatter.shadows);
            scatter.collision = node.attribute("collision").as_bool(scatter.collision);
            scatter.foliage   = node.attribute("foliage").as_bool(scatter.foliage);
            float tint[3];
            if (sscanf_s(node.attribute("tint").as_string(), "%f %f %f", &tint[0], &tint[1], &tint[2]) == 3)
            {
                scatter.tint = Vector3(tint[0], tint[1], tint[2]);
            }
            network->m_scatter.push_back(move(scatter));
        }

        if (network->m_rivers.empty())
        {
            return nullptr;
        }

        network->m_hash = hash.value;
        network->BuildIndex();
        return network;
    }

    void RiverNetwork::BuildIndex()
    {
        float max_x = -numeric_limits<float>::max();
        float max_z = -numeric_limits<float>::max();
        m_min_x     = numeric_limits<float>::max();
        m_min_z     = numeric_limits<float>::max();
        for (const River& river : m_rivers)
        {
            for (const Point& point : river.points)
            {
                m_min_x = min(m_min_x, point.position.x);
                m_min_z = min(m_min_z, point.position.z);
                max_x   = max(max_x, point.position.x);
                max_z   = max(max_z, point.position.z);
            }
        }
        m_min_x -= river_reach;
        m_min_z -= river_reach;
        m_width  = static_cast<uint32_t>((max_x + river_reach - m_min_x) / cell_size) + 1;
        m_height = static_cast<uint32_t>((max_z + river_reach - m_min_z) / cell_size) + 1;
        m_cells.resize(static_cast<size_t>(m_width) * m_height);

        for (size_t r = 0; r < m_rivers.size(); ++r)
        {
            const auto& points = m_rivers[r].points;
            for (size_t i = 0; i + 1 < points.size(); ++i)
            {
                const Vector3& a = points[i].position;
                const Vector3& b = points[i + 1].position;
                const uint32_t x0 = static_cast<uint32_t>((min(a.x, b.x) - river_reach - m_min_x) / cell_size);
                const uint32_t z0 = static_cast<uint32_t>((min(a.z, b.z) - river_reach - m_min_z) / cell_size);
                const uint32_t x1 = min(static_cast<uint32_t>((max(a.x, b.x) + river_reach - m_min_x) / cell_size), m_width - 1);
                const uint32_t z1 = min(static_cast<uint32_t>((max(a.z, b.z) + river_reach - m_min_z) / cell_size), m_height - 1);
                for (uint32_t z = z0; z <= z1; ++z)
                {
                    for (uint32_t x = x0; x <= x1; ++x)
                    {
                        m_cells[static_cast<size_t>(z) * m_width + x].push_back({ static_cast<uint16_t>(r), static_cast<uint16_t>(i) });
                    }
                }
            }
        }
    }

    const vector<RiverNetwork::Reach>& RiverNetwork::FindCell(float x, float z) const
    {
        static const vector<Reach> none;
        const float gx = (x - m_min_x) / cell_size;
        const float gz = (z - m_min_z) / cell_size;
        if (!(gx >= 0.0f && gz >= 0.0f && gx < static_cast<float>(m_width) && gz < static_cast<float>(m_height)))
        {
            return none;
        }
        return m_cells[static_cast<size_t>(gz) * m_width + static_cast<size_t>(gx)];
    }

    bool RiverNetwork::Reaches(float min_x, float min_z, float max_x, float max_z) const
    {
        const int32_t x0 = max(static_cast<int32_t>(floorf((min_x - m_min_x) / cell_size)), 0);
        const int32_t z0 = max(static_cast<int32_t>(floorf((min_z - m_min_z) / cell_size)), 0);
        const int32_t x1 = min(static_cast<int32_t>(floorf((max_x - m_min_x) / cell_size)), static_cast<int32_t>(m_width) - 1);
        const int32_t z1 = min(static_cast<int32_t>(floorf((max_z - m_min_z) / cell_size)), static_cast<int32_t>(m_height) - 1);
        for (int32_t z = z0; z <= z1; ++z)
        {
            for (int32_t x = x0; x <= x1; ++x)
            {
                if (!m_cells[static_cast<size_t>(z) * m_width + x].empty()) return true;
            }
        }
        return false;
    }

    bool RiverNetwork::GetBounds(float& min_x, float& min_z, float& max_x, float& max_z) const
    {
        min_x = m_min_x;
        min_z = m_min_z;
        max_x = m_min_x + static_cast<float>(m_width) * cell_size;
        max_z = m_min_z + static_cast<float>(m_height) * cell_size;
        return m_width > 0 && m_height > 0;
    }

    float RiverNetwork::BarWidth(const Point& point, float side)
    {
        const float outer = clamp(side * point.bend, 0.0f, 1.0f);
        const float inner = clamp(-side * point.bend, 0.0f, 1.0f);
        return 0.7f + point.radius * (0.35f + 1.5f * inner) * (1.0f - 0.7f * outer);
    }

    RiverNetwork::Shape RiverNetwork::Evaluate(float x, float z, float ground) const
    {
        Shape shape;
        shape.height = ground;
        const auto& cell = FindCell(x, z);
        if (cell.empty())
        {
            return shape;
        }

        // the nearest reach of every river that comes close, a confluence has two
        struct Hit { uint16_t river = 0; uint16_t first = 0; float t = 0.0f; float distance = numeric_limits<float>::max(); };
        Hit hits[4];
        uint32_t hit_count = 0;
        for (const Reach& reach : cell)
        {
            const Point& a  = m_rivers[reach.river].points[reach.first];
            const Point& b  = m_rivers[reach.river].points[reach.first + 1];
            const float vx  = b.position.x - a.position.x;
            const float vz  = b.position.z - a.position.z;
            const float px  = x - a.position.x;
            const float pz  = z - a.position.z;
            const float t   = clamp((px * vx + pz * vz) / max(vx * vx + vz * vz, 1e-4f), 0.0f, 1.0f);
            const float ox  = px - vx * t;
            const float oz  = pz - vz * t;
            const float d   = ox * ox + oz * oz;
            uint32_t slot   = 0;
            while (slot < hit_count && hits[slot].river != reach.river) ++slot;
            if (slot == hit_count)
            {
                if (hit_count == size(hits)) continue;
                ++hit_count;
                hits[slot].river = reach.river;
            }
            if (d < hits[slot].distance)
            {
                hits[slot].distance = d;
                hits[slot].first    = reach.first;
                hits[slot].t        = t;
            }
        }

        const float wander  = noise(x / 5.5f, z / 5.5f);
        const float ragged  = noise(x / 1.7f + 31.0f, z / 1.7f - 17.0f);
        const float patches = noise(x / 14.0f - 9.0f, z / 14.0f + 5.0f);
        const float hummock = noise(x / 2.3f + 3.0f, z / 2.3f + 11.0f);
        const float cobbles = noise(x / 1.1f - 23.0f, z / 1.1f + 41.0f);

        float bed      = numeric_limits<float>::max();
        float upper    = numeric_limits<float>::max();
        float lower    = -numeric_limits<float>::max();
        for (uint32_t i = 0; i < hit_count; ++i)
        {
            const Hit& hit = hits[i];
            const float distance = sqrtf(hit.distance);
            if (distance > river_reach)
            {
                continue;
            }

            const Point& a      = m_rivers[hit.river].points[hit.first];
            const Point& b      = m_rivers[hit.river].points[hit.first + 1];
            const float level   = lerp(a.position.y, b.position.y, hit.t);
            const float width   = lerp(a.radius, b.radius, hit.t);
            const float bend    = lerp(a.bend, b.bend, hit.t);
            const float phase   = lerp(a.pool, b.pool, hit.t);
            const Vector2 side  = a.Side();
            const float lateral = (x - a.position.x) * side.x + (z - a.position.z) * side.y;
            const float radius  = max(width * (1.0f + 0.15f * wander) + min(0.22f, width * 0.12f) * ragged, 0.25f);
            const float edge    = distance - radius;
            const bool tidal    = level < m_sea_level + 0.2f;
            shape.opening       = min(shape.opening, distance - OpeningRadius(width));

            // which bank this is, eased across the middle so the bed has no crease
            const float bank    = clamp(lateral / radius, -1.0f, 1.0f) * bend;
            const float outer   = clamp(bank, 0.0f, 1.0f);
            const float inner   = clamp(-bank, 0.0f, 1.0f);

            if (edge < shape.edge)
            {
                shape.edge = edge;
                shape.level = level;
            }

            if (edge <= 0.0f)
            {
                // deep pools follow shallow riffles, about every six widths
                const float pool    = 0.5f + 0.5f * sinf(phase + 1.7f * patches);
                const float deepest = clamp(0.26f + 0.17f * width, 0.3f, 1.5f) * (0.55f + 0.7f * pool + 0.3f * fabsf(bend));
                const float across  = distance / radius;
                const float form    = 1.0f - powf(across, 2.0f + 1.6f * outer - 0.7f * inner);
                const float depth   = deepest * (1.0f + 0.5f * bank) * form;
                float y = level - depth + 0.07f * cobbles * min(form * 2.0f, 1.0f);
                bed = min(bed, tidal ? min(y, ground) : min(y, level - 0.02f * form));
                shape.sediment = 1.0f;
                continue;
            }

            // a low gravel bar, wide inside a bend, then the bank climbs back to the meadow
            const float bar  = (0.7f + width * (0.35f + 1.5f * inner) * (1.0f - 0.7f * outer)) * (1.0f + 0.35f * patches);
            const float climb = lerp(0.42f, 1.25f, outer);
            float rise = edge < bar ? edge * 0.10f : bar * 0.10f + (edge - bar) * climb;
            rise += 0.10f * hummock * fade(0.4f, 3.0f, edge);
            upper = min(upper, level + rise);
            // low ground beside the water gets a natural levee instead of a floating surface
            if (!tidal)
            {
                lower = max(lower, level + min(edge * 0.25f, 0.28f) - max(edge - 2.5f - width * 0.5f, 0.0f) * 0.22f);
            }
            shape.sediment = max(shape.sediment, 1.0f - fade(bar * 0.55f, bar + 1.6f, edge + 0.9f * ragged));
        }

        if (bed != numeric_limits<float>::max())
        {
            shape.height = bed;
        }
        else if (upper != numeric_limits<float>::max())
        {
            shape.height = max(smooth_min(ground, upper, 0.7f), lower);
        }
        return shape;
    }

    bool RiverNetwork::FindCrossing(const Vector3& a, const Vector3& b, Crossing& crossing) const
    {
        const Vector2 p(a.x, a.z);
        const Vector2 r(b.x - a.x, b.z - a.z);
        for (const Reach& reach : FindCell((a.x + b.x) * 0.5f, (a.z + b.z) * 0.5f))
        {
            const Point& c = m_rivers[reach.river].points[reach.first];
            const Point& d = m_rivers[reach.river].points[reach.first + 1];
            const Vector2 q(c.position.x, c.position.z);
            const Vector2 s(d.position.x - c.position.x, d.position.z - c.position.z);
            const float cross = r.x * s.y - r.y * s.x;
            if (fabsf(cross) < 1e-6f)
            {
                continue;
            }
            const Vector2 pq = q - p;
            const float t = (pq.x * s.y - pq.y * s.x) / cross;
            const float u = (pq.x * r.y - pq.y * r.x) / cross;
            if (t < 0.0f || t >= 1.0f || u < 0.0f || u >= 1.0f)
            {
                continue;
            }
            crossing.center = p + r * t;
            crossing.flow   = c.tangent;
            crossing.level  = lerp(c.position.y, d.position.y, u);
            crossing.radius = lerp(c.radius, d.radius, u);
            return true;
        }
        return false;
    }

    vector<Vector2> RiverNetwork::FindBridges(const vector<Vector3>& road) const
    {
        vector<Vector2> spans;
        float along = 0.0f;
        for (size_t i = 0; i + 1 < road.size(); ++i)
        {
            const Vector3& a = road[i];
            const Vector3& b = road[i + 1];
            const Vector2 direction(b.x - a.x, b.z - a.z);
            const float length = direction.Length();
            Crossing crossing;
            if (length > 1e-4f && Reaches((a.x + b.x) * 0.5f, (a.z + b.z) * 0.5f) && FindCrossing(a, b, crossing))
            {
                const float t      = Vector2::Distance(Vector2(a.x, a.z), crossing.center);
                const float height = lerp(a.y, b.y, min(t / length, 1.0f)) - crossing.level;
                const float sine   = max(fabsf(crossing.flow.x * direction.y - crossing.flow.y * direction.x) / length, 0.5f);
                const float reach  = (OpeningRadius(crossing.radius) + abutment_clearance) / sine + WingLength(height);
                spans.push_back(Vector2(along + t - reach, along + t + reach));
            }
            along += length;
        }
        return spans;
    }
}
