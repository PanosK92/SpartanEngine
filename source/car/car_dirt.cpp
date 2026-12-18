/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "car_dirt.h"
#include "car_rain.h"
#include "../world/entity.h"
#include "../world/world.h"
#include "../world/environment/weather.h"
#include "../commands/console/console_commands.h"
#include <algorithm>
#include <map>

using namespace std;
using namespace spartan::math;

namespace spartan
{
    namespace
    {
        float soil_target     = 0.0f;
        float scrape_amount   = 0.0f;
        bool soil_requested   = false;
        bool scrape_requested = false;

        TConsoleVar<float> cvar_dirt("car.dirt", 0.0f, "soils the occupied car in place as if driven off road, 0 washes it, 1 a long session, -1 shows the shelter and -2 the edges the dirt reads",
            [](const CVarVariant& value)
            {
                soil_target    = std::get<float>(value);
                soil_requested = true;
            });
        TConsoleVar<float> cvar_dirt_moisture("car.dirt_moisture", 0.5f, "what car.dirt soils with, 0 dry dust to 1 wet slurry");
        TConsoleVar<float> cvar_scratch("car.scratch", 0.0f, "sideswipes the right flank of the occupied car in place, 0 repairs the paint, 1 a hard scrape along a wall with a gouge to the steel",
            [](const CVarVariant& value)
            {
                scrape_amount    = std::get<float>(value);
                scrape_requested = true;
            });

        // Keep the previous packet alive while the render thread consumes it.
        array<array<SurfaceDirtCommand, SurfaceWater::dirt_commands_max>, 2> dirt_packets;
        uint32_t packet_index  = 0;
        uint32_t command_count = 0;
        uint32_t rain_version  = ~0u;
        uint32_t dirt_version  = 0;
        uint32_t wear_version  = 0;
        float dirt_clock       = 0.0f;
        bool has_dirt          = false;
        bool has_wear          = false;

        // Matches the command selector in car_dirt.hlsl.
        enum class Action { Rinse = 1, Scrape = 2, Soil = 3, Sideswipe = 4 };

        bool affects_wear(Action kind)
        {
            return kind == Action::Scrape || kind == Action::Sideswipe;
        }

        // The car wash UI and telemetry only need whole-car values. Estimate the
        // fraction affected by each event without keeping a second surface map.
        struct Estimates
        {
            float area   = 1.0f;
            float dirt   = 0.0f;
            float cut    = 0.0f;
            float steel  = 0.0f;

            void scratch(float length, float width, float depth)
            {
                const float fraction = min(1.0f, length * 2.0f * width / area);
                cut += (1.0f - cut) * fraction;
                // A groove tapers toward the edges, only its centre reaches steel.
                const float threshold = 0.85f / max(0.85f, depth);
                const float deep = sqrtf(max(0.0f, 1.0f - threshold * threshold));
                steel += (1.0f - steel) * fraction * deep;
            }
        };
        Estimates estimate;

        void submit(Action kind, const Vector3& origin, const Vector3& normal, float amount, const Vector3& velocity, float moisture, const Vector3& color, float grain)
        {
            SP_ASSERT(command_count < SurfaceWater::dirt_commands_max);
            if (command_count < SurfaceWater::dirt_commands_max)
            {
                dirt_packets[packet_index][command_count++] = {
                    Vector4(origin, static_cast<float>(kind)), Vector4(normal, amount), Vector4(velocity, moisture), Vector4(color, grain)
                };
                if (affects_wear(kind))
                    has_wear = true;
                else if (kind != Action::Rinse)
                    has_dirt = true;
            }
        }

        // Marks live in metres in the receiving mesh's bind pose. Retaining the
        // original scale also handles parts which stretch, such as coilovers.
        struct Mark
        {
            Vector3 center, normal, slide, color;
            float radius, amount, dry_at;
            uint32_t material;
        };
        struct Part
        {
            Vector3 scale;
            vector<Mark> marks;
        };
        map<uint64_t, Part> parts;
        uint32_t mark_count = 0;
        uint32_t rain_cursor = 0;
        float rain_intensity = 0.0f;
        Vector3 falling;
        float marked_area = 0.0f;

