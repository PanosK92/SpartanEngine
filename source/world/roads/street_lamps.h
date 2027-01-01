// Copyright(c) 2015-2027 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "../world_systems.h"
#include "../prefab.h"
#include "../components/camera.h"
#include "../components/light.h"
#include "road_guardrail.h"
#include <numeric>
#include <optional>

// Street lamps stand along every road by themselves, none is placed by hand. A road is built-up where it has a
// pavement or where a house faces it, and is lit densely there. Between towns one row stands farther apart, behind the
// guardrail, and only lanes and tracks too narrow for traffic stay dark. The world names one prefab: its meshes are drawn as instances around the
// camera, and its light is the pattern for a fixed pool of real lights that sits in the lamps nearest to the camera.
// Every lamp past those is lit by distant_lamp.hlsl, which costs one draw for the whole world.
namespace spartan::street_lamps
{
    using namespace math;

    inline constexpr float cell_size       = 64.0f;
    inline constexpr float kerb_offset     = 0.45f;  // from the kerb onto the pavement
    inline constexpr float shoulder_offset = 0.85f;  // from the edge of a road without a pavement
    inline constexpr float country_offset  = 1.5f;   // behind the guardrail, which stands at 0.8
    inline constexpr float country_slope   = 2.0f;   // a lamp out of town may stand this far up or down the roadside
    inline constexpr float country_widest  = 40.0f;  // anything wider is an airfield, not a road
    inline constexpr float node_clearance  = 14.0f;  // signs and signals stand closer to the junction
    inline constexpr float lamp_clearance  = 16.0f;  // between the lamps of two roads that run into each other
    inline constexpr float end_inset       = 4.0f;   // the first and the last lamp of a stretch light the junctions
    inline constexpr float house_reach     = 18.0f;  // from the edge of the road to a house that belongs to it
    inline constexpr float slide_step      = 2.0f;
    inline constexpr int slide_steps       = 5;
    inline constexpr float draw_radius     = 350.0f; // the model
    inline constexpr float light_radius    = 400.0f; // the real light
    inline constexpr float dark_gap        = 90.0f;   // a street stays lit between two houses this far apart
    inline constexpr float redraw_distance = 40.0f;
    inline constexpr float fade_distance   = 100.0f; // the farthest lights of the pool come in over this
    inline constexpr float dark_lux        = 1500.0f;
    inline constexpr float bright_lux      = 2500.0f;
    inline constexpr float warm_up_time    = 2.5f;   // seconds
    inline constexpr uint32_t no_lamp      = UINT32_MAX;

    // how a piece of road is lit
    enum Lighting : uint8_t
    {
        Unlit,
        Country,
        Town
    };

    struct Lamp
    {
        Vector3 position;
        Vector3 facing; // level, towards the road
    };

    // one light of the prefab, a lamp has as many as it has lanterns
    struct Pattern
    {
        LightSettings settings;
        Vector3 offset;
        Quaternion rotation;
    };

    // the lights of one lamp
    struct PooledLamp
    {
        std::vector<uint64_t> lights; // one for every pattern
        uint32_t lamp = no_lamp;
        float fade    = 0.0f;
    };

    struct Part
    {
        uint64_t id = 0;
        std::shared_ptr<Material> glow; // its own copy, switched with the lamps
        float glow_strength = 0.0f;
    };

    inline std::vector<Lamp> lamps;
    inline std::unordered_map<uint64_t, std::vector<uint32_t>> cells;
    inline std::vector<Part> parts;
    inline std::vector<Pattern> patterns;
    inline std::vector<PooledLamp> pool;
    inline uint64_t root_id                    = 0;
    inline std::array<uint64_t, 3> built_state = {};
    inline uint64_t placed_key                 = 0; // everything the lamps were worked out from
    inline uint32_t placements                 = 0; // since the world loaded
    inline float rebuild_wait                  = 0.0f;
    inline float follow_wait                   = 0.0f;
    inline Vector3 drawn_from;
    inline bool redraw                         = true;
    inline bool dark                           = false;
    inline float level                         = 0.0f; // 0 off, 1 lit
    inline float applied_level                 = -1.0f;
    inline Renderer::DistantLampLight distant; // every lamp as one light
    inline float distant_intensity             = 0.0f;

