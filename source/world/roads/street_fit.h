// Copyright(c) 2015-2027 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "../world.h"
#include "../entity.h"
#include "../components/spline.h"
#include "../components/terrain.h"
#include "../components/render.h"
#include "../components/physics.h"
#include "../../rendering/materials/material.h"
#include "../../resource/resource_cache.h"
#include "../../geometry/mesh.h"
#include "../../geometry/generated_cache.h"
#include "../../core/thread_pool.h"
#include "../../core/engine.h"
#include "../../core/stopwatch.h"
#include "../../profiling/profiler.h"
#include "../../rhi/vertex.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

// Seats buildings against the finished sidewalk and paves whatever is left between the two.
// A building faces the street along its local -z. Fit() moves it, the tag "street_lot" keeps its paving.
// street_snap.h calls it by itself whenever a building is placed or moved or a road changes.
namespace spartan::street_fit
{
    using namespace math;

    inline constexpr const char* lot_tag  = "street_lot";
    inline constexpr const char* free_tag = "street_free"; // stays wherever it is put
    inline constexpr float reach          = 22.0f;  // farthest sidewalk a front is pulled to
    inline constexpr float reach_height   = 8.0f;   // a street farther above or below than this belongs to someone else
    inline constexpr float reach_far      = 12.0f;  // unless it runs right past the front, on the ground
    inline constexpr float side_reach     = 7.0f;   // a corner building is paved round to the side street within this
    inline constexpr float max_turn       = 14.0f * deg_to_rad;
    inline constexpr float step_rise      = 0.17f;
    inline constexpr float step_run       = 0.30f;
    inline constexpr float street_cell    = 16.0f;
    inline constexpr float lot_cell       = 64.0f;
    inline constexpr float paving_cell    = 128.0f;
    inline constexpr uint32_t probe_count = 9;
    inline constexpr uint32_t facade_bins = 32;
    inline constexpr float bare_apron     = 2.0f;   // a house without a forecourt gets this much pavement on a road without a sidewalk
    inline constexpr float front_clearance = 5.0f;  // no guardrail this close to a front
    inline constexpr float facade_reach   = 4.0f;   // deepest recess that is paved up to the wall

    inline uint64_t cell_key(float x, float z, float size)
    {
        const uint32_t cx = static_cast<uint32_t>(static_cast<int32_t>(floorf(x / size)));
        const uint32_t cz = static_cast<uint32_t>(static_cast<int32_t>(floorf(z / size)));
        return (static_cast<uint64_t>(cx) << 32) | cz;
    }

    // the outer line of every sidewalk, or of the shoulder where a road has none
    struct Edge
    {
        Vector3 a;
        Vector3 b;
        bool bare = false;  // no sidewalk, this is the shoulder
    };

    // a stretch of carriageway
    struct Lane
    {
        Vector3 a;
        Vector3 b;
        float half = 0.0f;
    };

    // Which pieces touch which cell. All of them go in at once, into two flat arrays, a list of its own
    // for every cell takes ten times as long to build.
    struct CellIndex
    {
        struct Item
        {
            int32_t x = 0;
            int32_t z = 0;
            uint32_t index = 0;
        };
        std::vector<uint32_t> starts;
        std::vector<Item> items;

        uint32_t Slot(int32_t x, int32_t z) const
        {
            const uint32_t hash = static_cast<uint32_t>(x) * 73856093u ^ static_cast<uint32_t>(z) * 19349663u;
            return (hash ^ (hash >> 15)) & static_cast<uint32_t>(starts.size() - 2);
        }

        // range(i) gives the cells of a piece, first and last in x, then in z
        template<typename Range>
        void Build(uint32_t count, Range&& range)
        {
            auto visit = [&](auto&& use)
            {
                for (uint32_t i = 0; i < count; i++)
                {
                    const std::array<int32_t, 4> r = range(i);
                    for (int32_t z = r[2]; z <= r[3]; z++)
                    {
                        for (int32_t x = r[0]; x <= r[1]; x++)
                        {
                            use(x, z, i);
                        }
                    }
                }
            };
            size_t total = 0;
            visit([&](int32_t, int32_t, uint32_t) { total++; });
            starts.assign(std::bit_ceil(std::max<size_t>(total, 16)) + 1, 0);
            items.resize(total);
            visit([&](int32_t x, int32_t z, uint32_t) { starts[Slot(x, z) + 1]++; });
            for (size_t i = 1; i < starts.size(); i++)
            {
                starts[i] += starts[i - 1];
            }
            std::vector<uint32_t> next(starts.begin(), starts.end() - 1);
            visit([&](int32_t x, int32_t z, uint32_t i) { items[next[Slot(x, z)]++] = {x, z, i}; });
        }

        // in the order the pieces were added, stops when visit returns true
        template<typename Visit>
        bool Any(int32_t x, int32_t z, Visit&& visit) const
        {
            if (items.empty())
            {
                return false;
            }
            const uint32_t slot = Slot(x, z);
            for (uint32_t i = starts[slot]; i < starts[slot + 1]; i++)
            {
                if (items[i].x == x && items[i].z == z && visit(items[i].index))
                {
                    return true;
                }
            }
            return false;
        }
    };

    struct Streets
    {
        std::vector<Lane> lanes;
        CellIndex lane_cells;
        std::vector<Edge> edges;
        CellIndex cells;

        static int32_t Cell(float value) { return static_cast<int32_t>(floorf(value / street_cell)); }

        // call once the edges and the lanes are complete
        void IndexEdges()
        {
            cells.Build(static_cast<uint32_t>(edges.size()), [this](uint32_t i) -> std::array<int32_t, 4>
            {
                const Vector3& a = edges[i].a;
                const Vector3& b = edges[i].b;
                return {Cell(std::min(a.x, b.x)), Cell(std::max(a.x, b.x)), Cell(std::min(a.z, b.z)), Cell(std::max(a.z, b.z))};
            });
        }

        void IndexLanes()
        {
            lane_cells.Build(static_cast<uint32_t>(lanes.size()), [this](uint32_t i) -> std::array<int32_t, 4>
            {
                const Vector3& a = lanes[i].a;
                const Vector3& b = lanes[i].b;
                const float half = lanes[i].half;
                return {Cell(std::min(a.x, b.x) - half), Cell(std::max(a.x, b.x) + half), Cell(std::min(a.z, b.z) - half), Cell(std::max(a.z, b.z) + half)};
            });
        }

        // the terrain's own test counts paving as road, a plot would never be free again
        bool OnRoad(const Vector3& p) const
        {
            return lane_cells.Any(Cell(p.x), Cell(p.z), [&](uint32_t index)
            {
                const Lane& lane = lanes[index];
                const float ex   = lane.b.x - lane.a.x;
                const float ez   = lane.b.z - lane.a.z;
                const float s    = std::clamp(((p.x - lane.a.x) * ex + (p.z - lane.a.z) * ez) / std::max(ex * ex + ez * ez, 1e-6f), 0.0f, 1.0f);
                const float dx   = lane.a.x + ex * s - p.x;
                const float dz   = lane.a.z + ez * s - p.z;
                return dx * dx + dz * dz < lane.half * lane.half && fabsf(lane.a.y - p.y) < reach_height;
            });
        }

        template<typename Visit>
        void Near(float min_x, float min_z, float max_x, float max_z, Visit&& visit) const
        {
            for (int32_t z = Cell(min_z); z <= Cell(max_z); z++)
            {
                for (int32_t x = Cell(min_x); x <= Cell(max_x); x++)
                {
                    cells.Any(x, z, [&](uint32_t index)
                    {
                        visit(edges[index]);
                        return false;
                    });
                }
            }
        }

        // closest edge in any direction, for telling a back row from a missed front
        bool Closest(const Vector3& p, float range, float& distance, float& height, Vector3& direction) const
        {
            distance = range;
            bool hit = false;
            Near(p.x - range, p.z - range, p.x + range, p.z + range, [&](const Edge& edge)
            {
                const float ex = edge.b.x - edge.a.x;
                const float ez = edge.b.z - edge.a.z;
                const float s  = std::clamp(((p.x - edge.a.x) * ex + (p.z - edge.a.z) * ez) / std::max(ex * ex + ez * ez, 1e-6f), 0.0f, 1.0f);
                const float dx = edge.a.x + ex * s - p.x;
                const float dz = edge.a.z + ez * s - p.z;
                const float d  = sqrtf(dx * dx + dz * dz);
                if (d < distance)
                {
                    distance  = d;
                    height    = edge.a.y + (edge.b.y - edge.a.y) * s;
                    direction = d > 0.001f ? Vector3(dx / d, 0.0f, dz / d) : Vector3::Zero;
                    hit       = true;
                }
            });
            return hit;
        }

        // first edge crossed on the way out of the lot, in plan
        bool Cast(const Vector3& origin, const Vector3& direction, float range, float& distance, float& height, float height_limit = reach_height, bool* bare = nullptr) const
        {
            distance = range;
            bool hit = false;
            const Vector3 end = origin + direction * range;
            Near(std::min(origin.x, end.x), std::min(origin.z, end.z), std::max(origin.x, end.x), std::max(origin.z, end.z), [&](const Edge& edge)
            {
                const float ex    = edge.b.x - edge.a.x;
                const float ez    = edge.b.z - edge.a.z;
                const float cross = direction.x * ez - direction.z * ex;
                if (fabsf(cross) < 1e-6f)
                {
                    return;
                }
                const float ox = edge.a.x - origin.x;
                const float oz = edge.a.z - origin.z;
                const float t  = (ox * ez - oz * ex) / cross;
                const float s  = (ox * direction.z - oz * direction.x) / cross;
                const float y  = edge.a.y + (edge.b.y - edge.a.y) * s;
                if (t >= 0.0f && t < distance && s >= -0.001f && s <= 1.001f && fabsf(y - origin.y) < height_limit)
                {
                    distance = t;
                    height   = y;
                    hit      = true;
                    if (bare)
                    {
                        *bare = edge.bare;
                    }
                }
            });
            return hit;
        }
    };