        // Each cell contains only the marks overlapping it. Include the receiver
        // in the hash AND verify it at lookup: a wheel and its caliper may share
        // local coordinates. Low bits keep adjacent cells in distinct buckets.
        constexpr uint32_t buckets = 16384;
        constexpr uint32_t max_marks = 16384;
        constexpr float pitch = 0.125f;
        static_assert(buckets + SurfaceWater::dirt_receivers_max + max_marks * (4 + 8) <= SurfaceWater::dirt_entries_max);

        uint32_t bucket(uint32_t id, uint32_t x, uint32_t y, uint32_t z)
        {
            uint32_t h = (x * 73856093u) ^ (y * 19349663u) ^ (z * 83492791u) ^ (id * 2654435761u);
            return (((h ^ (h >> 16)) << 3) & (buckets - 1)) | (x & 1) | ((y & 1) << 1) | ((z & 1) << 2);
        }

        struct Packet
        {
            vector<Vector4> entries;
            vector<uint64_t> receivers;
        };
        array<Packet, 2> packets;
        uint32_t marks_packet = 0;
        bool marks_changed = false;
        struct Link { uint32_t cell, record; };
        vector<Link> links;

        void pack_marks(SurfaceWater& water)
        {
            if (!mark_count)
            {
                marked_area = 0.0f;
                return;
            }
            // Unchanged marks follow their draw transforms without repacking.
            if (!marks_changed)
            {
                water.dirt_entries = packets[marks_packet].entries;
                water.dirt_receivers = packets[marks_packet].receivers;
                return;
            }
            marks_changed = false;
            marks_packet ^= 1u;
            marked_area = 0.0f;
            Packet& packet = packets[marks_packet];
            auto& data = packet.entries;
            auto& ids = packet.receivers;
            ids.clear();
            links.clear();
            data.assign(buckets + parts.size(), Vector4::Zero);
            for (const auto& [id, part] : parts)
            {
                if (part.marks.empty())
                    continue;
                data[buckets + ids.size()] = Vector4(part.scale, 0.0f);
                ids.push_back(id);
                const uint32_t receiver = static_cast<uint32_t>(ids.size());
                for (const Mark& m : part.marks)
                {
                    const uint32_t slot = static_cast<uint32_t>(data.size());
                    data.emplace_back(m.center, m.radius);
                    data.emplace_back(m.normal, m.amount);
                    data.emplace_back(m.color, m.dry_at);
                    data.emplace_back(m.slide, static_cast<float>((receiver << 8) | m.material));
                    marked_area += 2.1f * m.radius * m.radius * min(1.0f, 2.5f * m.amount);
                    const Vector3 extent(m.radius);
                    const Vector3 lo = (m.center - extent) / pitch;
                    const Vector3 hi = (m.center + extent) / pitch;
                    for (int z = static_cast<int>(floorf(lo.z)); z <= static_cast<int>(floorf(hi.z)); ++z)
                    for (int y = static_cast<int>(floorf(lo.y)); y <= static_cast<int>(floorf(hi.y)); ++y)
                    for (int x = static_cast<int>(floorf(lo.x)); x <= static_cast<int>(floorf(hi.x)); ++x)
                    {
                        uint32_t cell = bucket(receiver, x, y, z);
                        links.push_back({cell, slot});
                        data[cell].y += 1.0f;
                    }
                }
            }
            // Counting sort makes each shader lookup a single contiguous run.
            uint32_t offset = static_cast<uint32_t>(data.size());
            for (uint32_t i = 0; i < buckets; ++i)
            {
                offset += static_cast<uint32_t>(data[i].y);
                data[i].x = data[i].y = static_cast<float>(offset);
            }
            data.resize(offset);
            for (const Link& link : links)
            {
                const uint32_t index = static_cast<uint32_t>(--data[link.cell].x);
                data[index] = Vector4(Vector3(data[link.record]), static_cast<float>(link.record));
            }
            water.dirt_entries = data;
            water.dirt_receivers = ids;
        }

        void clear_marks()
        {
            parts.clear();
            rain_cursor = mark_count = 0;
            marked_area = 0.0f;
        }