    inline void Clear()
    {
        lamps.clear();
        cells.clear();
        parts.clear();
        patterns.clear();
        pool.clear();
        root_id       = 0;
        built_state   = {};
        placed_key    = 0;
        placements    = 0;
        rebuild_wait  = 0.0f;
        follow_wait   = 0.0f;
        redraw        = true;
        dark          = false;
        level         = 0.0f;
        applied_level = -1.0f;
        distant       = {};
        Renderer::SetDistantLamps({});
        Renderer::SetDistantLampLight(distant);
    }

    // props that already stand on the pavement, trees, benches and kiosks, and the houses and quays next to a road
    struct Obstacles
    {
        struct Box
        {
            float min_x, max_x, min_z, max_z, min_y, max_y;
        };
        struct Grid
        {
            static constexpr float size = 8.0f;
            std::vector<Box> boxes;
            std::unordered_map<uint64_t, std::vector<uint32_t>> cells;

            void Index()
            {
                for (uint32_t index = 0; index < boxes.size(); index++)
                {
                    const Box& box = boxes[index];
                    for (float z = floorf(box.min_z / size) * size; z <= box.max_z; z += size)
                    {
                        for (float x = floorf(box.min_x / size) * size; x <= box.max_x; x += size)
                        {
                            cells[street_fit::cell_key(x + size * 0.5f, z + size * 0.5f, size)].push_back(index);
                        }
                    }
                }
            }

            template<typename Test>
            const Box* Find(const Vector3& p, Test&& test) const
            {
                const auto found = cells.find(street_fit::cell_key(p.x, p.z, size));
                if (found == cells.end())
                {
                    return nullptr;
                }
                for (uint32_t index : found->second)
                {
                    const Box& box = boxes[index];
                    if (p.x > box.min_x && p.x < box.max_x && p.z > box.min_z && p.z < box.max_z && test(box))
                    {
                        return &box;
                    }
                }
                return nullptr;
            }
        };
        Grid props;
        Grid houses;
        Grid decks; // flat paving that is no terrain, a quay

        void Collect()
        {
            for (Entity* entity : World::GetEntities())
            {
                if (!entity || entity->IsTransient() || !entity->GetActive())
                {
                    continue;
                }
                Render* render = entity->GetComponent<Render>();
                if (!render || !render->GetMesh() || render->HasInstancing())
                {
                    continue;
                }
                const BoundingBox bounds = render->GetBoundingBoxMesh() * entity->GetMatrix();
                const Vector3 center     = bounds.GetCenter();
                const Vector3 extents    = bounds.GetExtents();
                if (!center.IsFinite() || !extents.IsFinite() || extents.y < 0.05f)
                {
                    continue;
                }
                const Vector3 low  = center - extents;
                const Vector3 high = center + extents;
                const float wide   = std::max(extents.x, extents.z);
                // some houses are no lots of the street, they are known by their size
                if (std::min(extents.x, extents.z) > 2.5f && wide < 40.0f && extents.y > 1.5f && extents.y < 20.0f && !entity->GetComponent<Terrain>() && !entity->GetComponent<Spline>())
                {
                    houses.boxes.push_back({low.x - house_reach, high.x + house_reach, low.z - house_reach, high.z + house_reach, low.y, high.y});
                }
                if (wide > 4.0f && wide < 400.0f && extents.y < 1.5f && !entity->GetComponent<Spline>())
                {
                    decks.boxes.push_back({low.x, high.x, low.z, high.z, low.y, high.y});
                }
                if (wide > 6.0f || extents.y < 0.2f)
                {
                    continue;
                }
                // a crown may reach over a lamp, its trunk may not touch it
                const float x = std::min(extents.x, 1.6f) + 0.35f;
                const float z = std::min(extents.z, 1.6f) + 0.35f;
                props.boxes.push_back({center.x - x, center.x + x, center.z - z, center.z + z, low.y, high.y});
            }
        }

        // the boxes say whether anything changed, the cells are only needed to place lamps
        void Index()
        {
            for (Grid* grid : {&props, &houses, &decks})
            {
                grid->Index();
            }
        }

        bool Blocked(const Vector3& p) const
        {
            return props.Find(p, [&](const Box& box) { return box.max_y > p.y + 0.4f && box.min_y < p.y + 6.0f; }) != nullptr;
        }