    inline Streets CollectStreets()
    {
        // the roads are measured in parallel and put together in their own order
        struct Road
        {
            Spline* spline = nullptr;
            Matrix matrix;
            std::vector<Lane> lanes;
            std::vector<Edge> edges;
        };
        std::vector<Road> roads;
        for (Entity* entity : World::GetEntities())
        {
            Spline* spline = entity->GetComponent<Spline>();
            if (!spline || !entity->GetActive() || !spline->GetMeshEnabled() || spline->IsAttached() || spline->GetProfile() != SplineProfile::Road)
            {
                continue;
            }
            roads.push_back({spline, entity->GetMatrix()});
        }

        auto measure = [](Road& road)
        {
            Spline* spline       = road.spline;
            const auto& frames   = spline->GetRoadFrames();
            const Matrix& matrix = road.matrix;
            auto edge_at = [&](const SplineFrame& frame, float side)
            {
                const float width    = spline->GetRoadWidth() + (spline->GetRoadWidthEnd() - spline->GetRoadWidth()) * frame.t;
                const float sidewalk = spline->GetSidewalkEnabled() ? spline->GetSidewalkWidthAt(frame.t) : 0.0f;
                const float raise    = sidewalk > 0.0f ? spline->GetCurbHeight() * sidewalk / std::max(spline->GetSidewalkWidth(), 0.001f) : 0.0f;
                const float shoulder = sidewalk > 0.0f ? 0.0f : 0.8f;
                return matrix * (frame.position + frame.right * (width * 0.5f + sidewalk + shoulder) * side + frame.up * raise);
            };
            for (size_t i = 1; i < frames.size(); i++)
            {
                const Vector3 center = matrix * frames[i].position;
                road.lanes.push_back({matrix * frames[i - 1].position, center, (edge_at(frames[i], 1.0f) - center).Length()});
                // the junction patch draws this stretch with its own border
                if (spline->IsJunctionSegment(i - 1))
                {
                    continue;
                }
                for (float side : {-1.0f, 1.0f})
                {
                    road.edges.push_back({edge_at(frames[i - 1], side), edge_at(frames[i], side), !spline->GetSidewalkEnabled() || spline->GetSidewalkWidthAt(frames[i].t) < 0.3f});
                }
            }
            for (const auto& patch : spline->GetJunctionPatches())
            {
                for (size_t i = 0; i + 3 < patch.sidewalk_quads.size(); i += 4)
                {
                    const Vector3 across = patch.sidewalk_quads[i + 1] - patch.sidewalk_quads[i];
                    if (across.x * across.x + across.z * across.z > 0.01f)
                    {
                        road.edges.push_back({matrix * patch.sidewalk_quads[i + 1], matrix * patch.sidewalk_quads[i + 3], false});
                    }
                }
            }
        };
        if (!roads.empty())
        {
            ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
            {
                for (uint32_t i = begin; i < end; i++)
                {
                    measure(roads[i]);
                }
            }, static_cast<uint32_t>(roads.size()));
        }