        // Rinsing only submits the confirmed contact to the exterior bead
        // simulation. The shader checks the depth and facing of the rain shell.
        void runoff(const Vector3& position, const Vector3& normal, const Vector3& velocity, float amount,
            float sediment, const Vector3& color, float coarse)
        {
            Entity* root = CarRain::GetBakedRoot();
            if (!root || command_count >= SurfaceWater::dirt_commands_max - 8)
                return;

            const Quaternion local = root->GetRotation().Inverse();
            submit(Action::Rinse, local * (position - root->GetPosition()), local * normal, amount,
                local * velocity, min(2.0f, sediment), color, coarse);
            if (sediment > 0.0f)
                has_dirt = true;
        }

        // A repair and a wash may occur independently during a physics frame.
        // Only cancel earlier actions that would reapply the cleared layer.
        void clear_layer(bool wear)
        {
            auto& list = dirt_packets[packet_index];
            const auto end = remove_if(list.begin(), list.begin() + command_count, [wear](const SurfaceDirtCommand& command)
            {
                return wear == affects_wear(static_cast<Action>(command.position.w));
            });
            command_count = static_cast<uint32_t>(end - list.begin());
            if (wear)
            {
                estimate.cut = estimate.steel = 0.0f;
                has_wear = false;
                ++wear_version;
            }
            else
            {
                clear_marks();
                estimate.dirt = 0.0f;
                has_dirt = false;
                ++dirt_version;
            }
        }
    }

    void CarDirt::Impact(uint64_t id, const Vector3& position, const Vector3& normal, float radius, float amount,
        const Deposit& d, const Vector3& velocity)
    {
        Entity* e = World::GetEntityById(id);
        if (!e || amount <= 0.0f || radius <= 0.0f || !IsActive())
            return;

        auto it = parts.find(id);
        if (it == parts.end())
        {
            if (d.rinse)
            {
                runoff(position, normal, velocity, amount, 0.0f, Vector3::Zero, 0.0f);
                return;
            }
            if (parts.size() >= SurfaceWater::dirt_receivers_max)
                return;
            it = parts.emplace(id, Part{e->GetScale().Abs()}).first;
        }

        Part& part = it->second;
        const Matrix& world = e->GetMatrix();
        // Rebase before the inverse so distant vehicles retain millimetre detail.
        Matrix linear = world;
        linear.m30 = linear.m31 = linear.m32 = 0.0f;
        const Matrix inverse = linear.Inverted();
        const Vector3 p = (inverse * (position - e->GetPosition())) * part.scale;
        const Vector3 n = (Vector3(world.Transposed() * Vector4(normal, 0.0f)) / part.scale).Normalized();
        if (!p.IsFinite() || !n.IsFinite())
            return;

        marks_changed = true;
        if (d.rinse)
        {
            // Resolve a jet against its own surface only. A thin panel shields
            // the opposite face even if both are part of a single submesh.
            float sediment = 0.0f, grain = 0.0f;
            Vector3 color;
            for (Mark& m : part.marks)
            {
                const Vector3 delta = m.center - p;
                const float reach = radius + 0.45f * m.radius;
                const float distance = delta.LengthSquared();
                if (distance >= reach * reach || n.Dot(m.normal) < 0.4f || fabsf(delta.Dot(n)) > 0.012f)
                    continue;
                const float pressure = (1.0f - distance / (reach * reach)) * amount;
                const float take = m.amount * min(1.0f, pressure * (m.dry_at > dirt_clock ? 1.45f : 0.8f));
                m.amount -= take;
                m.dry_at = max(m.dry_at, dirt_clock + 60.0f);
                color += m.color * take;
                grain += (m.material & 63u) * take;
                sediment += take;
            }
            mark_count -= static_cast<uint32_t>(erase_if(part.marks, [](const Mark& m) { return m.amount < 0.008f; }));
            const float norm = 1.0f / max(0.0001f, sediment);
            runoff(position, normal, velocity, amount, sediment, color * norm, grain * norm / 63.0f);
            return;
        }

        // Repeated contact with a loaded tread feeds the existing patch. Bound
        // both its radius and the number of overlapping marks on a single part.
        radius = min(radius, 0.060f);
        const Vector3 slide = velocity - normal * velocity.Dot(normal);
        const Vector3 axis = Vector3(inverse * Vector4(slide, 0.0f)) * part.scale;
        const uint32_t layer = d.grass ? 2u : (d.moisture > 0.5f ? 1u : 0u);
        const uint32_t material = (layer << 6) | static_cast<uint32_t>(d.coarseness * 63.0f + 0.5f);
        const float deadline = dirt_clock + 150.0f * d.moisture;
        Mark* weakest = nullptr;
        float smallest = numeric_limits<float>::max();
        for (Mark& m : part.marks)
        {
            const float weight = m.amount * m.radius * m.radius;
            if (weight < smallest)
            {
                weakest = &m;
                smallest = weight;
            }
            const float merge = 0.44f * (m.radius + radius);
            const Vector3 delta = p - m.center;
            if (delta.LengthSquared() >= merge * merge || n.Dot(m.normal) < 0.8f || fabsf(delta.Dot(n)) > 0.006f)
                continue;
            m.color = m.color.Lerp(d.color, amount / (amount + m.amount));
            m.amount = min(1.0f, m.amount + amount);
            m.dry_at = max(m.dry_at, deadline);
            m.radius = min(0.060f, max(m.radius, radius) + 0.12f * delta.Length());
            m.material = material;
            return;
        }
        Mark m{p, n, axis / max(5.0f, axis.Length()), d.color, radius, amount, deadline, material};
        if (mark_count >= max_marks && part.marks.empty())
        {
            // Even on a saturated vehicle a first hit on a clean part must
            // register. Reclaim one patch from the most densely marked part.
            auto dense = max_element(parts.begin(), parts.end(), [](const auto& a, const auto& b)
            {
                return a.second.marks.size() < b.second.marks.size();
            });
            dense->second.marks.pop_back();
            --mark_count;
        }
        if (mark_count < max_marks && part.marks.size() < 2048)
        {
            part.marks.push_back(m);
            ++mark_count;
        }
        else if (weakest)
        {
            *weakest = m;
        }
    }