        bool HouseNear(const Vector3& p) const
        {
            return houses.Find(p, [&](const Box& box) { return box.min_y < p.y + 3.0f && box.max_y > p.y + 2.5f; }) != nullptr;
        }

        // the paving next to the road, level with it
        const Box* Deck(const Vector3& p) const
        {
            return decks.Find(p, [&](const Box& box) { return fabsf(box.max_y - p.y) < 0.5f; });
        }
    };

    struct Road
    {
        Spline* spline = nullptr;
        road_guardrail::Path path;
        std::vector<float> nodes; // distance of every junction along the road
        std::vector<Lamp> lamps;
        float width = 0.0f;
        uint64_t id = 0;
    };

    inline std::vector<Road> CollectRoads()
    {
        std::vector<Road> roads;
        std::vector<Entity*> entities;
        std::unordered_map<std::string, uint32_t> arms;
        for (Entity* entity : World::GetEntities())
        {
            Spline* spline = entity ? entity->GetComponent<Spline>() : nullptr;
            if (!spline || !entity->GetActive() || !spline->GetMeshEnabled() || spline->IsAttached() || spline->GetProfile() != SplineProfile::Road)
            {
                continue;
            }
            Road road;
            road.spline = spline;
            road.path   = road_guardrail::BuildPath(entity, spline);
            road.id     = entity->GetObjectId();
            for (const auto& station : road.path.stations)
            {
                road.width = std::max(road.width, station.half_width * 2.0f);
            }
            if (road.path.stations.size() < 2)
            {
                continue;
            }
            roads.push_back(std::move(road));
            entities.push_back(entity);
            size_t index       = 0;
            const size_t count = spline->GetControlPointCount();
            for (Entity* point : entity->GetChildren())
            {
                if (!point->GetObjectName().starts_with("spline_point_"))
                {
                    continue;
                }
                const uint32_t point_arms = index == 0 || index + 1 == count ? 1 : 2;
                index++;
                for (const std::string& tag : point->GetTags())
                {
                    if (tag.starts_with("road_node_"))
                    {
                        arms[tag] += point_arms;
                    }
                }
            }
        }
        for (size_t i = 0; i < roads.size(); i++)
        {
            const auto& stations = roads[i].path.stations;
            size_t index         = 0;
            const size_t count   = roads[i].spline->GetControlPointCount();
            for (Entity* point : entities[i]->GetChildren())
            {
                if (!point->GetObjectName().starts_with("spline_point_"))
                {
                    continue;
                }
                const float t = static_cast<float>(index++) / std::max<size_t>(1, count - 1);
                for (const std::string& tag : point->GetTags())
                {
                    if (const auto found = arms.find(tag); found != arms.end() && found->second >= 3)
                    {
                        auto station = std::lower_bound(stations.begin(), stations.end(), t, [](const road_guardrail::Station& s, float value) { return s.t < value; });
                        roads[i].nodes.push_back(station == stations.end() ? stations.back().distance : station->distance);
                        break;
                    }
                }
            }
        }
        return roads;
    }

    // the carriageways alone, a lamp may stand on a pavement but never in a lane
    inline street_fit::Streets CollectLanes(const std::vector<Road>& roads)
    {
        street_fit::Streets lanes;
        for (const Road& road : roads)
        {
            for (size_t i = 1; i < road.path.stations.size(); i++)
            {
                const auto& a = road.path.stations[i - 1];
                const auto& b = road.path.stations[i];
                lanes.lanes.push_back({a.center, b.center, std::max(a.half_width, b.half_width)});
            }
        }
        lanes.IndexLanes();
        return lanes;
    }