        Streets streets;
        auto collect = [&](uint32_t kind)
        {
            for (const Road& road : roads)
            {
                if (kind == 0)
                {
                    streets.lanes.insert(streets.lanes.end(), road.lanes.begin(), road.lanes.end());
                }
                else
                {
                    streets.edges.insert(streets.edges.end(), road.edges.begin(), road.edges.end());
                }
            }
            kind == 0 ? streets.IndexLanes() : streets.IndexEdges();
        };
        // carriageways and sidewalks share nothing
        ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
        {
            for (uint32_t kind = begin; kind < end; kind++)
            {
                collect(kind);
            }
        }, 2);
        return streets;
    }

    inline uint64_t road_signature = 0;
    inline std::array<uint64_t, 2> road_signature_state = {};

    // Everything the street tools read from the roads as one number. Equal numbers mean equal roads, also in another
    // session, so it can name a saved result.
    inline uint64_t RoadSignature()
    {
        const std::array<uint64_t, 2> state = {Spline::GetRoadNetworkRevision(), World::GetAuthoredRevision()};
        if (state == road_signature_state)
        {
            return road_signature;
        }
        struct Road
        {
            Entity* entity = nullptr;
            Spline* spline = nullptr;
            uint64_t hash  = 0;
        };
        std::vector<Road> roads;
        for (Entity* entity : World::GetEntities())
        {
            Spline* spline = entity ? entity->GetComponent<Spline>() : nullptr;
            if (!spline || !entity->GetActive() || !spline->GetMeshEnabled() || spline->IsAttached() || spline->GetProfile() != SplineProfile::Road)
            {
                continue;
            }
            entity->GetMatrix(); // settled before the workers read it
            roads.push_back({entity, spline});
        }
        auto measure = [](Road& road)
        {
            const Spline* spline = road.spline;
            const auto& frames   = road.spline->GetRoadFrames();
            std::vector<float> sidewalks;
            std::vector<uint8_t> junctions;
            sidewalks.reserve(frames.size());
            junctions.reserve(frames.size());
            for (size_t i = 0; i < frames.size(); i++)
            {
                sidewalks.push_back(spline->GetSidewalkWidthAt(frames[i].t));
                junctions.push_back(spline->IsJunctionSegment(i));
            }
            generated_cache::Hash hash;
            hash.Add(frames.size());
            hash.Add(generated_cache::HashBytes(frames.data(), frames.size() * sizeof(SplineFrame)));
            hash.Add(generated_cache::HashBytes(sidewalks.data(), sidewalks.size() * sizeof(float)));
            hash.Add(generated_cache::HashBytes(junctions.data(), junctions.size()));
            hash.Add(road.entity->GetMatrix());
            hash.Add(spline->GetRoadWidth());
            hash.Add(spline->GetRoadWidthEnd());
            hash.Add(spline->GetSidewalkEnabled());
            hash.Add(spline->GetSidewalkWidth());
            hash.Add(spline->GetCurbHeight());
            for (const auto& patch : spline->GetJunctionPatches())
            {
                hash.Add(generated_cache::HashBytes(patch.sidewalk_quads.data(), patch.sidewalk_quads.size() * sizeof(Vector3)));
            }
            for (Entity* point : road.entity->GetChildren())
            {
                if (!point->GetObjectName().starts_with("spline_point_"))
                {
                    continue;
                }
                hash.Add(uint8_t(1));
                for (const std::string& tag : point->GetTags())
                {
                    if (tag.starts_with("road_node_"))
                    {
                        hash.Add(tag);
                    }
                }
            }
            road.hash = hash.value;
        };
        if (!roads.empty())
        {
            ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
            {
                for (uint32_t i = begin; i < end; i++)
                {
                    measure(roads[i]);
                }
            }, static_cast<uint32_t>(roads.size()));
        }
        generated_cache::Hash hash;
        for (const Road& road : roads)
        {
            hash.Add(road.hash);
        }
        road_signature       = hash.value;
        road_signature_state = state;
        return road_signature;
    }

    // where the building meets the ground, in mesh space
    struct Footprint
    {
        float min_x = 0.0f;
        float max_x = 0.0f;
        float front = 0.0f;
        float back  = 0.0f;
        float sill  = 0.0f;  // height of its own paving at the front edge
        float valid = 0.0f;
        float height = 0.0f;
        Quaternion turn = Quaternion::Identity;  // from the entity to the house in it, an arcade stands sideways in its prefab
        std::array<float, facade_bins> facade = {};  // how far behind the front edge the building really starts, left to right

        float Recess(float x) const
        {
            const float f = std::clamp((x - min_x) / std::max(max_x - min_x, 0.001f), 0.0f, 0.9999f);
            return facade[static_cast<uint32_t>(f * facade_bins)];
        }
    };

    // steps, posts and planters stand out from the wall, the paving has to run past them up to the wall itself
    inline void MeasureFacade(Footprint& print, const std::vector<RHI_Vertex_PosTexNorTan>& vertices, const std::vector<uint32_t>& indices)
    {
        std::array<float, facade_bins> nearest;
        nearest.fill(facade_reach);
        const float bin = (print.max_x - print.min_x) / facade_bins;
        for (size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            // cut the triangle to the band just above the ground
            std::array<Vector3, 8> polygon;
            size_t count = 3;
            for (size_t k = 0; k < 3; k++)
            {
                polygon[k] = vertices[indices[i + k]].get_position();
            }
            for (float side : {1.0f, -1.0f})
            {
                const float limit = side > 0.0f ? -0.35f : 0.45f;
                std::array<Vector3, 8> kept;
                size_t kept_count = 0;
                for (size_t k = 0; k < count; k++)
                {
                    const Vector3& a = polygon[k];
                    const Vector3& b = polygon[(k + 1) % count];
                    const float da   = (a.y - limit) * side;
                    const float db   = (b.y - limit) * side;
                    if (da >= 0.0f)
                    {
                        kept[kept_count++] = a;
                    }
                    if ((da >= 0.0f) != (db >= 0.0f))
                    {
                        kept[kept_count++] = a + (b - a) * (da / (da - db));
                    }
                }
                polygon = kept;
                count   = kept_count;
            }
            for (size_t k = 0; k < count; k++)
            {
                Vector3 a = polygon[k];
                Vector3 b = polygon[(k + 1) % count];
                if (a.x > b.x)
                {
                    std::swap(a, b);
                }
                const int32_t first = std::clamp(static_cast<int32_t>((a.x - print.min_x) / bin), 0, static_cast<int32_t>(facade_bins) - 1);
                const int32_t last  = std::clamp(static_cast<int32_t>((b.x - print.min_x) / bin), 0, static_cast<int32_t>(facade_bins) - 1);
                for (int32_t n = first; n <= last; n++)
                {
                    const float x0 = std::clamp(print.min_x + n * bin, a.x, b.x);
                    const float x1 = std::clamp(print.min_x + (n + 1) * bin, a.x, b.x);
                    const float dx = b.x - a.x;
                    const float z0 = dx > 1e-4f ? a.z + (b.z - a.z) * (x0 - a.x) / dx : std::min(a.z, b.z);
                    const float z1 = dx > 1e-4f ? a.z + (b.z - a.z) * (x1 - a.x) / dx : std::min(a.z, b.z);
                    nearest[n]     = std::min(nearest[n], std::max(std::min(z0, z1) - print.front, 0.0f));
                }
            }
        }

        // anything up to about 3 m wide is an object in front of the wall, not the wall
        const int32_t width = std::clamp(static_cast<int32_t>(ceilf(1.6f / bin)), 1, static_cast<int32_t>(facade_bins) / 6);
        auto filter = [width](const std::array<float, facade_bins>& from, bool largest)
        {
            std::array<float, facade_bins> to;
            for (int32_t n = 0; n < static_cast<int32_t>(facade_bins); n++)
            {
                to[n] = from[n];
                for (int32_t k = std::max(n - width, 0); k <= std::min(n + width, static_cast<int32_t>(facade_bins) - 1); k++)
                {
                    to[n] = largest ? std::max(to[n], from[k]) : std::min(to[n], from[k]);
                }
            }
            return to;
        };
        print.facade = filter(filter(nearest, true), false);

        // no wall within reach, an open court or a garden keeps its own ground
        for (float& recess : print.facade)
        {
            recess = recess >= facade_reach - 0.01f ? 0.0f : recess;
        }
    }

    inline Footprint MeasureFootprint(const std::vector<RHI_Vertex_PosTexNorTan>& vertices, const std::vector<uint32_t>& indices)
    {
        Footprint print;
        print.min_x = print.front = FLT_MAX;
        print.max_x = print.back  = -FLT_MAX;
        for (const auto& vertex : vertices)
        {
            const Vector3 p = vertex.get_position();
            print.height    = std::max(print.height, p.y);
            if (p.y < -0.35f || p.y > 0.45f)
            {
                continue;
            }
            print.min_x = std::min(print.min_x, p.x);
            print.max_x = std::max(print.max_x, p.x);
            print.front = std::min(print.front, p.z);
            print.back  = std::max(print.back, p.z);
        }
        if (print.max_x - print.min_x < 1.5f || print.back - print.front < 1.5f)
        {
            return {};
        }
        for (const auto& vertex : vertices)
        {
            const Vector3 p = vertex.get_position();
            if (p.y > 0.0f && p.y <= 0.1f && p.z < print.front + 0.5f)
            {
                print.sill = std::max(print.sill, p.y);
            }
        }
        MeasureFacade(print, vertices, indices);
        print.valid = 1.0f;
        return print;
    }

    inline std::unordered_map<uint64_t, Footprint> footprints;
    inline std::unordered_map<std::string, uint64_t> footprint_keys;

    // the parts of a house, a prefab has one per material
    inline std::vector<Render*> HouseParts(Entity* entity)
    {
        std::vector<Entity*> entities;
        entity->GetDescendants(&entities);
        entities.insert(entities.begin(), entity);
        std::vector<Render*> parts;
        for (Entity* part : entities)
        {
            Render* render = part->GetComponent<Render>();
            if (render && render->GetMesh() && !render->HasInstancing() && (part == entity || part->IsPrefabOwned()))
            {
                parts.push_back(render);
            }
        }
        return parts;
    }

    inline uint64_t FootprintKey(const std::string& path, uint32_t vertex_count)
    {
        generated_cache::Hash hash;
        hash.Add(uint32_t(3));
        hash.Add(path);
        std::error_code error;
        const auto size = std::filesystem::file_size(path, error);
        hash.Add(static_cast<uint64_t>(error ? vertex_count : size));
        const auto time = std::filesystem::last_write_time(path, error);
        hash.Add(static_cast<int64_t>(error ? 0 : time.time_since_epoch().count()));
        return hash.value;
    }

    inline Footprint MeasureHouse(Entity* entity, const std::vector<Render*>& parts)
    {
        // the largest part tells which way the house stands
        const Quaternion back = entity->GetRotation().Inverse();
        Quaternion turn       = Quaternion::Identity;
        float largest         = 0.0f;
        for (Render* part : parts)
        {
            const Vector3 size  = part->GetBoundingBoxMesh().GetSize();
            const float volume  = size.x * size.y * size.z;
            const Quaternion to = back * part->GetEntity()->GetRotation();
            if (volume > largest && (to * Vector3(0.0f, 1.0f, 0.0f)).y > 0.999f)
            {
                largest = volume;
                turn    = to;
            }
        }

        std::vector<uint32_t> indices;
        std::vector<RHI_Vertex_PosTexNorTan> vertices;
        const Matrix to_entity = entity->GetMatrix().Inverted();
        const Quaternion unturn = turn.Inverse();
        for (Render* part : parts)
        {
            std::vector<uint32_t> part_indices;
            std::vector<RHI_Vertex_PosTexNorTan> part_vertices;
            part->GetGeometry(&part_indices, &part_vertices);
            const Matrix to_house = part->GetEntity()->GetMatrix() * to_entity;
            const uint32_t base   = static_cast<uint32_t>(vertices.size());
            for (const auto& vertex : part_vertices)
            {
                vertices.emplace_back(unturn * (to_house * vertex.get_position()), Vector2(0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), Vector3(1.0f, 0.0f, 0.0f));
            }
            for (uint32_t index : part_indices)
            {
                indices.push_back(base + index);
            }
        }
        Footprint print = MeasureFootprint(vertices, indices);
        print.turn      = turn;
        return print;
    }

    // decoding a mesh is slow, so the few numbers it yields are kept on disk
    inline const Footprint& GetFootprint(Entity* entity)
    {
        static const Footprint none;
        Render* render = entity->GetComponent<Render>();
        const bool own = render && render->GetMesh();
        if (!own && entity->GetPrefabFilePath().empty())
        {
            return none;
        }

        const std::string& path = own ? render->GetMesh()->GetResourceFilePath() : entity->GetPrefabFilePath();
        auto key = footprint_keys.find(path);
        if (key == footprint_keys.end())
        {
            key = footprint_keys.emplace(path, FootprintKey(path, own ? render->GetMesh()->GetVertexCount() : 0)).first;
        }
        auto found = footprints.find(key->second);
        if (found != footprints.end())
        {
            return found->second;
        }

        const auto cache = generated_cache::Path(World::GetResourceDirectory(), "street_footprints", key->second);
        std::vector<Footprint> cached;
        if (!generated_cache::Load(cache, key->second, cached) || cached.size() != 1)
        {
            const std::vector<Render*> parts = own ? std::vector<Render*>{render} : HouseParts(entity);
            if (parts.empty())
            {
                // its meshes are still on the way
                return none;
            }
            cached = {MeasureHouse(entity, parts)};
            generated_cache::Save(cache, key->second, cached);
        }
        return footprints.emplace(key->second, cached.front()).first->second;
    }

    // anything tagged as a building, and every house that is a prefab from a buildings folder
    inline bool IsBuilding(Entity* entity)
    {
        if (!entity || entity->IsTransient())
        {
            return false;
        }
        bool tagged = false;
        for (const std::string& tag : entity->GetTags())
        {
            if (tag == free_tag || tag == "world_layer")
            {
                return false;
            }
            tagged = tagged || tag == lot_tag || tag.rfind("building_", 0) == 0;
        }
        const std::string& path = entity->GetPrefabFilePath();
        if (tagged || path.find("buildings/") == std::string::npos)
        {
            return tagged;
        }
        const Footprint& print = GetFootprint(entity);
        const float width      = print.max_x - print.min_x;
        const float depth      = print.back - print.front;
        return print.valid != 0.0f && print.height > 2.5f && std::min(width, depth) > 4.0f && std::max(width, depth) < 60.0f;
    }

    // Everything IsBuilding could accept, in world order. A walk over the whole island costs tens of
    // milliseconds, so it happens only when authored content changes, never because grass streamed in.
    // The footprint is left out, a mesh that is still loading becomes a building later on.
    inline std::vector<uint64_t> building_ids;
    inline uint64_t building_revision = 0;
    inline const std::vector<Entity*>& BuildingCandidates()
    {
        static std::vector<Entity*> candidates;
        const uint64_t revision = World::GetAuthoredRevision();
        if (revision != building_revision)
        {
            building_revision = revision;
            building_ids.clear();
            for (Entity* entity : World::GetEntities())
            {
                if (!entity || entity->IsTransient())
                {
                    continue;
                }
                const auto& tags  = entity->GetTags();
                const bool tagged = std::any_of(tags.begin(), tags.end(), [](const std::string& tag) { return tag == lot_tag || tag.starts_with("building_"); });
                if (tagged || entity->GetPrefabFilePath().find("buildings/") != std::string::npos)
                {
                    building_ids.push_back(entity->GetObjectId());
                }
            }
        }
        World::GetEntitiesById(building_ids, candidates);
        return candidates;
    }

    struct Pose
    {
        Vector3 position;
        Quaternion rotation;
    };

    struct Lot
    {
        Entity* entity = nullptr;
        Footprint print;
        float scale        = 1.0f;
        float height_limit = reach_height;
        float apron        = 0.0f;
        Pose pose;

        Vector3 Point(float x, float y, float z) const { return PointAt(pose, x, y, z); }
        Vector3 PointAt(const Pose& at, float x, float y, float z) const { return at.position + at.rotation * (Vector3(x, y, z) * scale); }
        Vector3 Right() const   { return pose.rotation * Vector3(1.0f, 0.0f, 0.0f); }
        Vector3 Outward() const { return pose.rotation * Vector3(0.0f, 0.0f, -1.0f); }
        float Width() const     { return (print.max_x - print.min_x) * scale; }
    };

    inline bool MakeLot(Entity* entity, Lot& lot)
    {
        if (!entity || !entity->GetActive())
        {
            return false;
        }
        const Quaternion rotation = entity->GetRotation();
        const Vector3 up          = rotation * Vector3(0.0f, 1.0f, 0.0f);
        lot.print                 = GetFootprint(entity);
        if (lot.print.valid == 0.0f || up.y < 0.999f)
        {
            return false;
        }
        lot.entity = entity;
        lot.apron  = entity->GetPrefabFilePath().empty() ? 0.0f : bare_apron;
        lot.scale  = entity->GetScale().x;
        lot.pose   = {entity->GetPosition(), rotation * lot.print.turn};
        return lot.scale > 0.01f;
    }

    inline Quaternion EntityRotation(const Lot& lot, const Pose& pose)
    {
        return pose.rotation * lot.print.turn.Inverse();
    }

    inline void Seat(const Lot& lot, const Pose& pose)
    {
        lot.entity->SetPosition(pose.position);
        lot.entity->SetRotation(EntityRotation(lot, pose));
        lot.entity->AddTag(lot_tag);
    }

    // plan rectangle of a lot
    struct Box
    {
        Vector3 center;
        Vector3 right;
        Vector3 forward;
        float half_x = 0.0f;
        float half_z = 0.0f;

        bool Contains(const Vector3& p, float grow = 0.0f) const
        {
            const Vector3 d = p - center;
            return fabsf(d.x * right.x + d.z * right.z) < half_x + grow && fabsf(d.x * forward.x + d.z * forward.z) < half_z + grow;
        }
    };

    inline Box MakeBox(const Lot& lot, const Pose& pose)
    {
        Box box;
        const Footprint& p = lot.print;
        box.center  = lot.PointAt(pose, (p.min_x + p.max_x) * 0.5f, 0.0f, (p.front + p.back) * 0.5f);
        box.right   = pose.rotation * Vector3(1.0f, 0.0f, 0.0f);
        box.forward = pose.rotation * Vector3(0.0f, 0.0f, 1.0f);
        box.half_x  = (p.max_x - p.min_x) * 0.5f * lot.scale;
        box.half_z  = (p.back - p.front) * 0.5f * lot.scale;
        return box;
    }

    // how deep two rectangles overlap, zero when apart
    inline float Overlap(const Box& a, const Box& b)
    {
        const Vector3 d = b.center - a.center;
        float depth     = FLT_MAX;
        for (const Vector3& axis : {a.right, a.forward, b.right, b.forward})
        {
            auto radius = [&axis](const Box& box)
            {
                return fabsf(box.right.x * axis.x + box.right.z * axis.z) * box.half_x + fabsf(box.forward.x * axis.x + box.forward.z * axis.z) * box.half_z;
            };
            depth = std::min(depth, radius(a) + radius(b) - fabsf(d.x * axis.x + d.z * axis.z));
            if (depth <= 0.0f)
            {
                return 0.0f;
            }
        }
        return depth;
    }

    struct Lots
    {
        std::vector<Lot> lots;
        std::vector<Box> boxes;
        std::unordered_map<uint64_t, std::vector<uint32_t>> cells;

        void Add(const Lot& lot)
        {
            const uint32_t index = static_cast<uint32_t>(lots.size());
            lots.push_back(lot);
            boxes.push_back(MakeBox(lot, lot.pose));
            cells[cell_key(boxes.back().center.x, boxes.back().center.z, lot_cell)].push_back(index);
        }

        void Move(uint32_t index, const Pose& pose)
        {
            const uint64_t before = cell_key(boxes[index].center.x, boxes[index].center.z, lot_cell);
            lots[index].pose      = pose;
            boxes[index]          = MakeBox(lots[index], pose);
            const uint64_t after  = cell_key(boxes[index].center.x, boxes[index].center.z, lot_cell);
            if (before != after)
            {
                std::erase(cells[before], index);
                cells[after].push_back(index);
            }
        }

        template<typename Visit>
        void Near(const Vector3& p, uint32_t skip, Visit&& visit) const
        {
            for (int32_t z = -1; z <= 1; z++)
            {
                for (int32_t x = -1; x <= 1; x++)
                {
                    const auto found = cells.find(cell_key(p.x + x * lot_cell, p.z + z * lot_cell, lot_cell));
                    if (found == cells.end())
                    {
                        continue;
                    }
                    for (uint32_t index : found->second)
                    {
                        if (index != skip)
                        {
                            visit(index);
                        }
                    }
                }
            }
        }

        bool Occupied(const Vector3& p, uint32_t skip) const
        {
            bool inside = false;
            Near(p, skip, [&](uint32_t other) { inside = inside || boxes[other].Contains(p, -0.05f); });
            return inside;
        }
    };

    // the sidewalk as one front sees it
    struct View
    {
        uint32_t hits    = 0;
        float gap        = 0.0f;  // nearest point of the edge to the front, negative when the front is over it
        float gap_far    = 0.0f;
        float slope      = 0.0f;  // edge direction against the front, metres out per metre along
        float height     = 0.0f;  // edge height in front of the middle
        float height_min = 0.0f;
        float height_max = 0.0f;
        bool bare        = false; // mostly shoulder, no sidewalk
    };

    inline View Look(const Streets& streets, const Lot& lot, const Pose& pose)
    {
        View view;
        const float inset     = std::min((lot.print.back - lot.print.front) * lot.scale * 0.5f, 5.0f);
        const Vector3 outward = pose.rotation * Vector3(0.0f, 0.0f, -1.0f);
        struct Hit
        {
            float x, gap, y;
            bool bare;
        };
        std::vector<Hit> hits;
        const float width = lot.Width();
        for (uint32_t i = 0; i < probe_count; i++)
        {
            const float f = 0.03f + 0.94f * i / (probe_count - 1);
            const float x = lot.print.min_x + (lot.print.max_x - lot.print.min_x) * f;
            const Vector3 origin = lot.PointAt(pose, x, 0.0f, lot.print.front) - outward * inset;
            float distance = 0.0f, height = 0.0f;
            bool bare      = false;
            if (streets.Cast(origin, outward, reach + inset, distance, height, lot.height_limit, &bare))
            {
                hits.push_back({(f - 0.5f) * width, distance - inset, height, bare});
            }
        }
        if (hits.size() < 5)
        {
            return view;
        }

        // a ray that slips past a corner finds the wrong street
        std::vector<float> order;
        for (const Hit& hit : hits)
        {
            order.push_back(hit.gap);
        }
        std::nth_element(order.begin(), order.begin() + order.size() / 2, order.end());
        const float median = order[order.size() / 2];
        std::erase_if(hits, [&](const Hit& hit) { return fabsf(hit.gap - median) > 2.0f + width * 0.12f; });
        if (hits.size() < 5)
        {
            return view;
        }

        float mean_x = 0.0f, mean_gap = 0.0f, mean_y = 0.0f;
        view.gap = view.height_min = FLT_MAX;
        view.gap_far = view.height_max = -FLT_MAX;
        for (const Hit& hit : hits)
        {
            mean_x          += hit.x / hits.size();
            mean_gap        += hit.gap / hits.size();
            mean_y          += hit.y / hits.size();
            view.gap         = std::min(view.gap, hit.gap);
            view.gap_far     = std::max(view.gap_far, hit.gap);
            view.height_min  = std::min(view.height_min, hit.y);
            view.height_max  = std::max(view.height_max, hit.y);
        }
        float xx = 0.0f, xg = 0.0f, xy = 0.0f;
        for (const Hit& hit : hits)
        {
            xx += (hit.x - mean_x) * (hit.x - mean_x);
            xg += (hit.x - mean_x) * (hit.gap - mean_gap);
            xy += (hit.x - mean_x) * (hit.y - mean_y);
        }
        view.bare   = std::count_if(hits.begin(), hits.end(), [](const Hit& hit) { return hit.bare; }) * 2 > static_cast<int64_t>(hits.size());
        view.hits   = static_cast<uint32_t>(hits.size());
        view.slope  = xx > 0.01f ? xg / xx : 0.0f;
        view.height = mean_y - (xx > 0.01f ? xy / xx : 0.0f) * mean_x;
        return view;
    }

    enum class Verdict
    {
        Fitted,    // meets the sidewalk
        Partial,   // something is in the way, seated as close as it goes and paved the rest
        Blocked,   // no free place at the street
        Behind,    // another building stands between it and the street
        NoStreet   // nothing to face within reach
    };

    struct Result
    {
        Entity* entity  = nullptr;
        Verdict verdict = Verdict::NoStreet;
        View before;
        View after;
        Pose pose;
        float turned      = 0.0f;
        float moved       = 0.0f;
        float raised      = 0.0f;
        float level_error = 0.0f;  // front paving against the sidewalk, before
        uint32_t crowded  = 0;     // places turned down because of a neighbour
        uint32_t crossing = 0;     // and because they reach into a road

        // closest street from the middle of the building, whichever way it faces
        float street_distance = -1.0f;
        float street_height   = 0.0f;  // above the building
        float street_facing   = 0.0f;  // 1 straight ahead, 0 to the side, -1 behind
    };

    // the slab sits a third of the way up a sloping street, high enough that no door is buried
    inline float SeatHeight(const Lot& lot, const View& view)
    {
        return view.height + (view.height_max - view.height_min) * 0.17f - lot.print.sill * lot.scale + 0.005f;
    }

    inline float Setback(const Lot& lot, const Pose& pose, const View& view)
    {
        const float rise = pose.position.y + lot.print.sill * lot.scale - view.height;
        return 0.02f + (view.bare ? lot.apron : 0.0f) + std::clamp(ceilf(rise / step_rise) - 1.0f, 0.0f, 6.0f) * step_run;
    }

    inline bool OnStreet(const Streets& streets, const Lot& lot, const Pose& pose)
    {
        Box box     = MakeBox(lot, pose);
        box.half_x -= 0.15f;
        box.half_z -= 0.15f;
        const float r = box.half_x + box.half_z;
        bool crossed  = false;
        streets.Near(box.center.x - r, box.center.z - r, box.center.x + r, box.center.z + r, [&](const Edge& edge)
        {
            if (crossed || fabsf((edge.a.y + edge.b.y) * 0.5f - pose.position.y) > reach_height)
            {
                return;
            }
            // clip the edge to the rectangle
            const Vector3 d = edge.b - edge.a;
            const Vector3 o = edge.a - box.center;
            float t0 = 0.0f, t1 = 1.0f;
            auto clip = [&](const Vector3& axis, float half)
            {
                const float p = o.x * axis.x + o.z * axis.z;
                const float v = d.x * axis.x + d.z * axis.z;
                if (fabsf(v) < 1e-6f)
                {
                    return fabsf(p) < half;
                }
                const float a = (-half - p) / v;
                const float b = (half - p) / v;
                t0 = std::max(t0, std::min(a, b));
                t1 = std::min(t1, std::max(a, b));
                return t0 < t1;
            };
            crossed = clip(box.right, box.half_x) && clip(box.forward, box.half_z);
        });
        return crossed;
    }

    // a bridge passes a front without belonging to it, a street lies on the ground
    inline bool StreetOnGround(const Lot& lot, const View& view)
    {
        const Terrain* terrain = Terrain::FindActive();
        const Vector3 p        = lot.Point((lot.print.min_x + lot.print.max_x) * 0.5f, 0.0f, lot.print.front) + lot.Outward() * view.gap;
        float ground           = 0.0f;
        return !terrain || !terrain->SampleHeight(p.x, p.z, ground) || fabsf(ground - view.height) < 2.0f;
    }

    // the edge test misses a house that stands between both sidewalks
    inline bool OnRoad(const Streets& streets, const Lot& lot, const Pose& pose)
    {
        const Box box = MakeBox(lot, pose);
        for (float f : {0.0f, 0.5f, -0.5f})
        {
            if (streets.OnRoad(box.center + box.forward * (box.half_z * f)))
            {
                return true;
            }
        }
        return false;
    }

    // a placed building was just put there by hand, it finds a free place even when it was dropped on the road or on a neighbour
    inline Result FitLot(const Streets& streets, const Lots& all, uint32_t index, Lot lot, bool placed = false, float tolerance = 0.3f)
    {
        Result result;
        result.entity = lot.entity;
        result.pose   = lot.pose;
        result.before = Look(streets, lot, lot.pose);
        if (result.before.hits == 0)
        {
            lot.height_limit = reach_far;
            result.before    = Look(streets, lot, lot.pose);
            if (result.before.gap > reach * 0.6f)
            {
                result.before = {};
            }
        }
        if (result.before.hits && fabsf(result.before.height - lot.pose.position.y) > 3.0f && !StreetOnGround(lot, result.before))
        {
            result.before = {};
        }
        result.after = result.before;
        if (result.before.hits == 0)
        {
            Vector3 direction;
            float height = 0.0f;
            if (streets.Closest(all.boxes[index].center, 60.0f, result.street_distance, height, direction))
            {
                result.street_height = height - lot.pose.position.y;
                result.street_facing = direction.Dot(lot.Outward());
            }
            return result;
        }
        result.level_error = lot.pose.position.y + lot.print.sill * lot.scale - result.before.height;

        std::vector<std::pair<uint32_t, float>> neighbours;
        const Box start = MakeBox(lot, lot.pose);
        bool dropped_on = false;
        all.Near(all.boxes[index].center, index, [&](uint32_t other)
        {
            neighbours.emplace_back(other, Overlap(start, all.boxes[other]));
            dropped_on = dropped_on || (placed && neighbours.back().second > 1.0f);
        });

        // someone else has the frontage
        uint32_t screened = 0;
        for (float f : {0.2f, 0.5f, 0.8f})
        {
            const float x = lot.print.min_x + (lot.print.max_x - lot.print.min_x) * f;
            for (float d = 0.75f; d < result.before.gap; d += 0.75f)
            {
                if (all.Occupied(lot.Point(x, 0.0f, lot.print.front) + lot.Outward() * d, index))
                {
                    screened++;
                    break;
                }
            }
        }
        if (screened >= 2 && !dropped_on)
        {
            result.verdict = Verdict::Behind;
            return result;
        }

        const bool on_street_before = OnStreet(streets, lot, lot.pose);
        auto free = [&](const Pose& pose)
        {
            const Box box = MakeBox(lot, pose);
            for (const auto& [other, depth] : neighbours)
            {
                if (Overlap(box, all.boxes[other]) > (placed ? tolerance : std::max(depth, 0.05f)))
                {
                    result.crowded++;
                    return false;
                }
            }
            if (placed)
            {
                const bool clear = !OnStreet(streets, lot, pose) && !OnRoad(streets, lot, pose);
                result.crossing += clear ? 0 : 1;
                return clear;
            }
            return on_street_before || !OnStreet(streets, lot, pose);
        };

        auto settle = [&](float turn_share, float slide, float advance_share, Pose& pose, View& view)
        {
            pose = lot.pose;
            pose.position += lot.Right() * slide;
            float turned = 0.0f;
            for (uint32_t pass = 0; pass < 3; pass++)
            {
                view = Look(streets, lot, pose);
                if (view.hits == 0)
                {
                    return false;
                }
                const float limit = max_turn * turn_share;
                const float turn  = std::clamp(turned + atanf(view.slope), -limit, limit) - turned;
                if (fabsf(turn) > 0.0005f)
                {
                    // whichever way round brings the front onto the edge line
                    const Vector3 right = pose.rotation * Vector3(1.0f, 0.0f, 0.0f);
                    const Vector3 along = right * cosf(turn) + pose.rotation * Vector3(0.0f, 0.0f, -1.0f) * sinf(turn);
                    const Quaternion one = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), turn) * pose.rotation;
                    const Quaternion two = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), -turn) * pose.rotation;
                    pose.rotation = (one * Vector3(1.0f, 0.0f, 0.0f)).Dot(along) > (two * Vector3(1.0f, 0.0f, 0.0f)).Dot(along) ? one : two;
                    turned += turn;
                    view = Look(streets, lot, pose);
                    if (view.hits == 0)
                    {
                        return false;
                    }
                }
                pose.position.y = SeatHeight(lot, view);
                const float advance = view.gap - Setback(lot, pose, view);
                pose.position += pose.rotation * Vector3(0.0f, 0.0f, -1.0f) * (advance > 0.0f ? advance * advance_share : advance);
            }
            view = Look(streets, lot, pose);
            result.turned = turned;
            return view.hits != 0;
        };

        struct Attempt
        {
            float turn, slide, advance;
        };
        static constexpr Attempt attempts[] =
        {
            {1.0f, 0.0f, 1.0f}, {0.5f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f},
            {1.0f, 1.0f, 1.0f}, {1.0f, -1.0f, 1.0f}, {1.0f, 2.0f, 1.0f}, {1.0f, -2.0f, 1.0f}, {1.0f, 3.5f, 1.0f}, {1.0f, -3.5f, 1.0f},
            {0.0f, 2.0f, 1.0f}, {0.0f, -2.0f, 1.0f},
            {1.0f, 6.0f, 1.0f}, {1.0f, -6.0f, 1.0f}, {1.0f, 9.0f, 1.0f}, {1.0f, -9.0f, 1.0f}, {1.0f, 13.0f, 1.0f}, {1.0f, -13.0f, 1.0f},
            {1.0f, 18.0f, 1.0f}, {1.0f, -18.0f, 1.0f}, {1.0f, 24.0f, 1.0f}, {1.0f, -24.0f, 1.0f},
            {1.0f, 0.0f, 0.5f}, {0.0f, 0.0f, 0.5f}, {0.0f, 0.0f, 0.2f}, {0.0f, 0.0f, 0.0f}
        };
        for (const Attempt& attempt : attempts)
        {
            Pose pose;
            View view;
            if (!placed && fabsf(attempt.slide) > 4.0f)
            {
                continue;
            }
            if (settle(attempt.turn, attempt.slide, attempt.advance, pose, view) && free(pose))
            {
                result.pose    = pose;
                result.after   = view;
                result.verdict = attempt.advance == 1.0f ? Verdict::Fitted : Verdict::Partial;
                const Vector3 moved = pose.position - lot.pose.position;
                result.moved   = sqrtf(moved.x * moved.x + moved.z * moved.z);
                result.raised  = moved.y;
                return result;
            }
        }
        result.turned  = 0.0f;
        result.verdict = Verdict::Blocked;
        return result;
    }

    inline bool HasAnyTag(Entity* entity, const std::vector<std::string>& tags)
    {
        return std::any_of(tags.begin(), tags.end(), [entity](const std::string& tag) { return entity->HasTag(tag); });
    }

    // lots nearest their street choose first, so a back row never takes a front row's place. no tags means every building
    inline std::vector<Result> Fit(const std::vector<std::string>& tags, const Vector3& center, float radius, bool apply)
    {
        const Streets streets = CollectStreets();
        Lots all;
        for (Entity* entity : World::GetEntities())
        {
            Lot lot;
            if ((tags.empty() ? IsBuilding(entity) : HasAnyTag(entity, tags)) && MakeLot(entity, lot))
            {
                all.Add(lot);
            }
        }

        std::vector<std::pair<float, uint32_t>> order;
        for (uint32_t i = 0; i < all.lots.size(); i++)
        {
            const Vector3 offset = all.lots[i].pose.position - center;
            if (offset.x * offset.x + offset.z * offset.z <= radius * radius)
            {
                const View view = Look(streets, all.lots[i], all.lots[i].pose);
                order.emplace_back(view.hits ? view.gap : FLT_MAX, i);
            }
        }
        std::sort(order.begin(), order.end());

        std::vector<Result> results;
        for (const auto& [gap, index] : order)
        {
            Result result = FitLot(streets, all, index, all.lots[index]);
            if (result.verdict == Verdict::Fitted || result.verdict == Verdict::Partial)
            {
                all.Move(index, result.pose);
                if (apply)
                {
                    Seat(all.lots[index], result.pose);
                }
            }
            result.pose.rotation = EntityRotation(all.lots[index], result.pose);
            results.push_back(result);
        }
        return results;
    }

    struct Surface
    {
        std::vector<RHI_Vertex_PosTexNorTan> vertices;
        std::vector<uint32_t> indices;

        // a, b across and c, d the next row, lit from the side "facing" points to
        void Quad(Vector3 a, Vector3 b, Vector3 c, Vector3 d, const Vector3& facing, Vector2 ua, Vector2 ub, Vector2 uc, Vector2 ud)
        {
            Vector3 normal = (c - a).Cross(b - a);
            if (normal.LengthSquared() < 1e-8f)
            {
                normal = (d - a).Cross(b - a);
            }
            if (normal.LengthSquared() < 1e-8f)
            {
                normal = (c - a).Cross(d - a);
            }
            if (normal.LengthSquared() < 1e-8f)
            {
                return;
            }
            if (normal.Dot(facing) < 0.0f)
            {
                std::swap(a, b);
                std::swap(c, d);
                std::swap(ua, ub);
                std::swap(uc, ud);
                normal = -normal;
            }
            normal.Normalize();
            const Vector3 tangent = (c - a).LengthSquared() > 1e-8f ? (c - a).Normalized() : (d - b).Normalized();
            const uint32_t base   = static_cast<uint32_t>(vertices.size());
            vertices.emplace_back(a, ua, normal, tangent);
            vertices.emplace_back(b, ub, normal, tangent);
            vertices.emplace_back(c, uc, normal, tangent);
            vertices.emplace_back(d, ud, normal, tangent);
            indices.insert(indices.end(), {base, base + 2, base + 1, base + 1, base + 2, base + 3});
        }

        void Wall(const Vector3& a, const Vector3& b, float low_a, float low_b, const Vector3& facing)
        {
            const float length = (b - a).Length() * 0.5f;
            Quad(a, Vector3(a.x, low_a, a.z), b, Vector3(b.x, low_b, b.z), facing,
                Vector2(0.0f, 0.0f), Vector2((a.y - low_a) * 0.5f, 0.0f), Vector2(0.0f, length), Vector2((b.y - low_b) * 0.5f, length));
        }
    };

    // one cross section of the paving, from the sidewalk to the front of a building
    struct Section
    {
        Vector3 street;
        Vector3 front;
        float sill  = 0.0f;
        bool valid  = false;
    };

    inline Section MakeSection(const Streets& streets, const Vector3& front, const Vector3& outward, float inset)
    {
        Section section;
        float distance = 0.0f, height = 0.0f;
        if (!streets.Cast(front - outward * inset, outward, reach + inset, distance, height))
        {
            return section;
        }
        const float gap = distance - inset;
        if (gap < -0.3f || fabsf(height - front.y) > 3.0f)
        {
            return section;
        }
        // it slopes a little to meet the building, the rest of a difference is left to a wall or steps
        const float fall = std::max(gap, 0.0f) * 0.08f;
        section.sill     = front.y;
        section.street   = front + outward * gap;
        section.street.y = height;
        section.front    = Vector3(front.x, height + std::clamp(front.y - height, -fall - 0.03f, fall + 0.03f), front.z);
        section.valid    = true;
        return section;
    }

    inline void Pave(Surface& surface, const std::vector<Section>& sections, const Vector3& origin, const Vector3& outward, bool open_start, bool open_end)
    {
        const Vector3 up(0.0f, 1.0f, 0.0f);
        float along = 0.0f;
        for (size_t i = 1; i < sections.size(); i++)
        {
            const Section& a = sections[i - 1];
            const Section& b = sections[i];
            const float next = along + Vector3(b.front.x - a.front.x, 0.0f, b.front.z - a.front.z).Length();
            if (a.valid && b.valid)
            {
                const Vector3 a0 = a.street - origin, a1 = a.front - origin, b0 = b.street - origin, b1 = b.front - origin;
                const float wa = (a.front - a.street).Length() * 0.5f;
                const float wb = (b.front - b.street).Length() * 0.5f;
                surface.Quad(a0, a1, b0, b1, up, Vector2(0.0f, along * 0.5f), Vector2(wa, along * 0.5f), Vector2(0.0f, next * 0.5f), Vector2(wb, next * 0.5f));
                // the paving stands above the building's own ground, face the drop
                if (a.front.y > a.sill + 0.02f || b.front.y > b.sill + 0.02f)
                {
                    surface.Wall(a1, b1, std::min(a.sill, a.front.y) - origin.y - 0.25f, std::min(b.sill, b.front.y) - origin.y - 0.25f, -outward);
                }
                const Vector3 side = (b.front - a.front).Normalized();
                if ((i == 1 && open_start) || (i > 1 && !sections[i - 2].valid))
                {
                    surface.Wall(a0, a1, a0.y - 1.5f, a1.y - 1.5f, -side);
                }
                if ((i + 1 == sections.size() && open_end) || (i + 1 < sections.size() && !sections[i + 1].valid))
                {
                    surface.Wall(b0, b1, b0.y - 1.5f, b1.y - 1.5f, side);
                }
            }
            along = next;
        }
    }

    // from the sidewalk up to a front that stands above it
    inline void Steps(Surface& surface, const Section& section, const Vector3& origin, const Vector3& right, const Vector3& outward)
    {
        const float rise = section.sill - section.front.y;
        if (!section.valid || rise < 0.12f || rise > 2.0f)
        {
            return;
        }
        const uint32_t count = static_cast<uint32_t>(ceilf(rise / step_rise));
        const float half     = 1.2f;
        for (uint32_t i = 1; i < count; i++)
        {
            const float top   = section.sill - rise * i / count;
            const float inner = (i - 1) * step_run;
            const float outer = i * step_run;
            const Vector3 base(section.front.x - origin.x, 0.0f, section.front.z - origin.z);
            auto corner = [&](float side, float out)
            {
                Vector3 p = base + right * (half * side) + outward * out;
                p.y = top - origin.y;
                return p;
            };
            const Vector3 a = corner(-1.0f, inner), b = corner(-1.0f, outer), c = corner(1.0f, inner), d = corner(1.0f, outer);
            const float low = section.front.y - origin.y - 0.3f;
            surface.Quad(a, b, c, d, Vector3(0.0f, 1.0f, 0.0f), Vector2(0.0f, 0.0f), Vector2(step_run * 0.5f, 0.0f), Vector2(0.0f, half), Vector2(step_run * 0.5f, half));
            surface.Wall(b, d, low, low, outward);
            surface.Wall(a, b, low, low, -right);
            surface.Wall(c, d, low, low, right);
        }
    }

    inline void PaveLot(const Streets& streets, const Lots& all, uint32_t index, const Vector3& origin, Surface& surface)
    {
        const Lot& lot        = all.lots[index];
        const Vector3 outward = lot.Outward();
        const Vector3 right   = lot.Right();
        const float inset     = std::min((lot.print.back - lot.print.front) * lot.scale * 0.5f, 2.0f);
        auto corner = [](const Lot& of, float x) { return of.Point(x, of.print.sill, of.print.front); };
        auto section_at = [&](const Vector3& front, const Vector3& out, float back)
        {
            Section section = MakeSection(streets, front, out, back);
            // never across a neighbour's plot
            for (float f : {0.25f, 0.5f, 0.75f})
            {
                section.valid = section.valid && !all.Occupied(section.front + (section.street - section.front) * f, index);
            }
            return section;
        };

        // carry the paving over to the next building in the row
        uint32_t next    = UINT32_MAX;
        bool previous    = false;
        float nearest    = 7.0f;
        const Vector3 end = corner(lot, lot.print.max_x);
        const Vector3 start = corner(lot, lot.print.min_x);
        all.Near(all.boxes[index].center, index, [&](uint32_t other)
        {
            const Lot& candidate = all.lots[other];
            if (!candidate.entity->HasTag(lot_tag) || candidate.Outward().Dot(outward) < 0.8f)
            {
                return;
            }
            const Vector3 gap      = corner(candidate, candidate.print.min_x) - end;
            const Vector3 gap_back = corner(candidate, candidate.print.max_x) - start;
            const float distance   = Vector3(gap.x, 0.0f, gap.z).Length();
            if (distance < nearest && fabsf(gap.y) < 1.5f && gap.Dot(right) > -0.5f)
            {
                nearest = distance;
                next    = other;
            }
            previous = previous || (Vector3(gap_back.x, 0.0f, gap_back.z).Length() < 7.0f && fabsf(gap_back.y) < 1.5f && gap_back.Dot(right) < 0.5f);
        });

        std::vector<Section> sections;
        const uint32_t count = std::max(static_cast<uint32_t>(ceilf(lot.Width() / 1.5f)), 2u);
        for (uint32_t i = 0; i <= count; i++)
        {
            const float x      = lot.print.min_x + (lot.print.max_x - lot.print.min_x) * i / count;
            const float recess = lot.print.Recess(x);
            sections.push_back(section_at(lot.Point(x, lot.print.sill, lot.print.front + recess), outward, inset));
        }
        Pave(surface, sections, origin, outward, !previous, next == UINT32_MAX);

        if (next != UINT32_MAX && nearest > 0.05f)
        {
            const Lot& neighbour   = all.lots[next];
            const Vector3 to       = corner(neighbour, neighbour.print.min_x);
            const Vector3 out      = (outward + neighbour.Outward()).Normalized();
            const uint32_t strips  = std::max(static_cast<uint32_t>(ceilf(nearest / 1.5f)), 1u);
            std::vector<Section> bridge;
            for (uint32_t i = 0; i <= strips; i++)
            {
                const float f = static_cast<float>(i) / strips;
                bridge.push_back(i == 0 ? sections.back() : section_at(end + (to - end) * f, (outward * (1.0f - f) + neighbour.Outward() * f).Normalized(), 0.3f));
            }
            Pave(surface, bridge, origin, out, false, false);
        }

        // a corner building meets the side street as well
        for (float side : {-1.0f, 1.0f})
        {
            if (side > 0.0f ? next != UINT32_MAX : previous)
            {
                continue;
            }
            const Vector3 out    = right * side;
            const float x        = side > 0.0f ? lot.print.max_x : lot.print.min_x;
            const float depth    = (lot.print.back - lot.print.front) * lot.scale;
            const Section& first = side > 0.0f ? sections.back() : sections.front();
            auto side_section    = [&](float along)
            {
                Section section = section_at(lot.Point(x, lot.print.sill, lot.print.front + along / lot.scale), out, 0.3f);
                section.valid   = section.valid && Vector3(section.street.x - section.front.x, 0.0f, section.street.z - section.front.z).Length() < side_reach;
                return section;
            };

            const uint32_t rows = std::max(static_cast<uint32_t>(ceilf(depth / 1.5f)), 1u);
            std::vector<Section> flank;
            for (uint32_t i = 0; i <= rows; i++)
            {
                flank.push_back(side_section(depth * i / rows));
            }
            if (!flank.front().valid)
            {
                continue;
            }
            Pave(surface, flank, origin, out, false, true);

            // the wedge between the two streets, swept along the front line until it reaches the side street
            const Section& turn  = flank.front();
            const float span     = Vector3(turn.street.x - turn.front.x, 0.0f, turn.street.z - turn.front.z).Length();
            const uint32_t steps = std::max(static_cast<uint32_t>(ceilf(span / 0.5f)), 1u);
            std::vector<Section> wedge;
            for (uint32_t i = 0; i <= steps; i++)
            {
                const float f    = static_cast<float>(i) / steps;
                Section section  = i == 0 && first.valid ? first : section_at(turn.front + (turn.street - turn.front) * f, outward, 0.3f);
                section.valid    = section.valid && Vector3(section.street.x - section.front.x, 0.0f, section.street.z - section.front.z).Length() < side_reach;
                section.front.y  = turn.front.y + (turn.street.y - turn.front.y) * f;
                section.sill     = section.front.y;
                wedge.push_back(section);
            }
            Pave(surface, wedge, origin, outward, false, false);
        }

        // buried under the slab, it only keeps terrain grass from growing through the building's own paving
        {
            const float y = -0.6f / lot.scale;
            surface.Quad(
                lot.Point(lot.print.min_x, y, lot.print.front) - origin, lot.Point(lot.print.max_x, y, lot.print.front) - origin,
                lot.Point(lot.print.min_x, y, lot.print.back) - origin, lot.Point(lot.print.max_x, y, lot.print.back) - origin,
                Vector3(0.0f, 1.0f, 0.0f), Vector2(0.0f, 0.0f), Vector2(1.0f, 0.0f), Vector2(0.0f, 1.0f), Vector2(1.0f, 1.0f)
            );
        }

        const float width = lot.Width();
        std::vector<float> doors = {0.5f};
        if (width > 20.0f)
        {
            doors = {1.0f / 6.0f, 0.5f, 5.0f / 6.0f};
        }
        for (float f : doors)
        {
            const float x = lot.print.min_x + (lot.print.max_x - lot.print.min_x) * f;
            Steps(surface, section_at(corner(lot, x), outward, inset), origin, right, outward);
        }
    }

    // the front line of every building at a street, a guardrail leaves it open
    struct Fronts
    {
        std::vector<std::pair<Vector3, Vector3>> lines;
        std::unordered_map<uint64_t, std::vector<uint32_t>> cells;
        uint64_t signature = 0;
        uint64_t revision  = 0;

        bool Near(const Vector3& p) const
        {
            const auto found = cells.find(cell_key(p.x, p.z, street_cell));
            if (found == cells.end())
            {
                return false;
            }
            return std::any_of(found->second.begin(), found->second.end(), [&](uint32_t index)
            {
                const auto& [a, b] = lines[index];
                const float ex     = b.x - a.x;
                const float ez     = b.z - a.z;
                const float s      = std::clamp(((p.x - a.x) * ex + (p.z - a.z) * ez) / std::max(ex * ex + ez * ez, 1e-6f), 0.0f, 1.0f);
                const float dx     = a.x + ex * s - p.x;
                const float dz     = a.z + ez * s - p.z;
                return dx * dx + dz * dz < front_clearance * front_clearance && fabsf(a.y - p.y) < 4.0f;
            });
        }
    };
    inline Fronts fronts;

    // true when a front came, went or moved
    inline bool UpdateFronts(const Lots& all)
    {
        generated_cache::Hash hash;
        for (const Lot& lot : all.lots)
        {
            hash.Add(lot.pose.position);
            hash.Add(lot.pose.rotation);
        }
        if (hash.value == fronts.signature)
        {
            return false;
        }
        fronts.signature = hash.value;
        fronts.revision++;
        fronts.lines.clear();
        fronts.cells.clear();
        for (const Lot& lot : all.lots)
        {
            const uint32_t index = static_cast<uint32_t>(fronts.lines.size());
            const Vector3 a      = lot.Point(lot.print.min_x, lot.print.sill, lot.print.front);
            const Vector3 b      = lot.Point(lot.print.max_x, lot.print.sill, lot.print.front);
            fronts.lines.emplace_back(a, b);
            const int32_t x1 = static_cast<int32_t>(floorf((std::max(a.x, b.x) + front_clearance) / street_cell));
            const int32_t z1 = static_cast<int32_t>(floorf((std::max(a.z, b.z) + front_clearance) / street_cell));
            for (int32_t z = static_cast<int32_t>(floorf((std::min(a.z, b.z) - front_clearance) / street_cell)); z <= z1; z++)
            {
                for (int32_t x = static_cast<int32_t>(floorf((std::min(a.x, b.x) - front_clearance) / street_cell)); x <= x1; x++)
                {
                    fronts.cells[cell_key((x + 0.5f) * street_cell, (z + 0.5f) * street_cell, street_cell)].push_back(index);
                }
            }
        }
        return true;
    }

    // every number of the lots that the street tools read, equal in another session when nothing moved
    inline uint64_t LotSignature(const Lots& all)
    {
        static_assert(sizeof(Footprint) == (11 + facade_bins) * sizeof(float) && sizeof(Pose) == 7 * sizeof(float)); // no gaps with random bytes
        generated_cache::BulkHash hash;
        for (const Lot& lot : all.lots)
        {
            hash.Add(lot.print);
            hash.Add(lot.scale);
            hash.Add(lot.apron);
            hash.Add(lot.pose);
            hash.Add(static_cast<uint32_t>(lot.entity->HasTag(lot_tag)));
        }
        return hash.Value();
    }

    inline Lots StreetLots()
    {
        Lots all;
        for (Entity* entity : World::GetEntitiesWithTag(lot_tag))
        {
            Lot lot;
            if (MakeLot(entity, lot))
            {
                all.Add(lot);
            }
        }
        return all;
    }

    struct Cell
    {
        uint64_t signature = 0;
        uint64_t entity_id = 0;
    };
    inline std::unordered_map<uint64_t, Cell> paving;
    inline Streets paving_streets;
    inline uint64_t paving_roads    = UINT64_MAX;
    inline uint64_t paving_root     = 0;
    inline float paving_wait        = 0.0f;
    inline std::array<uint64_t, 3> paving_state = {};

    inline void Clear()
    {
        paving.clear();
        paving_streets  = {};
        paving_roads    = UINT64_MAX;
        paving_root     = 0;
        paving_wait     = 0.0f;
        paving_state    = {};
        fronts          = {};
        footprints.clear();
        footprint_keys.clear();
        building_ids.clear();
        building_revision = 0;
        road_signature       = 0;
        road_signature_state = {};
    }

    inline const Streets& CurrentStreets()
    {
        const uint64_t roads = Spline::GetRoadNetworkRevision();
        if (roads != paving_roads)
        {
            paving_streets = CollectStreets();
            paving_roads   = roads;
        }
        return paving_streets;
    }

    // the expensive part, runs on the workers
    inline std::shared_ptr<Mesh> MeshPaving(Surface& surface)
    {
        if (surface.indices.empty())
        {
            return nullptr;
        }
        auto mesh = std::make_shared<Mesh>();
        mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PreserveSourceGeometry) | static_cast<uint32_t>(MeshFlags::PostProcessSkipCache));
        mesh->AddGeometry(surface.vertices, surface.indices);
        return mesh;
    }

    inline Entity* PublishPaving(Entity* root, const Vector3& origin, const std::shared_ptr<Mesh>& mesh)
    {
        const std::shared_ptr<Material> material = ResourceCache::GetByName<Material>("spline_concrete_pavers");
        if (!mesh || !material)
        {
            return nullptr;
        }
        Entity* entity = World::CreateEntity();
        entity->SetObjectName("street_paving");
        entity->SetTransient(true);
        entity->AddTag("terrain_no_scatter");
        entity->SetParent(root);
        entity->SetPosition(origin);
        mesh->SetObjectName("street_paving_" + std::to_string(entity->GetObjectId()));
        mesh->CreateGpuBuffers();
        Render* render = entity->AddComponent<Render>();
        render->SetOwnedMesh(mesh);
        render->SetMaterial(material);
        render->SetMaxRenderDistance(900.0f);
        render->SetMaxShadowDistance(60.0f);
        render->SetFlag(RenderFlags::ExcludeFromTerrainBlend);
        render->SetFlag(RenderFlags::PreserveCollisionGeometry);
        render->SetFlag(RenderFlags::ResidentRayProxy);
        Physics* physics = entity->AddComponent<Physics>();
        physics->SetStatic(true);
        physics->SetBodyType(BodyType::Mesh);
        return entity;
    }

    // rebuilds the paving of every block whose buildings or streets changed

    inline void UpdatePaving()
    {
        if (Spline::HasPendingRoadWork())
        {
            return;
        }
        SP_PROFILE_CPU_START("paving_lots");
        const Lots all = StreetLots();
        UpdateFronts(all);
        SP_PROFILE_CPU_END();
        if (all.lots.empty() && paving.empty())
        {
            return;
        }

        const uint64_t roads = Spline::GetRoadNetworkRevision();
        std::unordered_map<uint64_t, std::vector<uint32_t>> blocks;
        std::unordered_map<uint64_t, uint64_t> signatures;
        for (uint32_t i = 0; i < all.lots.size(); i++)
        {
            const Vector3& p = all.lots[i].pose.position;
            blocks[cell_key(p.x, p.z, paving_cell)].push_back(i);
        }
        for (const auto& [key, members] : blocks)
        {
            generated_cache::Hash hash;
            hash.Add(roads);
            for (uint32_t i : members)
            {
                hash.Add(all.lots[i].entity->GetObjectId());
                hash.Add(all.lots[i].pose.position);
                hash.Add(all.lots[i].pose.rotation);
                hash.Add(all.lots[i].scale);
            }
            signatures[key] = hash.value;
        }

        Entity* root = paving_root ? World::GetEntityById(paving_root) : nullptr;
        if (!root)
        {
            root = World::CreateEntity();
            root->SetObjectName("street_paving");
            root->SetTransient(true);
            paving_root = root->GetObjectId();
            paving.clear();
        }

        struct Job
        {
            uint64_t key = 0;
            Vector3 origin;
            Surface surface;
            std::shared_ptr<Mesh> mesh;
        };
        std::vector<Job> jobs;
        for (const auto& [key, signature] : signatures)
        {
            if (paving[key].signature != signature)
            {
                jobs.push_back({key, all.lots[blocks[key].front()].pose.position, {}});
            }
        }
        for (auto it = paving.begin(); it != paving.end();)
        {
            const auto found = signatures.find(it->first);
            if (found == signatures.end() || found->second != it->second.signature)
            {
                if (Entity* old = it->second.entity_id ? World::GetEntityById(it->second.entity_id) : nullptr)
                {
                    World::RemoveEntity(old);
                }
                it->second = {};
            }
            it = found == signatures.end() ? paving.erase(it) : std::next(it);
        }
        if (jobs.empty())
        {
            return;
        }

        const Stopwatch timer;
        // The paving of the whole world is kept on disk under everything it depends on. Raise the version when the rules
        // above change. A single block that changes while editing is worked out on the spot.
        const bool whole = World::IsPreparing() && jobs.size() == signatures.size();
        generated_cache::Hash key;
        key.Add(uint32_t(2)); // version
        key.Add(whole ? RoadSignature() : uint64_t(0));
        key.Add(LotSignature(all));
        const auto saved = generated_cache::Path(World::GetResourceDirectory(), "street_paving", key.value);
        struct SavedBlock
        {
            uint64_t key      = 0;
            uint32_t vertices = 0;
            uint32_t indices  = 0;
        };
        std::vector<SavedBlock> saved_blocks;
        std::vector<RHI_Vertex_PosTexNorTan> saved_vertices;
        std::vector<uint32_t> saved_indices;
        std::unordered_map<uint64_t, std::array<size_t, 3>> places; // of a block in the three lists
        bool known = whole && generated_cache::Load(saved, key.value, saved_blocks, saved_vertices, saved_indices) && saved_blocks.size() == jobs.size();
        if (known)
        {
            size_t vertex = 0, index = 0;
            for (size_t i = 0; i < saved_blocks.size(); i++)
            {
                places[saved_blocks[i].key] = {i, vertex, index};
                vertex += saved_blocks[i].vertices;
                index  += saved_blocks[i].indices;
            }
            known = vertex == saved_vertices.size() && index == saved_indices.size() && std::all_of(jobs.begin(), jobs.end(), [&](const Job& job) { return places.contains(job.key); });
        }

        SP_PROFILE_CPU_START("paving_surfaces");
        const Streets* streets = known ? nullptr : &CurrentStreets();
        ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
        {
            for (uint32_t i = begin; i < end; i++)
            {
                Job& job = jobs[i];
                if (known)
                {
                    const auto& [block, vertex, index] = places.at(job.key);
                    const auto vertices = saved_vertices.begin() + vertex;
                    const auto indices  = saved_indices.begin() + index;
                    job.surface.vertices.assign(vertices, vertices + saved_blocks[block].vertices);
                    job.surface.indices.assign(indices, indices + saved_blocks[block].indices);
                }
                else
                {
                    for (uint32_t lot : blocks.at(job.key))
                    {
                        PaveLot(*streets, all, lot, job.origin, job.surface);
                    }
                }
            }
        }, static_cast<uint32_t>(jobs.size()));
        // before the mesh is made, that reorders the lists
        if (whole && !known)
        {
            saved_blocks.clear();
            saved_vertices.clear();
            saved_indices.clear();
            for (const Job& job : jobs)
            {
                saved_blocks.push_back({job.key, static_cast<uint32_t>(job.surface.vertices.size()), static_cast<uint32_t>(job.surface.indices.size())});
                saved_vertices.insert(saved_vertices.end(), job.surface.vertices.begin(), job.surface.vertices.end());
                saved_indices.insert(saved_indices.end(), job.surface.indices.begin(), job.surface.indices.end());
            }
            generated_cache::Save(saved, key.value, saved_blocks, saved_vertices, saved_indices);
        }
        ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
        {
            for (uint32_t i = begin; i < end; i++)
            {
                jobs[i].mesh = MeshPaving(jobs[i].surface);
            }
        }, static_cast<uint32_t>(jobs.size()));
        SP_PROFILE_CPU_END();

        SP_PROFILE_CPU_START("paving_publish");
        size_t triangles = 0;
        for (Job& job : jobs)
        {
            triangles += job.surface.indices.size() / 3;
            Entity* entity     = PublishPaving(root, job.origin, job.mesh);
            paving[job.key]    = {signatures[job.key], entity ? entity->GetObjectId() : 0};
        }
        SP_PROFILE_CPU_END();
        // grass and plants stay off the new paving
        if (Terrain* terrain = Terrain::FindActive())
        {
            terrain->MarkSplinePropCarvesDirty();
        }
        SP_LOG_INFO("Street paving: %zu blocks %s, %zu buildings, %zu triangles, %.2f ms", jobs.size(), known ? "from the cache" : "built", all.lots.size(), triangles, timer.GetElapsedTimeMs());
    }

    inline void Tick(float dt)
    {
        if (Engine::IsFlagSet(EngineMode::Playing))
        {
            return;
        }
        paving_wait -= dt;
        if (paving_wait <= 0.0f)
        {
            paving_wait = 1.0f;
            // read before the update, whatever changes during it is seen next time
            const std::array<uint64_t, 3> state = {Entity::GetWatchedTransformRevision(), Spline::GetRoadNetworkRevision(), World::GetAuthoredRevision()};
            if (state != paving_state && !Spline::HasPendingRoadWork())
            {
                paving_state = state;
                UpdatePaving();
            }
        }
    }
}