    void CarDirt::Rain(float dt, const function<bool(const Vector3&, const Vector3&)>& blocked)
    {
        // Stratify visibility tests over the deposits. Use current poses so a
        // wheel rotating under a fender moves into and out of its rain shadow.
        if (!mark_count || rain_intensity <= 0.0f || falling.LengthSquared() < 1e-4f)
            return;

        const Vector3 upstream = -falling.Normalized();
        const uint32_t samples = min(mark_count, 96u);
        const float interval = dt * mark_count / samples;
        uint32_t first = rain_cursor % mark_count;
        rain_cursor = (first + samples) % mark_count;
        uint32_t index = 0;
        for (auto& [id, part] : parts)
        {
            const uint32_t begin = index;
            index += static_cast<uint32_t>(part.marks.size());
            const uint32_t end = index;
            if ((end <= first || begin >= first + samples) && begin + mark_count >= first + samples)
                continue;

            Entity* e = World::GetEntityById(id);
            if (!e)
                continue;
            const Matrix& world = e->GetMatrix();
            const Matrix normals = world.Inverted().Transposed();
            for (uint32_t j = begin; j < end; ++j)
            {
                if ((j + mark_count - first) % mark_count >= samples)
                    continue;
                Mark& m = part.marks[j - begin];
                const Vector3 n = Vector3(normals * Vector4(m.normal * part.scale, 0.0f)).Normalized();
                const float incidence = -n.Dot(falling);
                if (incidence <= 0.0f)
                    continue;
                const Vector3 p = world * (m.center / part.scale);
                const float exposure = Weather::GetExposure(p);
                if (exposure <= 0.0f || blocked(p + n * 0.001f, p + upstream * 8.0f))
                    continue;

                const float coarse = (m.material & 63u) / 63.0f;
                const float rate = 0.012f * incidence * exposure * rain_intensity * (1.0f - 0.5f * coarse);
                const float removed = m.amount * (1.0f - expf(-rate * interval * (m.dry_at > dirt_clock ? 1.5f : 1.0f)));
                marks_changed = true;
                m.amount -= removed;
                m.dry_at = max(m.dry_at, dirt_clock + 60.0f);
                if (removed > 0.001f)
                    runoff(p, n, falling, 0.35f, removed * 5.0f, m.color, coarse);
            }
        }
        if (!marks_changed)
            return;
        for (auto& [id, part] : parts)
            mark_count -= static_cast<uint32_t>(erase_if(part.marks, [](const Mark& m) { return m.amount < 0.008f; }));
    }