    inline void PlaceRoad(Road& road, const street_fit::Streets& lanes, const street_fit::Lots& lots, const Obstacles& obstacles, const Terrain* terrain, const world_systems::StreetLamps& settings)
    {
        using road_guardrail::Station;
        const float length      = road.path.Length();
        const float curb_height = road.spline->GetCurbHeight();
        const float pavement    = std::max(road.spline->GetSidewalkWidth(), 0.001f);

        auto built_up = [&](const Station& s)
        {
            if (s.sidewalk > 0.25f)
            {
                return true;
            }
            for (float side : {-1.0f, 1.0f})
            {
                if (obstacles.HouseNear(s.center + s.right * side * s.half_width))
                {
                    return true;
                }
                for (float reach : {3.0f, 9.0f})
                {
                    if (street_fit::fronts.Near(s.center + s.right * side * (s.half_width + reach)))
                    {
                        return true;
                    }
                }
            }
            return false;
        };
        std::vector<uint8_t> lighting(static_cast<size_t>(length / slide_step) + 2, Unlit);
        for (size_t i = 0, last = SIZE_MAX; i < lighting.size(); i++)
        {
            const Station s    = road.path.Sample(std::min(static_cast<float>(i) * slide_step, length));
            const float width  = s.half_width * 2.0f;
            const bool country = settings.country_spacing > 0.0f && width >= settings.country_width && width <= country_widest;
            lighting[i]        = built_up(s) ? Town : country ? Country : Unlit;
            if (lighting[i] == Town)
            {
                if (last != SIZE_MAX && static_cast<float>(i - last) * slide_step <= dark_gap)
                {
                    std::fill(lighting.begin() + last, lighting.begin() + i, uint8_t(Town));
                }
                last = i;
            }
        }
        auto lighting_at = [&](float distance)
        {
            return lighting[static_cast<size_t>(distance / slide_step)];
        };
        auto open = [&](const Station& s)
        {
            if (s.distance < 3.0f || length - s.distance < 3.0f || s.half_width < 1.5f)
            {
                return false;
            }
            for (float node : road.nodes)
            {
                if (fabsf(node - s.distance) < std::max(node_clearance, s.half_width * 1.8f))
                {
                    return false;
                }
            }
            const auto& stations = road.path.stations;
            const auto next      = std::lower_bound(stations.begin(), stations.end(), s.distance, [](const Station& a, float value) { return a.distance < value; });
            const size_t segment = static_cast<size_t>(std::max<ptrdiff_t>(next - stations.begin(), 1)) - 1;
            return !road.spline->IsJunctionSegment(segment) && lighting_at(s.distance) != Unlit;
        };
        auto stand = [&](float distance, float side) -> std::optional<Lamp>
        {
            const Station s     = road.path.Sample(distance);
            const bool paved    = s.sidewalk > 0.25f;
            const bool country  = lighting_at(s.distance) == Country;
            const Vector3 out   = s.right * side;
            Vector3 position    = s.center + out * (s.half_width + (paved ? std::min(kerb_offset, s.sidewalk * 0.5f) : country ? country_offset : shoulder_offset));
            if (paved)
            {
                position += s.up * (curb_height * std::min(s.sidewalk / pavement, 1.0f));
            }
            float ground = 0.0f;
            if (!paved && terrain && terrain->SampleHeight(position.x, position.z, ground))
            {
                // the slope of a cutting or the edge of a drop
                if (country && fabsf(ground - position.y) <= country_slope)
                {
                    position.y = ground - 0.05f;
                }
                else if (fabsf(ground - position.y) > 1.0f)
                {
                    const Obstacles::Box* deck = ground < position.y ? obstacles.Deck(position) : nullptr;
                    if (!deck)
                    {
                        return std::nullopt;
                    }
                    ground = deck->max_y;
                }
                position.y = std::max(position.y, ground);
            }
            for (const Vector3& probe : {position, position + s.forward * 1.2f, position - s.forward * 1.2f, position + out * 0.8f})
            {
                if (lanes.OnRoad(probe))
                {
                    return std::nullopt;
                }
            }
            if (lots.Occupied(position, UINT32_MAX) || obstacles.Blocked(position))
            {
                return std::nullopt;
            }
            Vector3 facing = -out;
            facing.y       = 0.0f;
            return Lamp{position, facing.LengthSquared() > 0.0001f ? facing.Normalized() : Vector3::Forward};
        };
        // the wanted place, or the closest free one along the road
        auto place = [&](float distance, float side)
        {
            for (int step = 0; step <= slide_steps * 2; step++)
            {
                const float slide = slide_step * static_cast<float>((step + 1) / 2) * (step % 2 ? 1.0f : -1.0f);
                const float at    = distance + slide;
                if (at < 0.0f || at > length || !open(road.path.Sample(at)))
                {
                    continue;
                }
                if (const auto lamp = stand(at, side))
                {
                    road.lamps.push_back(*lamp);
                    return true;
                }
            }
            return false;
        };

        const bool both_sides = road.width >= settings.both_sides_width;
        float side            = 1.0f;
        float start           = 0.0f;
        uint8_t kind          = Unlit;
        bool joined           = false; // the stretch goes on from a lit one of the other kind
        for (float d = 0.0f; d <= length + slide_step; d += slide_step)
        {
            const uint8_t next = d <= length && open(road.path.Sample(d)) ? lighting_at(d) : uint8_t(Unlit);
            if (next == kind)
            {
                continue;
            }
            if (kind != Unlit)
            {
                // from end to end, a junction needs its light the most, but the last lamp of a town already lights its edge
                const bool country  = kind == Country;
                const float spacing = country ? settings.country_spacing : settings.spacing;
                const float head    = country && joined ? spacing * 0.5f : end_inset;
                const float tail    = country && next != Unlit ? spacing * 0.5f : end_inset;
                const float stretch = d - slide_step - start;
                const float row     = stretch - head - tail;
                const bool crowded  = stretch < 8.0f || (country && row < 0.0f && (joined || next != Unlit));
                const int count     = crowded ? 0 : row < spacing * 0.5f ? 1 : static_cast<int>(std::round(row / spacing)) + 1;
                for (int i = 0; i < count; i++)
                {
                    const float at = count == 1 ? start + stretch * 0.5f : start + head + row * static_cast<float>(i) / static_cast<float>(count - 1);
                    if (country)
                    {
                        // one row that only changes sides where the roadside leaves no room for it
                        if (!place(at, side) && place(at, -side))
                        {
                            side = -side;
                        }
                    }
                    else if (both_sides)
                    {
                        place(at, 1.0f);
                        place(at, -1.0f);
                    }
                    else if (place(at, side) || place(at, -side))
                    {
                        side = -side;
                    }
                }
            }
            joined = kind != Unlit;
            start  = d;
            kind   = next;
        }
    }

    // Everything the lamps are worked out from as one number, it names their file. Raise the version when the rules change.
    inline uint64_t Fingerprint(const world_systems::StreetLamps& settings, const street_fit::Lots& lots, const Obstacles& obstacles, const Terrain* terrain)
    {
        auto add = [](generated_cache::Hash& hash, const auto& values)
        {
            hash.Add(values.size());
            hash.Add(generated_cache::HashBytes(values.data(), values.size() * sizeof(values[0])));
        };
        generated_cache::Hash hash;
        hash.Add(uint32_t(1)); // version
        hash.Add(settings.spacing);
        hash.Add(settings.both_sides_width);
        hash.Add(settings.country_spacing);
        hash.Add(settings.country_width);
        hash.Add(street_fit::RoadSignature());
        hash.Add(terrain ? terrain->GetGroundSignature() : uint64_t(0));
        add(hash, lots.boxes);
        add(hash, street_fit::fronts.lines);
        add(hash, obstacles.props.boxes);
        add(hash, obstacles.houses.boxes);
        add(hash, obstacles.decks.boxes);
        return hash.value;
    }

    inline void PlaceAll(const world_systems::StreetLamps& settings, const street_fit::Lots& lots, Obstacles& obstacles, const Terrain* terrain)
    {
        std::vector<Road> roads         = CollectRoads();
        const street_fit::Streets lanes = CollectLanes(roads);
        obstacles.Index();
        if (!roads.empty())
        {
            ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
            {
                for (uint32_t i = begin; i < end; i++)
                {
                    PlaceRoad(roads[i], lanes, lots, obstacles, terrain, settings);
                }
            }, static_cast<uint32_t>(roads.size()));
        }