    void CarDirt::Scrape(Entity* root, const Vector3& position, const Vector3& normal, const Vector3& slide, float severity, float length)
    {
        if (!root || root != CarRain::GetBakedRoot() || !IsActive() || severity <= 0.0f || length <= 0.0f)
            return;

        const Quaternion local = root->GetRotation().Inverse();
        const Vector3 n = local * normal;
        const Vector3 heading = slide.LengthSquared() < 1e-6f ? n.Cross(fabsf(n.y) < 0.9f ? Vector3::Up : Vector3::Right) : local * slide;
        const float width = 0.003f + 0.03f * severity;
        const float depth = 0.2f + 0.9f * severity;
        submit(Action::Scrape, local * (position - root->GetPosition()), n, depth, heading.Normalized(), length, Vector3::Zero, width);
        estimate.scratch(length, width, depth);
    }

    void CarDirt::FillSurfaceWater(SurfaceWater& water)
    {
        if (rain_version != water.version)
        {
            Release();
            rain_version = water.version;
        }
        if (!water.active || water.paint.empty())
        {
            command_count = 0;
            return;
        }

        estimate.area   = static_cast<float>(water.paint.size()) * water.texel_size * water.texel_size;
        dirt_clock     += water.delta_time;
        if (soil_requested)
        {
            soil_requested = false;
            Wash();
            if (soil_target != 0.0f)
            {
                water.soil_body = true;
                const float moisture = clamp(cvar_dirt_moisture.GetValue(), 0.0f, 1.0f);
                submit(Action::Soil, Vector3::Zero, Vector3::Zero, soil_target, Vector3::Zero, moisture, Deposit().color, 0.5f);
                estimate.dirt = (0.12f + 0.13f * moisture) * min(fabsf(soil_target), 1.0f);
            }
        }
        if (scrape_requested)
        {
            scrape_requested = false;
            if (scrape_amount <= 0.0f)
            {
                clear_layer(true);
            }
            else
            {
                const float amount = min(scrape_amount, 2.0f);
                submit(Action::Sideswipe, Vector3::Zero, Vector3::Right, amount, Vector3::Backward, 0.0f, Vector3::Zero, 0.0f);
                estimate.scratch(2.0f + floorf(5.0f * amount), 0.003f + 0.009f * amount, 0.15f + 0.3f * amount);
                if (amount >= 0.5f)
                    estimate.scratch(0.35f, 0.012f, 1.5f * amount);
            }
        }

        rain_intensity = water.rain;
        falling = CarRain::GetBakedRoot()->GetRotation() * (water.air + water.gravity * (water_drops::rain_fall_speed / 9.81f));
        pack_marks(water);
        water.dirt_active   = true;
        water.dirt_dirty    = has_dirt || has_wear;
        water.dirt_version  = dirt_version;
        water.wear_version  = wear_version;
        water.dirt_clock    = dirt_clock;
        water.dirt_commands = { dirt_packets[packet_index].data(), command_count };
        water.wheel_water = any_of(water.dirt_commands.begin(), water.dirt_commands.end(), [](const SurfaceDirtCommand& cmd)
        {
            return cmd.position.w == static_cast<float>(Action::Rinse);
        });
        packet_index ^= 1u;
        command_count = 0;
    }

    void CarDirt::Clear()
    {
        if (has_dirt || has_wear || mark_count)
        {
            clear_layer(false);
            clear_layer(true);
        }
    }

    void CarDirt::Wash()
    {
        clear_layer(false);
    }

    void CarDirt::Release()
    {
        command_count = 0;
        rain_version = ~0u;
        dirt_clock = 0.0f;
        clear_marks();
        rain_intensity = 0.0f;
        estimate = {};
        has_dirt = has_wear = false;
        ++dirt_version;
        ++wear_version;
    }

    bool CarDirt::IsActive()
    {
        return CarRain::IsActive() && rain_version == CarRain::GetVersion();
    }

    float CarDirt::GetCoverage()
    {
        // Overlapping tracks revisit the same lower fraction of the vehicle.
        const float reach = 0.45f;
        return min(1.0f, estimate.dirt + reach * (1.0f - expf(-marked_area / (max(estimate.area, 1.0f) * reach))));
    }

    float CarDirt::GetDamage(float depth)
    {
        return depth >= 0.85f ? estimate.steel : estimate.cut;
    }
}