        // where two roads share a stretch the wider one keeps its lamps
        std::sort(roads.begin(), roads.end(), [](const Road& a, const Road& b) { return a.width != b.width ? a.width > b.width : a.id < b.id; });
        lamps.clear();
        std::unordered_map<uint64_t, std::vector<uint32_t>> taken;
        for (const Road& road : roads)
        {
            const uint32_t first = static_cast<uint32_t>(lamps.size());
            for (const Lamp& lamp : road.lamps)
            {
                bool crowded = false;
                for (int z = -1; z <= 1 && !crowded; z++)
                {
                    for (int x = -1; x <= 1 && !crowded; x++)
                    {
                        const auto found = taken.find(street_fit::cell_key(lamp.position.x + x * lamp_clearance, lamp.position.z + z * lamp_clearance, lamp_clearance));
                        crowded = found != taken.end() && std::any_of(found->second.begin(), found->second.end(), [&](uint32_t other)
                        {
                            return other < first && Vector3::DistanceSquared(lamps[other].position, lamp.position) < lamp_clearance * lamp_clearance;
                        });
                    }
                }
                if (crowded)
                {
                    continue;
                }
                const uint32_t index = static_cast<uint32_t>(lamps.size());
                lamps.push_back(lamp);
                taken[street_fit::cell_key(lamp.position.x, lamp.position.z, lamp_clearance)].push_back(index);
            }
        }
    }

    inline void Place()
    {
        const Stopwatch timer;
        const world_systems::StreetLamps& settings = world_systems::GetConfig().street_lamps;
        const street_fit::Lots lots                = street_fit::StreetLots();
        const Terrain* terrain                     = Terrain::FindActive();
        Obstacles obstacles;
        obstacles.Collect();
        const uint64_t key = Fingerprint(settings, lots, obstacles, terrain);
        if (key == placed_key)
        {
            return;
        }
        placed_key       = key;
        const auto saved = generated_cache::Path(World::GetResourceDirectory(), "street_lamps", key);
        const bool known = generated_cache::Load(saved, key, lamps);
        if (!known)
        {
            PlaceAll(settings, lots, obstacles, terrain);
            // the lamps of a world as it loads, once more after the buildings found their street, but not every step of an edit
            if (placements < 2)
            {
                generated_cache::Save(saved, key, lamps);
            }
        }
        placements++;
        cells.clear();
        for (uint32_t i = 0; i < lamps.size(); i++)
        {
            cells[street_fit::cell_key(lamps[i].position.x, lamps[i].position.z, cell_size)].push_back(i);
        }
        for (PooledLamp& pooled : pool)
        {
            pooled.lamp = no_lamp;
        }
        // both lanterns of a lamp are one point from afar
        Vector3 lantern = Vector3::Zero;
        for (const Pattern& pattern : patterns)
        {
            lantern += pattern.offset / static_cast<float>(patterns.size());
        }
        std::vector<Vector4> lanterns;
        lanterns.reserve(lamps.size());
        for (const Lamp& lamp : lamps)
        {
            const Vector3 position = lamp.position + Quaternion::FromLookRotation(lamp.facing) * lantern;
            lanterns.emplace_back(position.x, position.y, position.z, 1.0f);
        }
        Renderer::SetDistantLamps(std::move(lanterns));
        redraw      = true;
        follow_wait = 0.0f;
        SP_LOG_INFO("Street lamps: %zu %s, %.2f ms", lamps.size(), known ? "from the cache" : "placed", timer.GetElapsedTimeMs());
    }

    template<typename Visit>
    inline void Near(const Vector3& center, float radius, Visit&& visit)
    {
        const float radius_squared = radius * radius;
        for (float z = floorf((center.z - radius) / cell_size) * cell_size; z <= center.z + radius; z += cell_size)
        {
            for (float x = floorf((center.x - radius) / cell_size) * cell_size; x <= center.x + radius; x += cell_size)
            {
                const auto found = cells.find(street_fit::cell_key(x + cell_size * 0.5f, z + cell_size * 0.5f, cell_size));
                if (found == cells.end())
                {
                    continue;
                }
                for (uint32_t index : found->second)
                {
                    const float distance_squared = Vector3::DistanceSquared(lamps[index].position, center);
                    if (distance_squared <= radius_squared)
                    {
                        visit(index, distance_squared);
                    }
                }
            }
        }
    }

    // the prefab's own entities become the batches, its lights only give the settings
    inline bool Prepare(const world_systems::StreetLamps& settings)
    {
        if (root_id && World::GetEntityById(root_id))
        {
            return !parts.empty();
        }
        parts.clear();
        patterns.clear();
        pool.clear();
        applied_level     = -1.0f;
        redraw            = true;
        distant           = {};
        distant_intensity = 0.0f;
        Entity* root  = World::CreateEntity();
        root->SetObjectName("street_lamps");
        root->SetTransient(true);
        root_id = root->GetObjectId();
        if (!Prefab::LoadFromFile(World::ResolveResourcePath(settings.prefab, settings.prefab), root))
        {
            return false;
        }
        std::vector<Entity*> entities;
        root->GetDescendants(&entities);
        for (Entity* entity : entities)
        {
            entity->SetTransient(true);
            if (Light* light = entity->GetComponent<Light>())
            {
                // thousands of lamps share the pool, a shadow map for each is out of the question
                Pattern pattern{light->GetSettings(), entity->GetPosition(), entity->GetRotation()};
                pattern.settings.flags &= ~static_cast<uint32_t>(LightFlags::Shadows | LightFlags::ShadowsScreenSpace);
                pattern.settings.flags |= static_cast<uint32_t>(LightFlags::NoFlare);
                patterns.push_back(pattern);
                distant.color      = light->GetColorEffective();
                distant.range      = std::max(distant.range, pattern.settings.range);
                distant.angle      = std::max(distant.angle, pattern.settings.angle);
                distant_intensity += light->GetIntensityRadiometric();
                entity->SetActive(false);
            }
            if (Render* render = entity->GetComponent<Render>())
            {
                render->SetFlag(RenderFlags::ExcludeFromTerrainBlend);
                render->SetMaxShadowDistance(60.0f);
                parts.push_back({entity->GetObjectId()});
                entity->SetActive(false);
            }
        }
        const size_t lit_lamps = patterns.empty() ? 0 : static_cast<size_t>(settings.lights) / patterns.size();
        for (size_t i = 0; i < lit_lamps; i++)
        {
            PooledLamp pooled;
            for (const Pattern& pattern : patterns)
            {
                Entity* entity = World::CreateEntity();
                entity->SetObjectName("street_lamp_light");
                entity->SetTransient(true);
                entity->SetParent(root);
                Light* light = entity->AddComponent<Light>();
                light->ApplySettings(pattern.settings);
                light->SetIntensity(0.0f);
                pooled.lights.push_back(entity->GetObjectId());
            }
            pool.push_back(std::move(pooled));
        }
        return !parts.empty();
    }

    inline void Update()
    {
        const world_systems::StreetLamps& settings = world_systems::GetConfig().street_lamps;
        if (settings.prefab.empty() || Spline::HasPendingRoadWork())
        {
            return;
        }
        Prepare(settings);
        const std::array<uint64_t, 3> state = {Spline::GetRoadNetworkRevision(), World::GetAuthoredRevision(), street_fit::fronts.revision};
        if (state != built_state)
        {
            built_state = state;
            Place();
        }
    }

    inline void Draw(const Vector3& eye)
    {
        std::vector<Instance> near_lamps;
        Near(eye, draw_radius + redraw_distance, [&](uint32_t index, float)
        {
            near_lamps.emplace_back().SetMatrix(Matrix(lamps[index].position, Quaternion::FromLookRotation(lamps[index].facing), Vector3::One));
        });
        bool complete = true;
        for (Part& part : parts)
        {
            Entity* entity = World::GetEntityById(part.id);
            Render* render = entity ? entity->GetComponent<Render>() : nullptr;
            if (!render || !render->GetMesh() || !render->GetMaterial())
            {
                complete = false;
                continue;
            }
            if (!part.glow && render->GetMaterial()->GetProperty(MaterialProperty::EmissiveFromAlbedo) > 0.0f)
            {
                part.glow_strength = render->GetMaterial()->GetProperty(MaterialProperty::EmissiveFromAlbedo);
                part.glow          = render->GetMaterial()->Clone("street_lamp_glow");
                render->SetMaterial(part.glow);
                applied_level = -1.0f;
            }
            // the pool lights the street, a glowing bulb in the ray scene would light it twice
            if (part.glow || render->GetMaterial()->IsTransparent())
            {
                render->SetFlag(RenderFlags::ExcludeFromRayTracing);
                render->SetFlag(RenderFlags::CastsShadows, false);
            }
            std::vector<Instance> instances = near_lamps;
            const Matrix& local             = entity->GetMatrix();
            if (!(local == Matrix::Identity))
            {
                const Matrix inverse = local.Inverted();
                for (Instance& instance : instances)
                {
                    instance.SetMatrix(local * instance.GetMatrix() * inverse);
                }
            }
            render->SetMaxRenderDistance(draw_radius + redraw_distance * 2.0f);
            entity->SetActive(!instances.empty());
            if (!instances.empty())
            {
                render->TakeInstances(std::move(instances));
            }
        }
        drawn_from = eye;
        redraw     = !complete;
    }

    // every light stays in its lamp for as long as that lamp is among the nearest
    inline void Follow(const Vector3& eye)
    {
        static std::vector<std::pair<float, uint32_t>> nearest;
        nearest.clear();
        Near(eye, light_radius, [&](uint32_t index, float distance_squared) { nearest.emplace_back(distance_squared, index); });
        float edge = light_radius;
        if (nearest.size() > pool.size())
        {
            std::nth_element(nearest.begin(), nearest.begin() + pool.size(), nearest.end());
            edge = sqrtf(nearest[pool.size()].first);
            nearest.resize(pool.size());
        }
        distant.fade_eye   = eye;
        distant.fade_start = edge - fade_distance;
        distant.fade_end   = edge;
        static std::unordered_map<uint32_t, float> wanted;
        wanted.clear();
        for (const auto& [distance_squared, index] : nearest)
        {
            wanted.emplace(index, std::clamp((edge - sqrtf(distance_squared)) / fade_distance, 0.0f, 1.0f));
        }
        for (PooledLamp& pooled : pool)
        {
            const auto found = wanted.find(pooled.lamp);
            pooled.fade      = found != wanted.end() ? found->second : 0.0f;
            if (found != wanted.end())
            {
                wanted.erase(found);
            }
            else
            {
                pooled.lamp = no_lamp;
            }
        }
        auto next = wanted.begin();
        for (PooledLamp& pooled : pool)
        {
            if (next == wanted.end())
            {
                break;
            }
            if (pooled.lamp != no_lamp)
            {
                continue;
            }
            pooled.lamp               = next->first;
            pooled.fade               = next->second;
            const Lamp& lamp          = lamps[pooled.lamp];
            const Quaternion rotation = Quaternion::FromLookRotation(lamp.facing);
            for (size_t i = 0; i < pooled.lights.size(); i++)
            {
                if (Entity* entity = World::GetEntityById(pooled.lights[i]))
                {
                    entity->SetPosition(lamp.position + rotation * patterns[i].offset);
                    entity->SetRotation(rotation * patterns[i].rotation);
                }
            }
            next++;
        }
    }

    inline void Tick(float dt)
    {
        const world_systems::StreetLamps& settings = world_systems::GetConfig().street_lamps;
        if (settings.prefab.empty() || World::IsLoadingFromFile())
        {
            return;
        }
        // roads only change while the world is edited
        rebuild_wait -= dt;
        if (rebuild_wait <= 0.0f && !Engine::IsFlagSet(EngineMode::Playing))
        {
            rebuild_wait = 1.0f;
            Update();
        }
        Camera* camera = World::GetCamera();
        if (!camera || !Prepare(settings))
        {
            return;
        }

        const float daylight = World::GetDaylightIlluminance();
        dark                 = daylight < (dark ? bright_lux : dark_lux);
        level                = std::clamp(level + (dark ? dt : -dt) / warm_up_time, 0.0f, 1.0f);

        const Vector3 eye = camera->GetEntity()->GetPosition();
        if (redraw || Vector3::DistanceSquared(eye, drawn_from) > redraw_distance * redraw_distance)
        {
            Draw(eye);
        }
        follow_wait        -= dt;
        const bool follow   = follow_wait <= 0.0f && (level > 0.0f || applied_level != 0.0f);
        if (follow)
        {
            follow_wait = 0.2f;
            Follow(eye);
        }
        if (follow || level != applied_level)
        {
            applied_level = level;
            for (const PooledLamp& pooled : pool)
            {
                for (size_t i = 0; i < pooled.lights.size(); i++)
                {
                    Entity* entity = World::GetEntityById(pooled.lights[i]);
                    Light* light   = entity ? entity->GetComponent<Light>() : nullptr;
                    if (!light)
                    {
                        continue;
                    }
                    const float intensity = patterns[i].settings.intensity_photometric * pooled.fade * level;
                    if (light->GetIntensityPhotometric() != intensity)
                    {
                        light->SetIntensity(intensity);
                        light->SetRange(patterns[i].settings.range);
                    }
                }
            }
            distant.intensity = distant_intensity * level;
            Renderer::SetDistantLampLight(distant);
            for (const Part& part : parts)
            {
                if (part.glow)
                {
                    part.glow->SetPropertyRuntime(MaterialProperty::EmissiveFromAlbedo, part.glow_strength * level);
                }
            }
        }
    }
}
