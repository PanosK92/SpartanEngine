/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========================
#include "pch.h"
#include "terrain.h"
#include "terrain_common.h"
#include "render.h"
#include "physics.h"
#include "camera.h"
#include "../entity.h"
#include "../world.h"
#include "../terrain/terrain_system.h"
#include "../terrain/terrain_placement.h"
#include "../terrain/river_network.h"
#include "../../geometry/mesh.h"
#include "../../rendering/materials/material.h"
#include "../../profiling/profiler.h"
#include "../../physics/physics_world.h"
#include "../../core/engine.h"
#include "../../core/progress_tracker.h"
#include "../../core/thread_pool.h"
#include "../../rendering/renderer.h"
#include <future>
//====================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

// terrain detail pages
//
// the coarse grid is one vertex every scale / density metres, 12.5 m on the island, far too coarse
// to hold a level pad the size of a house or the edge of a road, so every coarse cell something
// reshapes carries a page, a (n + 1)^2 grid of heights about a metre apart
//
// large cells reconstruct the local slope from a four by four stencil before grading the pads and
// roads. a page edge that borders a coarse cell is pinned to the coarse edge,
// which makes the two meshes meet without a step, the coarse vertices under the pages sink just far
// enough to stay hidden and the coarse collision gets a hole wherever a page is
//
// pages belong to cells and not to pads, two pads sharing a cell share one surface

namespace spartan
{
    using namespace terrain_common;

    namespace
    {
        // metres between page samples, rounded so a coarse cell holds whole subdivisions
        const float detail_sample_spacing = 1.0f;
        constexpr uint32_t detail_max_subdivisions = 32;
        // coarse cells per side of one detail render chunk
        const uint32_t detail_chunk_cells = 8;
        // how far the coarse mesh stays under the pages
        const float detail_sink = 0.03f;
        // a page leans its normals into the coarse ones over this distance from a coarse border, the
        // coarse mesh carries normals smoothed over a whole cell and the seam would show in the lighting
        const float detail_normal_blend = 3.0f;
        // a skirt hangs off every coarse border, float rounding between the two meshes can not open a crack
        const float detail_skirt = 0.25f;
        // steepest ground a pad ramp makes, run per metre of rise
        const float detail_ramp_run = 3.0f;
        // a road cell keeps the coarse triangles unless the graded page misses them by more than this
        // within detail_road_band of the road edge, further out the slopes are allowed to stay coarse
        const float detail_road_tolerance = 0.3f;
        const float detail_road_band      = 2.0f;
        // chunks either side of the camera's chunk whose road cells may carry pages
        const int32_t detail_road_window = 3;
        // metres from the camera within which a chunk's collision is cooked, static collision only wakes at 40 m
        const float detail_cook_distance = 150.0f;
        // chunk blocks per atlas row, common.hlsl terrain_detail_blocks_per_row reads the same layout
        const uint32_t detail_atlas_blocks_per_row = 16;

        // The GPU needs fine heights around the camera for grounded grass and
        // material blending. Distant house pads may have CPU pages across the
        // entire terrain, but should not determine the size of this texture.
        struct DetailAtlasWindow
        {
            int32_t center_x, center_z, radius;
            uint32_t width, height;

            DetailAtlasWindow(int32_t x, int32_t z, uint32_t subdivisions, uint32_t chunks_x, uint32_t chunks_z)
                : center_x(x), center_z(z)
            {
                // Aim for 512 fine samples either side, with at least one
                // extra chunk beyond the road window. Bound very small cells.
                const uint32_t samples = detail_chunk_cells * subdivisions;
                radius = clamp(static_cast<int32_t>((512u + samples - 1) / samples), detail_road_window + 1, 31);
                const uint32_t span = static_cast<uint32_t>(2 * radius + 1);
                width  = min(chunks_x, span);
                height = min(chunks_z, span);
            }

            bool contains(int32_t x, int32_t z) const
            {
                return center_x != INT32_MIN && abs(x - center_x) <= radius && abs(z - center_z) <= radius;
            }

            // No two visible chunks share a slot. The overlapping area keeps
            // the exact same coordinates when the window moves or wraps.
            uint32_t slot(uint32_t x, uint32_t z) const
            {
                return (z % height) * width + x % width;
            }
        };

        string detail_chunk_name(uint32_t x, uint32_t z)
        {
            return "terrain_detail_" + to_string(x) + "_" + to_string(z);
        }

        uint64_t detail_chunk_key(uint32_t x, uint32_t z)
        {
            return (static_cast<uint64_t>(z) << 32) | x;
        }

        bool reusable_detail(Entity* child, Mesh* mesh)
        {
            if (!child->IsTransient() || child->HasChildren() || !child->GetTags().empty() || !child->CanTickWithParallelRender())
                return false;
            Render* render = child->GetComponent<Render>();
            if (!render || render->GetMesh() != mesh || !render->HasFlag(RenderFlags::PreserveCollisionGeometry) ||
                render->HasInstancing() || !render->GetDecals().empty())
                return false;
            // A chunk at the world boundary needs the normal removal path to recompute the bounds.
            if (mesh)
            {
                const Vector3 low = render->GetBoundingBox().GetMin() - World::GetBoundingBox().GetMin();
                const Vector3 high = World::GetBoundingBox().GetMax() - render->GetBoundingBox().GetMax();
                if (low.x <= 0 || low.y <= 0 || low.z <= 0 || high.x <= 0 || high.y <= 0 || high.z <= 0)
                    return false;
            }
            Physics* physics = child->GetComponent<Physics>();
            return !physics || (physics->StreamsCollision() && physics->GetBodyType() == BodyType::Mesh && !physics->NeedsRunningPreTick());
        }

        float smooth_step(float t)
        {
            t = clamp(t, 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        // A monotone Hermite segment follows the slope across cell boundaries
        // without overshooting a crest, a valley floor or a flat road bench.
        struct TerrainCurve
        {
            float start, end, rise, m0, m1;

            void Set(float a, float b, float c, float d)
            {
                auto tangent = [](float l, float r)
                {
                    return l * r > 0.0f ? (2.0f * l * r) / (l + r) : 0.0f;
                };
                start = b;
                end = c;
                rise = c - b;
                m0 = tangent(b - a, rise);
                m1 = tangent(rise, d - c);
            }

            float Sample(float t) const
            {
                if (t <= 0.0f) return start;
                if (t >= 1.0f) return end;
                return start + t * (m0 + t * (3.0f * rise - 2.0f * m0 - m1 + t * (m0 + m1 - 2.0f * rise)));
            }
        };

        struct PadLocal
        {
            float cx        = 0.0f;
            float cz        = 0.0f;
            float hx        = 0.0f;
            float hz        = 0.0f;
            float yaw       = 0.0f;
            float cosine    = 1.0f;
            float sine      = 0.0f;
            float height    = 0.0f;
            float ramp      = 1.0f; // metres the ground takes to meet the pad
            float influence = 1.0f; // reach of the coarse paint, every cell within it carries a page
            float min_x     = 0.0f; // footprint bounds, a page only samples the pads whose ramp reaches it
            float min_z     = 0.0f;
            float max_x     = 0.0f;
            float max_z     = 0.0f;

            float OutsideDistance(float x, float z) const
            {
                const float dx = x - cx;
                const float dz = z - cz;
                const float ox = max(fabsf( dx * cosine + dz * sine) - hx, 0.0f);
                const float oz = max(fabsf(-dx * sine + dz * cosine) - hz, 0.0f);
                return sqrtf(ox * ox + oz * oz);
            }
        };

        // The worker owns a compact copy of the contributing road segments.
        // Indices preserve the original traversal order, including overlaps.
        struct DetailSegment
        {
            Vector3 points[2];
            float half_widths[2];
            float bed_drop, fill_margin, fill_slope, cut_slope, shoulder;
            float bridge; // one where masonry carries the road over a river
        };

        struct RoadCell
        {
            vector<uint32_t> grading, edge;
            bool enabled = false;
            bool operator==(const RoadCell&) const = default;
        };

        struct DetailPageInput
        {
            TerrainGridMapping mapping;
            int32_t rx0, rz0, region_w, cells_x, cells_z;
            vector<PadLocal> pads;
            vector<DetailSegment> roads;
            vector<RoadCell> cells;
            unordered_map<size_t, RoadCell> sparse;
            vector<uint8_t> want;
            vector<uint32_t> candidates;
            vector<float> stencil;
            shared_ptr<const RiverNetwork> rivers;

            vector<vector<float>> Build(bool refine_slopes, const vector<Vector3>& positions, const vector<Vector3>& seed, const unordered_set<uint32_t>& river_cut) const;

            // Only dense, refined requests are eligible. Compare actual inputs
            // so an edit, teleport or reshuffled window can never reuse old heights.
            bool Matches(const DetailPageInput& other) const
            {
                auto identical = [](const auto& a, const auto& b)
                {
                    return a.size() == b.size() && (a.empty() || memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0);
                };
                return !stencil.empty() && rivers == other.rivers && rx0 == other.rx0 && rz0 == other.rz0 && region_w == other.region_w &&
                    cells_x == other.cells_x && cells_z == other.cells_z && memcmp(&mapping, &other.mapping, sizeof(mapping)) == 0 &&
                    want == other.want && candidates == other.candidates && identical(stencil, other.stencil) &&
                    identical(pads, other.pads) && identical(roads, other.roads) && cells == other.cells;
            }
        };

        // A detail page is a regular grid. Reuse its absolute coordinates and
        // apply the same segment clipping and cut/fill envelopes as the dense grid.
        void grade_detail_page(const vector<DetailSegment>& roads, const RoadCell& cell, const TerrainGridMapping& mapping,
                               const float* xs, const float* zs, uint32_t n, float plateau, vector<float>& heights)
        {
            constexpr size_t capacity = (detail_max_subdivisions + 1) * (detail_max_subdivisions + 1);
            float high[capacity], low[capacity];
            fill_n(high, heights.size(), -numeric_limits<float>::max());
            fill_n(low, heights.size(), numeric_limits<float>::max());
            for (uint32_t index : cell.grading)
            {
                const auto& road = roads[index];
                const auto& [a, b] = road.points;
                const float reach = max(road.half_widths[0], road.half_widths[1]) + road.shoulder;
                const int32_t x0 = max(static_cast<int32_t>(floorf((min(a.x, b.x) - reach + mapping.offset_x) / mapping.scale_x)), 0);
                const int32_t x1 = min(static_cast<int32_t>(ceilf ((max(a.x, b.x) + reach + mapping.offset_x) / mapping.scale_x)), static_cast<int32_t>(n));
                const int32_t z0 = max(static_cast<int32_t>(floorf((min(a.z, b.z) - reach + mapping.offset_z) / mapping.scale_z)), 0);
                const int32_t z1 = min(static_cast<int32_t>(ceilf ((max(a.z, b.z) + reach + mapping.offset_z) / mapping.scale_z)), static_cast<int32_t>(n));
                if (x1 < x0) continue;
                for (int32_t z = z0; z <= z1; ++z)
                {
                    const size_t first = static_cast<size_t>(z) * (n + 1) + x0;
                    constrain_detail_row<false>(road, 0, xs + x0, zs[z], static_cast<uint32_t>(x1 - x0 + 1),
                        plateau, road.shoulder, high + first, low + first);
                }
            }
            for (size_t i = 0; i < heights.size(); ++i)
                if (low[i] != numeric_limits<float>::max())
                    heights[i] = min(max(heights[i], high[i]), low[i]);
        }

        // The valley comes last, over the pads and the graded roads. Next to a road only the channel itself
        // opens, the ground that carries the road stays and the bridge abutment covers the step.
        void carve_river_page(const RiverNetwork& rivers, const vector<DetailSegment>& roads, const RoadCell* cell,
                              const vector<const PadLocal*>& pads, const float* xs, const float* zs, uint32_t stride, vector<float>& heights)
        {
            const float cell_reach   = 1.6f; // a raised sample lifts the ground this far around it, the masonry has to cover that
            const float opening      = RiverNetwork::abutment_clearance + cell_reach + 1.4f; // the arch is straight, the river may bend
            const float abutment     = 0.7f;
            const float pad_blend    = 4.0f;
            for (uint32_t j = 0; j < stride; ++j)
            {
                for (uint32_t i = 0; i < stride; ++i)
                {
                    float& y      = heights[static_cast<size_t>(j) * stride + i];
                    const float x = xs[i];
                    const float z = zs[j];
                    const RiverNetwork::Shape shape = rivers.Evaluate(x, z, y);
                    if (shape.height == y)
                    {
                        continue;
                    }

                    float keep = 0.0f;
                    if (cell && shape.opening > opening)
                    {
                        for (uint32_t index : cell->grading)
                        {
                            const DetailSegment& road = roads[index];
                            const Vector3& a = road.points[0];
                            const Vector3& b = road.points[1];
                            const float dx   = b.x - a.x;
                            const float dz   = b.z - a.z;
                            const float t    = clamp(((x - a.x) * dx + (z - a.z) * dz) / max(dx * dx + dz * dz, 1e-6f), 0.0f, 1.0f);
                            const float ox   = x - (a.x + dx * t);
                            const float oz   = z - (a.z + dz * t);
                            const float half = lerp(road.half_widths[0], road.half_widths[1], t) + road.fill_margin;
                            // sheer and tucked in behind the wing walls, a slope again once they have ended
                            const float road_blend = lerp(3.0f, 0.3f, road.bridge);
                            const float over       = sqrtf(ox * ox + oz * oz) - half + cell_reach * road.bridge;
                            keep = max(keep, 1.0f - smooth_step(over / road_blend));
                        }
                    }
                    for (const PadLocal* pad : pads)
                    {
                        keep = max(keep, 1.0f - smooth_step((pad->OutsideDistance(x, z) - 1.0f) / pad_blend));
                    }
                    keep *= smooth_step((shape.opening - opening) / abutment);
                    y = lerp(shape.height, y, keep);
                }
            }
        }

        void write_tangent(RHI_Vertex_PosTexNorTan& vertex, const Vector3& n)
        {
            vertex.set_normal(n);

            float tx   = 1.0f - n.x * n.x;
            float ty   = -n.y * n.x;
            float tz   = -n.z * n.x;
            float t_sq = tx * tx + ty * ty + tz * tz;
            if (t_sq < 1e-8f)
            {
                tx   = n.y;
                ty   = -n.x;
                tz   = 0.0f;
                t_sq = tx * tx + ty * ty;
            }

            const float inv = 1.0f / sqrtf(max(t_sq, 1e-12f));
            vertex.set_tangent(Vector3(tx * inv, ty * inv, tz * inv));
        }
    }

    static uint32_t detail_subdivisions(const TerrainGridMapping& mapping)
    {
        const float cell = max(mapping.scale_x, mapping.scale_z);
        return clamp(static_cast<uint32_t>(roundf(cell / detail_sample_spacing)), 1u, detail_max_subdivisions);
    }

    uint32_t Terrain::GetDetailSubdivisions() const
    {
        return detail_subdivisions(GetGridMapping());
    }

    bool Terrain::IsDetailCell(uint32_t cell_x, uint32_t cell_z) const
    {
        if (m_dense_width < 2 || cell_x + 1 >= m_dense_width || cell_z + 1 >= m_dense_height)
        {
            return false;
        }

        shared_lock lock(m_detail_mutex);
        return m_detail_pages.find(cell_z * (m_dense_width - 1) + cell_x) != m_detail_pages.end();
    }

    vector<uint32_t> Terrain::CollectHeightfieldHoles(uint32_t x_start, uint32_t z_start, uint32_t x_count, uint32_t z_count) const
    {
        vector<uint32_t> holes;
        if (x_start >= m_dense_width || z_start >= m_dense_height) return holes;

        // The whole tile shares one snapshot. On initial load there are
        // normally no detail pages yet, so the full cell scan is unnecessary.
        shared_lock lock(m_detail_mutex);
        if (m_detail_pages.empty()) return holes;
        const uint32_t width = min(x_count, m_dense_width - x_start);
        const uint32_t height = min(z_count, m_dense_height - z_start);
        for (uint32_t z = 0; z + 1 < height; ++z)
        {
            const uint32_t row = (z_start + z) * (m_dense_width - 1) + x_start;
            for (uint32_t x = 0; x + 1 < width; ++x)
            {
                if (m_detail_pages.contains(row + x))
                    holes.push_back(x * z_count + z);
            }
        }
        return holes;
    }

    float Terrain::GetDetailDrop(uint32_t vertex_index) const
    {
        shared_lock lock(m_detail_mutex);
        const auto it = m_detail_drop.find(vertex_index);
        return it != m_detail_drop.end() ? it->second : 0.0f;
    }

    bool Terrain::SampleDetailLocal(float local_x, float local_z, float& height_out) const
    {
        if (m_dense_width < 2 || m_dense_height < 2)
        {
            return false;
        }

        shared_lock lock(m_detail_mutex);
        return SampleDetailLocalLocked(local_x, local_z, height_out);
    }

    static bool sample_detail_page(const unordered_map<uint32_t, vector<float>>& pages, const TerrainGridMapping& mapping,
        uint32_t cells_x, uint32_t cells_z, float local_x, float local_z, float& height_out, uint32_t subdivisions = 0)
    {
        const float gx = (local_x + mapping.offset_x) / max(mapping.scale_x, 1e-4f);
        const float gz = (local_z + mapping.offset_z) / max(mapping.scale_z, 1e-4f);
        if (gx < 0.0f || gz < 0.0f || gx > static_cast<float>(cells_x) || gz > static_cast<float>(cells_z))
        {
            return false;
        }

        const uint32_t cx = min(static_cast<uint32_t>(gx), cells_x - 1);
        const uint32_t cz = min(static_cast<uint32_t>(gz), cells_z - 1);
        const auto page = pages.find(cz * cells_x + cx);
        if (page == pages.end())
        {
            return false;
        }

        const uint32_t n      = subdivisions ? subdivisions : detail_subdivisions(mapping);
        const uint32_t stride = n + 1;
        if (page->second.size() != static_cast<size_t>(stride) * stride)
        {
            return false;
        }

        const float fx = clamp((gx - static_cast<float>(cx)) * n, 0.0f, static_cast<float>(n));
        const float fz = clamp((gz - static_cast<float>(cz)) * n, 0.0f, static_cast<float>(n));
        const uint32_t ix = min(static_cast<uint32_t>(fx), n - 1);
        const uint32_t iz = min(static_cast<uint32_t>(fz), n - 1);
        const float* h = page->second.data();
        height_out = terrain_placement::triangle_height(
            h[iz * stride + ix],
            h[iz * stride + ix + 1],
            h[(iz + 1) * stride + ix],
            h[(iz + 1) * stride + ix + 1],
            fx - static_cast<float>(ix),
            fz - static_cast<float>(iz)
        );
        return true;
    }

    bool Terrain::SampleDetailLocalLocked(float local_x, float local_z, float& height_out) const
    {
        return !m_detail_pages.empty() && sample_detail_page(m_detail_pages, GetGridMapping(),
            m_dense_width - 1, m_dense_height - 1, local_x, local_z, height_out);
    }

    float Terrain::SampleSurfaceLocal(float local_x, float local_z) const
    {
        float height = 0.0f;
        if (SampleDetailLocal(local_x, local_z, height))
        {
            return height;
        }

        return TerrainSystem::SampleHeight(m_positions, m_dense_width, m_dense_height, local_x, local_z, GetGridMapping());
    }

    void Terrain::PadCellRect(const TerrainPlatform& pad, int32_t& x0, int32_t& z0, int32_t& x1, int32_t& z1) const
    {
        float cx = 0.0f, cz = 0.0f, hx = 0.0f, hz = 0.0f, yaw = 0.0f, height = 0.0f;
        platform_to_local(GetEntity(), pad, cx, cz, hx, hz, yaw, height);

        const TerrainGridMapping mapping = GetGridMapping();
        const float sx        = max(mapping.scale_x, 1e-4f);
        const float sz        = max(mapping.scale_z, 1e-4f);
        const float half_diag = 0.5f * sqrtf(sx * sx + sz * sz);
        const float reach     = max({ pad.margin, sx, sz, 1.0f }) + half_diag;

        float min_x = 0.0f, min_z = 0.0f, max_x = 0.0f, max_z = 0.0f;
        obb_write_aabb(cx, cz, hx, hz, yaw, min_x, min_z, max_x, max_z);
        x0 = static_cast<int32_t>(floorf((min_x - reach + mapping.offset_x) / sx));
        z0 = static_cast<int32_t>(floorf((min_z - reach + mapping.offset_z) / sz));
        x1 = static_cast<int32_t>(floorf((max_x + reach + mapping.offset_x) / sx));
        z1 = static_cast<int32_t>(floorf((max_z + reach + mapping.offset_z) / sz));
    }

    void Terrain::MarkDetailDirtyForPad(const TerrainPlatform& pad, bool cook_physics)
    {
        if (pad.half_x <= 0.05f || pad.half_z <= 0.05f || !HasHeightfield())
        {
            return;
        }

        int32_t x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        PadCellRect(pad, x0, z0, x1, z1);
        MarkDetailDirtyCells(x0, z0, x1, z1, cook_physics);
    }

    void Terrain::MarkDetailDirtyCells(int32_t x0, int32_t z0, int32_t x1, int32_t z1, bool cook_physics)
    {
        if (m_dense_width < 2 || m_dense_height < 2)
        {
            return;
        }

        const int32_t max_x = static_cast<int32_t>(m_dense_width) - 2;
        const int32_t max_z = static_cast<int32_t>(m_dense_height) - 2;
        x0 = clamp(x0, 0, max_x);
        z0 = clamp(z0, 0, max_z);
        x1 = clamp(x1, 0, max_x);
        z1 = clamp(z1, 0, max_z);
        if (x1 < x0 || z1 < z0)
        {
            return;
        }

        m_detail_dirty.push_back({ x0, z0, x1, z1 });
        m_detail_dirty_cook = m_detail_dirty_cook || cook_physics;
    }

    struct Terrain::DetailPageJob
    {
        uint64_t key = UINT64_MAX;
        DetailPageInput input;
        vector<vector<float>> computed;
        future<void> task;

        bool Ready() const { return task.valid() && task.wait_for(chrono::seconds(0)) == future_status::ready; }
    };

    void Terrain::FlushDetail()
    {
        if (m_detail_dirty.empty() && m_detail_window_queue.empty() && !m_detail_textures_stale)
        {
            CookNearbyDetailChunks();
            return;
        }

        if (!HasHeightfield() || IsCpuGenerationPending() || !m_mesh || m_positions_seed.size() != m_positions.size())
        {
            return;
        }

        SP_PROFILE_CPU();

        if (!m_detail_dirty.empty())
        {
            // overlapping or touching rects merge, each pad changed this frame is otherwise its own region,
            // but only when the union is not much bigger than the two, an l of strips would become a square
            vector<array<int32_t, 4>> rects = move(m_detail_dirty);
            m_detail_dirty.clear();
            const bool cook = m_detail_dirty_cook;
            m_detail_dirty_cook = false;

            // Distant foundations are already baked into the base mesh. Only
            // build their fine geometry and collision when the window arrives.
            if (m_detail_window_x != INT32_MIN && GetDetailSubdivisions() >= 4)
            {
                const int32_t span = static_cast<int32_t>(detail_chunk_cells);
                for (auto& rect : rects)
                {
                    rect[0] = max(rect[0], (m_detail_window_x - detail_road_window) * span);
                    rect[1] = max(rect[1], (m_detail_window_z - detail_road_window) * span);
                    rect[2] = min(rect[2], (m_detail_window_x + detail_road_window + 1) * span - 1);
                    rect[3] = min(rect[3], (m_detail_window_z + detail_road_window + 1) * span - 1);
                }
                erase_if(rects, [](const auto& r) { return r[0] > r[2] || r[1] > r[3]; });
            }

            auto area = [](const array<int32_t, 4>& r) -> int64_t
            {
                return static_cast<int64_t>(r[2] - r[0] + 3) * (r[3] - r[1] + 3);
            };

            bool merged = true;
            while (merged)
            {
                merged = false;
                for (size_t i = 0; i < rects.size() && !merged; i++)
                {
                    for (size_t j = i + 1; j < rects.size(); j++)
                    {
                        array<int32_t, 4>& a = rects[i];
                        const array<int32_t, 4>& b = rects[j];
                        if (a[2] + 2 < b[0] || b[2] + 2 < a[0] || a[3] + 2 < b[1] || b[3] + 2 < a[1])
                        {
                            continue;
                        }

                        const array<int32_t, 4> joined = { min(a[0], b[0]), min(a[1], b[1]), max(a[2], b[2]), max(a[3], b[3]) };
                        if (area(joined) * 4 > (area(a) + area(b)) * 5)
                        {
                            continue;
                        }

                        a = joined;
                        rects.erase(rects.begin() + j);
                        merged = true;
                        break;
                    }
                }
            }

            for (const array<int32_t, 4>& rect : rects)
            {
                m_detail_textures_stale = RebuildDetailRegion(rect[0], rect[1], rect[2], rect[3], cook) || m_detail_textures_stale;
            }
        }

        // The renderer uploads the previous frame's new chunks and builds
        // their acceleration structures. Give it a frame between expensive
        // batches on the distant rim, without delaying nearby collision.
        const bool prefetch_pages = Engine::IsPlayingUnpaused() && !ProgressTracker::IsLoading() &&
                                    ThreadPool::GetThreadCount() > 0 && GetDetailSubdivisions() >= 4;
        auto distant_rim = [&]()
        {
            const uint64_t key = m_detail_window_queue.front();
            const int32_t x = static_cast<int32_t>(key & 0xffffffffu);
            const int32_t z = static_cast<int32_t>(key >> 32);
            const TerrainGridMapping mapping = GetGridMapping();
            const float span_x = detail_chunk_cells * mapping.scale_x;
            const float span_z = detail_chunk_cells * mapping.scale_z;
            if ((abs(x - m_detail_window_x) - 1) * span_x > detail_cook_distance ||
                (abs(z - m_detail_window_z) - 1) * span_z > detail_cook_distance)
            {
                const float x0 = x * span_x - mapping.offset_x;
                const float z0 = z * span_z - mapping.offset_z;
                const BoundingBox bounds(Vector3(x0, -10000.0f, z0), Vector3(x0 + span_x, 10000.0f, z0 + span_z));
                return !PhysicsWorld::IsCollisionRelevant(bounds * m_entity_ptr->GetMatrix());
            }
            return false;
        };
        const bool defer_rim = !m_detail_window_queue.empty() &&
            m_detail_stream_cooldown && distant_rim();
        auto stream = [&](uint64_t key, bool prefetch)
        {
            const int32_t x = static_cast<int32_t>(key & 0xffffffffu) * static_cast<int32_t>(detail_chunk_cells);
            const int32_t z = static_cast<int32_t>(key >> 32) * static_cast<int32_t>(detail_chunk_cells);
            const int32_t x1 = min(x + static_cast<int32_t>(detail_chunk_cells) - 1, static_cast<int32_t>(m_dense_width) - 2);
            const int32_t z1 = min(z + static_cast<int32_t>(detail_chunk_cells) - 1, static_cast<int32_t>(m_dense_height) - 2);
            if (x > x1 || z > z1) return;
            if (prefetch)
            {
                RebuildDetailRegion(x, z, x1, z1, false, key);
                return;
            }

            // Only a real dequeue publishes pages and queues collision.
            m_detail_textures_stale = RebuildDetailRegion(x, z, x1, z1, false) || m_detail_textures_stale;
            m_detail_cook_pending.insert(key);
        };
        m_detail_stream_cooldown = false;
        if (!m_detail_window_queue.empty() && !defer_rim)
        {
            SP_PROFILE_CPU_START("detail_window_stream");
            const auto start = chrono::steady_clock::now();
            do
            {
                const uint64_t key = m_detail_window_queue.front();
                m_detail_window_queue.pop_front();
                m_detail_window_queued.erase(key);
                stream(key, false);
            } while (!m_detail_window_queue.empty() &&
                     chrono::duration<double, milli>(chrono::steady_clock::now() - start).count() < 0.5 &&
                     !(prefetch_pages && distant_rim()));
            SP_PROFILE_CPU_END();
            const bool spent_budget = chrono::duration<double, milli>(chrono::steady_clock::now() - start).count() >= 0.5;
            m_detail_stream_cooldown = spent_budget && !m_detail_window_queue.empty();
            // Even if scene insertion must wait, a worker can prepare the
            // next collision mesh while this frame renders.
            CookNearbyDetailChunks(UINT64_MAX, spent_budget);
        }
        else
        {
            CookNearbyDetailChunks();
        }

        if (m_detail_textures_stale)
        {
            UpdateDetailTextures();
            m_detail_textures_stale = false;
        }

        // Prepare one upcoming region during rendering, without changing the
        // queue or waiting on a busy worker when the camera moves again.
        if (m_detail_window_queue.empty())
        {
            m_detail_next_pages.reset();
        }
        else if (prefetch_pages &&
                 (!m_detail_next_pages || (m_detail_next_pages->key != m_detail_window_queue.front() && m_detail_next_pages->Ready())))
        {
            SP_PROFILE_CPU_START("detail_page_prefetch");
            stream(m_detail_window_queue.front(), true);
            SP_PROFILE_CPU_END();
        }
    }

    shared_ptr<const TerrainDetailCook> Terrain::TakeDetailCook(uint64_t key)
    {
        for (auto& slot : m_detail_cooks)
        {
            if (slot.key != key) continue;
            slot.key = UINT64_MAX;
            return move(slot.job);
        }
        return nullptr;
    }

    void Terrain::CookDetailChunk(uint64_t key)
    {
        m_detail_cook_pending.erase(key);
        auto prepared = TakeDetailCook(key);
        if (!m_entity_ptr || m_detail_meshes.find(key) == m_detail_meshes.end())
        {
            return;
        }

        Entity* child = m_entity_ptr->GetChildByName(detail_chunk_name(static_cast<uint32_t>(key & 0xffffffffu), static_cast<uint32_t>(key >> 32)));
        if (!child)
        {
            return;
        }

        SP_PROFILE_CPU_START("detail_chunk_physics");
        m_detail_cook.store(move(prepared));
        Physics* physics = child->GetComponent<Physics>();
        if (!physics)
        {
            World::AttachTerrainCollision(child);
        }
        else
        {
            physics->Rebuild();
        }
        m_detail_cook.store(nullptr);
        SP_PROFILE_CPU_END();
    }

    void Terrain::CookNearbyDetailChunks(uint64_t only, bool prefetch_only)
    {
        if (m_detail_cook_pending.empty() || !m_entity_ptr)
        {
            return;
        }

        Camera* camera = World::GetCamera();
        if (!camera || !camera->GetEntity())
        {
            if (!prefetch_only) CookDetailChunk(only != UINT64_MAX ? only : *m_detail_cook_pending.begin());
            return;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const Matrix& transform = m_entity_ptr->GetMatrix();
        const Vector3 camera_local = transform.Inverted() * camera->GetEntity()->GetPosition();
        const float span_x = static_cast<float>(detail_chunk_cells) * mapping.scale_x;
        const float span_z = static_cast<float>(detail_chunk_cells) * mapping.scale_z;
        // Speculation never creates a body. Keep the original queue order, distance
        // and collision-interest checks as the sole authority for scene changes.
        const uint64_t epoch = Entity::GetTransformHistoryEpoch();
        const bool prefetch = only == UINT64_MAX && epoch != m_detail_prefetch_epoch &&
            Engine::IsPlayingUnpaused() && !ProgressTracker::IsLoading() && ThreadPool::GetThreadCount() > 0;
        array<float, tuple_size_v<decltype(m_detail_cooks)>> margins;
        margins.fill(numeric_limits<float>::max());
        float nearest = 20.0f;
        uint64_t candidate = UINT64_MAX;
        for (const uint64_t key : m_detail_cook_pending)
        {
            if (only != UINT64_MAX && key != only)
            {
                continue;
            }

            const float x0 = static_cast<float>(key & 0xffffffffu) * span_x - mapping.offset_x;
            const float z0 = static_cast<float>(key >> 32) * span_z - mapping.offset_z;
            const float dx = max({ x0 - camera_local.x, camera_local.x - (x0 + span_x), 0.0f });
            const float dz = max({ z0 - camera_local.z, camera_local.z - (z0 + span_z), 0.0f });
            const BoundingBox bounds = BoundingBox(Vector3(x0, -10000.0f, z0), Vector3(x0 + span_x, 10000.0f, z0 + span_z)) * transform;
            const float distance_squared = dx * dx + dz * dz;
            const bool due = distance_squared <= detail_cook_distance * detail_cook_distance || PhysicsWorld::IsCollisionRelevant(bounds);
            if (due && !prefetch_only)
            {
                CookDetailChunk(key);
                return;
            }
            if (!prefetch || !m_detail_meshes.contains(key)) continue;
            // Keep nearby rivals' preparations when the closest interest changes.
            // Due chunks share priority so ties follow the pending queue's order.
            float margin = -1.0f;
            if (!due)
            {
                margin = sqrtf(distance_squared) - detail_cook_distance;
                for (const auto& interest : PhysicsWorld::GetCollisionInterests())
                    margin = min(margin, Vector3::Distance(interest.position, bounds.GetClosestPoint(interest.position)) - interest.radius);
            }
            const auto slot = find_if(m_detail_cooks.begin(), m_detail_cooks.end(),
                [key](const DetailCookSlot& item) { return item.key == key; });
            if (slot != m_detail_cooks.end())
                margins[slot - m_detail_cooks.begin()] = margin;
            else if (margin < nearest)
            {
                nearest = margin;
                candidate = key;
            }
        }

        const auto farthest = max_element(margins.begin(), margins.end());
        if (candidate != UINT64_MAX && nearest < *farthest)
        {
            SP_PROFILE_CPU_START("detail_chunk_prefetch");
            Entity* child = m_entity_ptr->GetChildByName(
                detail_chunk_name(static_cast<uint32_t>(candidate), static_cast<uint32_t>(candidate >> 32)));
            if (child)
            {
                if (auto job = Physics::PrefetchTerrainDetail(child))
                {
                    m_detail_cooks[farthest - margins.begin()] = {candidate, move(job)};
                    m_detail_prefetch_epoch = epoch;
                }
            }
            SP_PROFILE_CPU_END();
        }
    }

    // Fine streaming pages use only the copied four-by-four stencils. Large
    // editor operations and low-resolution terrain still read the owner grids.
    vector<vector<float>> DetailPageInput::Build(bool refine_slopes, const vector<Vector3>& positions, const vector<Vector3>& seed, const unordered_set<uint32_t>& river_cut) const
    {
        const float sx = max(mapping.scale_x, 1e-4f), sz = max(mapping.scale_z, 1e-4f);
        const uint32_t n = detail_subdivisions(mapping), stride = n + 1;
        const float sub_x = sx / static_cast<float>(n), sub_z = sz / static_cast<float>(n);
        const float plateau = max(sub_x, sub_z);
        float fractions[detail_max_subdivisions + 1];
        for (uint32_t i = 0; i < stride; ++i) fractions[i] = static_cast<float>(i) / n;
        auto coarse = [&](int32_t vx, int32_t vz)
        {
            if (!stencil.empty())
                return stencil[static_cast<size_t>(vz - rz0 + 1) * (region_w + 3) + (vx - rx0 + 1)];
            // the coarse grid already dips into the valley, the pages carve the untouched ground
            const size_t index = static_cast<size_t>(vz) * (cells_x + 1) + vx;
            return river_cut.contains(static_cast<uint32_t>(index)) ? seed[index].y : positions[index].y;
        };

        vector<vector<float>> computed(candidates.size());
        auto build = [&](uint32_t begin, uint32_t end)
        {
            vector<const PadLocal*> page_pads;
            for (uint32_t c = begin; c < end; c++)
            {
                const int32_t x = static_cast<int32_t>(candidates[c] % cells_x);
                const int32_t z = static_cast<int32_t>(candidates[c] / cells_x);
                const size_t index = static_cast<size_t>(z - rz0) * region_w + (x - rx0);
                const uint8_t slot = want[index];
                const RoadCell* cell = !cells.empty() ? &cells[index] : (sparse.contains(index) ? &sparse.at(index) : nullptr);

                // a road cell needs a page where the coarse triangles leave the envelope the road grades to,
                // a floating deck edge or ground poking through it, near the edge where the deck shows it
                if (slot == 2)
                {
                    const auto& segments = cell->edge;
                    const float h00 = coarse(x, z);
                    const float h10 = coarse(x + 1, z);
                    const float h01 = coarse(x, z + 1);
                    const float h11 = coarse(x + 1, z + 1);
                    // Walk the segments once per row. Each sample still sees
                    // them in the same order, with the same global coordinates.
                    constexpr uint32_t max_stride = detail_max_subdivisions + 1;
                    float sample_x[max_stride], lowest[max_stride], highest[max_stride];
                    for (uint32_t i = 0; i < stride; ++i)
                        sample_x[i] = static_cast<float>(static_cast<uint32_t>(x) * n + i) * sub_x - mapping.offset_x;
                    bool needed = false;
                    for (uint32_t j = 0; j < stride && !needed; ++j)
                    {
                        const float lz = static_cast<float>(static_cast<uint32_t>(z) * n + j) * sub_z - mapping.offset_z;
                        fill_n(lowest, stride, numeric_limits<float>::max());
                        fill_n(highest, stride, -numeric_limits<float>::max());
                        for (uint32_t segment : segments)
                        {
                            constrain_detail_row<true>(roads[segment], 0, sample_x, lz, stride, plateau, detail_road_band, highest, lowest);
                        }
                        for (uint32_t i = 0; i < stride && !needed; ++i)
                        {
                            const float surface = terrain_placement::triangle_height(h00, h10, h01, h11, fractions[i], fractions[j]);
                            const float target = min(max(surface, highest[i]), lowest[i]);
                            needed = fabsf(surface - target) > detail_road_tolerance;
                        }
                    }

                    if (!needed)
                    {
                        continue;
                    }
                }

                // a town or an airport puts hundreds of pads in a region, a page only blends the few that reach it, in the same order
                const float page_x0 = static_cast<float>(x) * sx - mapping.offset_x;
                const float page_z0 = static_cast<float>(z) * sz - mapping.offset_z;
                const float page_x1 = page_x0 + sx;
                const float page_z1 = page_z0 + sz;
                page_pads.clear();
                for (const PadLocal& pad : pads)
                {
                    if (pad.max_x + pad.ramp >= page_x0 && pad.min_x - pad.ramp <= page_x1 && pad.max_z + pad.ramp >= page_z0 && pad.min_z - pad.ramp <= page_z1)
                    {
                        page_pads.push_back(&pad);
                    }
                }

                // The two Hermite tangents stay fixed along a row or column.
                // Start at the graded heights so cuts cannot grow back.
                TerrainCurve columns[detail_max_subdivisions + 1];
                if (refine_slopes)
                {
                    float rows[detail_max_subdivisions + 1][4];
                    for (int32_t r = 0; r < 4; ++r)
                    {
                        const int32_t vz = clamp(z + r - 1, 0, cells_z);
                        const float a = coarse(max(x - 1, 0), vz);
                        const float b = coarse(x, vz);
                        const float c_height = coarse(x + 1, vz);
                        const float d = coarse(min(x + 2, cells_x), vz);
                        TerrainCurve row;
                        row.Set(a, b, c_height, d);
                        for (uint32_t i = 0; i <= n; ++i)
                            rows[i][r] = row.Sample(fractions[i]);
                    }
                    for (uint32_t i = 0; i < stride; ++i)
                        columns[i].Set(rows[i][0], rows[i][1], rows[i][2], rows[i][3]);
                }

                const bool grade = cell && !cell->grading.empty();
                const bool carve = rivers && rivers->Reaches(page_x0, page_z0, page_x1, page_z1);
                vector<float>& heights = computed[c];
                heights.resize(static_cast<size_t>(stride) * stride);
                // Most of the moving window has no roads or pads. These
                // columns already contain the complete surface in that case.
                if (refine_slopes && !grade && !carve && page_pads.empty())
                {
                    for (uint32_t j = 0; j < stride; ++j)
                        for (uint32_t i = 0; i < stride; ++i)
                            heights[static_cast<size_t>(j) * stride + i] = columns[i].Sample(fractions[j]);
                    continue;
                }
                float xs[detail_max_subdivisions + 1], zs[detail_max_subdivisions + 1];
                for (uint32_t i = 0; i < stride; ++i)
                    xs[i] = static_cast<float>(static_cast<uint32_t>(x) * n + i) * sub_x - mapping.offset_x;

                // sample positions come from global sample indices, the edge two pages share is bit identical
                for (uint32_t j = 0; j < stride; j++)
                {
                    const float lz = zs[j] = static_cast<float>(static_cast<uint32_t>(z) * n + j) * sub_z - mapping.offset_z;
                    for (uint32_t i = 0; i < stride; i++)
                    {
                        const float lx = xs[i];
                        float y = refine_slopes ? columns[i].Sample(fractions[j])
                                                : TerrainSystem::SampleHeight(seed, cells_x + 1, cells_z + 1, lx, lz, mapping);
                        const PadLocal* footprint = nullptr;
                        for (const PadLocal* pad : page_pads)
                        {
                            const float distance = pad->OutsideDistance(lx, lz);
                            if (distance <= 0.0f)
                            {
                                footprint = pad;
                            }
                            else if (!footprint && distance < pad->ramp)
                            {
                                const float weight = 1.0f - smooth_step(distance / pad->ramp);
                                y += (pad->height - y) * weight;
                            }
                        }
                        // A footprint overrides every ramp. The last overlapping pad wins.
                        if (footprint) y = footprint->height;

                        heights[static_cast<size_t>(j) * stride + i] = y;
                    }
                }

                if (grade)
                {
                    // roads grade the page after the pads, the same order the coarse grid gets them in, but on a
                    // bench one sample wide instead of the coarse one that has to span a whole cell
                    TerrainGridMapping page_mapping;
                    page_mapping.scale_x  = sub_x;
                    page_mapping.scale_z  = sub_z;
                    page_mapping.offset_x = mapping.offset_x - static_cast<float>(static_cast<uint32_t>(x) * n) * sub_x;
                    page_mapping.offset_z = mapping.offset_z - static_cast<float>(static_cast<uint32_t>(z) * n) * sub_z;
                    // every segment that reaches a sample is within half a diagonal of the cell centre, the list above holds them all
                    grade_detail_page(roads, *cell, page_mapping, xs, zs, n, plateau, heights);
                }

                if (carve)
                {
                    carve_river_page(*rivers, roads, cell, page_pads, xs, zs, stride, heights);
                }
            }
        };
        const uint32_t count = static_cast<uint32_t>(candidates.size());
        if (positions.empty()) build(0, count); // one speculative worker, no fan-out
        else if (count) ThreadPool::ParallelLoop(move(build), count);
        return computed;
    }

    bool Terrain::RebuildDetailRegion(int32_t x0, int32_t z0, int32_t x1, int32_t z1, bool cook_physics, uint64_t prefetch_key)
    {
        SP_PROFILE_CPU();

        const int32_t cells_x = static_cast<int32_t>(m_dense_width) - 1;
        const int32_t cells_z = static_cast<int32_t>(m_dense_height) - 1;
        const uint32_t width  = m_dense_width;

        // one ring more, the cells around a change re-derive the borders and corners they share with it
        const int32_t rx0 = max(x0 - 1, 0);
        const int32_t rz0 = max(z0 - 1, 0);
        const int32_t rx1 = min(x1 + 1, cells_x - 1);
        const int32_t rz1 = min(z1 + 1, cells_z - 1);
        const int32_t region_w = rx1 - rx0 + 1;
        const int32_t region_h = rz1 - rz0 + 1;
        if (region_w <= 0 || region_h <= 0)
        {
            return false;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const float sx        = max(mapping.scale_x, 1e-4f);
        const float sz        = max(mapping.scale_z, 1e-4f);
        const float half_diag = 0.5f * sqrtf(sx * sx + sz * sz);
        const uint32_t n      = GetDetailSubdivisions();
        const uint32_t stride = n + 1;
        constexpr size_t span = detail_chunk_cells + 2;
        const size_t cell_count = static_cast<size_t>(region_w) * region_h;
        const bool small = cell_count <= span * span;
        const bool refine_slopes = n >= 4 && m_detail_window_x != INT32_MIN;
        const bool prefetch = prefetch_key != UINT64_MAX;
        if (prefetch && (!small || !refine_slopes)) return false;

        // Reuse dense lists on the caller. The single speculative job has
        // separate storage and is only reused after its task has finished.
        static thread_local DetailPageInput scratch;
        DetailPageInput local;
        if (prefetch && !m_detail_next_pages) m_detail_next_pages = make_shared<DetailPageJob>();
        auto& input = prefetch ? m_detail_next_pages->input : (small ? scratch : local);
        input.mapping = mapping;
        input.rx0 = rx0;
        input.rz0 = rz0;
        input.region_w = region_w;
        input.cells_x = cells_x;
        input.cells_z = cells_z;
        input.rivers = m_river_network;
        input.roads.clear();
        input.candidates.clear();
        input.stencil.clear();
        input.cells.resize(small ? cell_count : 0);
        auto& pads = input.pads;
        pads.clear();

        // A moving window visits only a handful of the island's building pads.
        // For translated terrain, reject distant pads before inverting the transform
        // and reconstructing each oriented footprint. Keep the exact cell test below.
        const Matrix& transform = m_entity_ptr ? m_entity_ptr->GetMatrix() : Matrix::Identity;
        const Vector3 origin = transform.GetTranslation();
        const bool translated = transform == Matrix::CreateTranslation(origin);
        const float min_influence = max({ sx, sz, 1.0f });
        const float left_edge  = rx0 * sx - mapping.offset_x + origin.x;
        const float right_edge = (rx1 + 1) * sx - mapping.offset_x + origin.x;
        const float near_edge  = rz0 * sz - mapping.offset_z + origin.z;
        const float far_edge   = (rz1 + 1) * sz - mapping.offset_z + origin.z;
        const float slack = 32.0f * numeric_limits<float>::epsilon() *
            (fabsf(origin.x) + fabsf(origin.z) + mapping.extent_x + mapping.extent_z + 1.0f);
        for (const TerrainPlatform& pad : m_platforms)
        {
            if (pad.half_x <= 0.05f || pad.half_z <= 0.05f)
            {
                continue;
            }

            const float influence = max(pad.margin, min_influence);
            if (translated)
            {
                // The sum of the half extents bounds both axes for every yaw.
                const float reach = (pad.half_x + pad.half_z + influence + half_diag) * 1.00001f + slack;
                if (pad.center_x < left_edge - reach || pad.center_x > right_edge + reach ||
                    pad.center_z < near_edge - reach || pad.center_z > far_edge + reach)
                    continue;
            }

            int32_t px0 = 0, pz0 = 0, px1 = 0, pz1 = 0;
            PadCellRect(pad, px0, pz0, px1, pz1);
            if (px1 < rx0 || px0 > rx1 || pz1 < rz0 || pz0 > rz1)
            {
                continue;
            }

            PadLocal local;
            platform_to_local(GetEntity(), pad, local.cx, local.cz, local.hx, local.hz, local.yaw, local.height);
            local.cosine = cosf(local.yaw);
            local.sine = sinf(local.yaw);
            local.influence = influence;

            // the ramp grows with the height it has to make up so the ground never turns into a wall
            float rise = 0.0f;
            float ground_min = 0.0f;
            float ground_max = 0.0f;
            if (SampleSeedRange(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, ground_min, ground_max))
            {
                rise = max(fabsf(pad.height - ground_min), fabsf(pad.height - ground_max));
            }
            local.ramp = clamp(max(pad.margin, rise * detail_ramp_run), 1.0f, local.influence);
            obb_write_aabb(local.cx, local.cz, local.hx, local.hz, local.yaw, local.min_x, local.min_z, local.max_x, local.max_z);
            pads.push_back(local);
        }

        // which cells carry a page, 1 for a pad, 2 for a road cell that only keeps its page if the coarse triangles miss it
        auto& want = input.want;
        want.assign(cell_count, 0);
        for (const PadLocal& pad : pads)
        {
            const float reach = pad.influence + half_diag;
            const int32_t px0 = max(static_cast<int32_t>(floorf((pad.min_x - reach + mapping.offset_x) / sx)), rx0);
            const int32_t pz0 = max(static_cast<int32_t>(floorf((pad.min_z - reach + mapping.offset_z) / sz)), rz0);
            const int32_t px1 = min(static_cast<int32_t>(floorf((pad.max_x + reach + mapping.offset_x) / sx)), rx1);
            const int32_t pz1 = min(static_cast<int32_t>(floorf((pad.max_z + reach + mapping.offset_z) / sz)), rz1);
            for (int32_t z = pz0; z <= pz1; z++)
            {
                for (int32_t x = px0; x <= px1; x++)
                {
                    const float center_x = (static_cast<float>(x) + 0.5f) * sx - mapping.offset_x;
                    const float center_z = (static_cast<float>(z) + 0.5f) * sz - mapping.offset_z;
                    if (pad.OutsideDistance(center_x, center_z) <= reach)
                    {
                        want[static_cast<size_t>(z - rz0) * region_w + (x - rx0)] = 1;
                    }
                }
            }
        }

        // Grading needs the full shoulder, but only the narrow band at the road
        // edge can require a new page. Filter once per cell, before testing its samples.
        SP_PROFILE_CPU_START("detail_road_segments");
        // A streaming request is at most one chunk plus its one-cell halo.
        // Index that small rectangle directly and test chunk membership once
        // per cell. Large editor brushes still use sparse storage.
        auto& local_cells = input.cells;
        auto& sparse_cells = input.sparse;
        auto in_window = [&](int32_t x, int32_t z)
        {
            return m_detail_road_chunks.contains(detail_chunk_key(static_cast<uint32_t>(x) / detail_chunk_cells, static_cast<uint32_t>(z) / detail_chunk_cells));
        };
        if (refine_slopes)
        {
            const float sea = GetSeaLevelLocal();
            for (int32_t z = rz0; z <= rz1; ++z)
            for (int32_t x = rx0; x <= rx1; ++x)
            {
                uint8_t& slot = want[static_cast<size_t>(z - rz0) * region_w + (x - rx0)];
                if (!in_window(x, z))
                {
                    slot = 0;
                    continue;
                }
                const size_t v = static_cast<size_t>(z) * width + x;
                const float high = max(max(m_positions[v].y, m_positions[v + 1].y),
                                       max(m_positions[v + width].y, m_positions[v + width + 1].y));
                const float cell_x0 = static_cast<float>(x) * sx - mapping.offset_x;
                const float cell_z0 = static_cast<float>(z) * sz - mapping.offset_z;
                if (high > sea || (m_river_network && m_river_network->Reaches(cell_x0, cell_z0, cell_x0 + sx, cell_z0 + sz)))
                    slot = 1;
            }
        }
        if (small)
        {
            for (int32_t z = rz0; z <= rz1; ++z)
                for (int32_t x = rx0; x <= rx1; ++x)
                {
                    RoadCell& cell = local_cells[static_cast<size_t>(z - rz0) * region_w + (x - rx0)];
                    cell.grading.clear();
                    cell.edge.clear();
                    cell.enabled = in_window(x, z);
                }
        }
        for (const auto& [id, job] : m_road_carve_jobs)
        {
            if (job.bounds[1] < rx0 || job.bounds[0] > rx1 + 1 || job.bounds[3] < rz0 || job.bounds[2] > rz1 + 1)
            {
                continue;
            }

            for (size_t s = 0; s + 1 < job.points.size(); s++)
            {
                if (s % RoadCarveJob::segments_per_block == 0)
                {
                    const auto& bounds = job.segment_bounds[s / RoadCarveJob::segments_per_block];
                    if (bounds[1] < rx0 || bounds[0] > rx1 || bounds[3] < rz0 || bounds[2] > rz1)
                    {
                        s += RoadCarveJob::segments_per_block - 1;
                        continue;
                    }
                }
                const Vector3& a = job.points[s];
                const Vector3& b = job.points[s + 1];
                const float reach = max(job.half_widths[s], job.half_widths[s + 1]) + job.shoulder + half_diag;
                // Allow for the difference between grid and subdivided sample coordinates.
                const float edge_reach = max(job.half_widths[s], job.half_widths[s + 1]) + detail_road_band + half_diag + 0.05f;
                const int32_t sx0 = max(static_cast<int32_t>(floorf((min(a.x, b.x) - reach + mapping.offset_x) / sx)), rx0);
                const int32_t sz0 = max(static_cast<int32_t>(floorf((min(a.z, b.z) - reach + mapping.offset_z) / sz)), rz0);
                const int32_t sx1 = min(static_cast<int32_t>(floorf((max(a.x, b.x) + reach + mapping.offset_x) / sx)), rx1);
                const int32_t sz1 = min(static_cast<int32_t>(floorf((max(a.z, b.z) + reach + mapping.offset_z) / sz)), rz1);
                const float dx = b.x - a.x;
                const float dz = b.z - a.z;
                const float length_sq = dx * dx + dz * dz;
                const uint32_t segment = static_cast<uint32_t>(input.roads.size());
                const float bridge     = s < job.on_bridge.size() && job.on_bridge[s] ? 1.0f : 0.0f;
                for (int32_t z = sz0; z <= sz1; z++)
                {
                    for (int32_t x = sx0; x <= sx1; x++)
                    {
                        const size_t index = static_cast<size_t>(z - rz0) * region_w + (x - rx0);
                        uint8_t& slot = want[index];
                        if (slot != 1 && !(small ? local_cells[index].enabled : in_window(x, z)))
                        {
                            continue;
                        }

                        const float center_x = (static_cast<float>(x) + 0.5f) * sx - mapping.offset_x;
                        const float center_z = (static_cast<float>(z) + 0.5f) * sz - mapping.offset_z;
                        const float t  = length_sq > 1e-8f ? clamp(((center_x - a.x) * dx + (center_z - a.z) * dz) / length_sq, 0.0f, 1.0f) : 0.0f;
                        const float ox = center_x - (a.x + dx * t);
                        const float oz = center_z - (a.z + dz * t);
                        const float distance_squared = ox * ox + oz * oz;
                        if (distance_squared <= reach * reach)
                        {
                            RoadCell& cell = small ? local_cells[index] : sparse_cells[index];
                            if (segment == input.roads.size())
                                input.roads.push_back({{a, b}, {job.half_widths[s], job.half_widths[s + 1]},
                                    job.bed_drop, job.fill_margin, job.fill_slope, job.cut_slope, job.shoulder, bridge});
                            if (slot != 1 && distance_squared <= edge_reach * edge_reach)
                            {
                                slot = 2;
                                cell.edge.push_back(segment);
                            }
                            cell.grading.push_back(segment);
                        }
                    }
                }
            }
        }

        auto coarse = [&](int32_t vx, int32_t vz) -> float
        {
            return m_positions[static_cast<size_t>(vz) * width + vx].y;
        };

        SP_PROFILE_CPU_END();

        // page heights before any edge is pinned, the road candidates decide here whether they need one
        SP_PROFILE_CPU_START("detail_pages");
        unordered_map<uint32_t, vector<float>> fresh;
        float fractions[detail_max_subdivisions + 1];
        for (uint32_t i = 0; i < stride; ++i) fractions[i] = static_cast<float>(i) / n;
        auto& candidates = input.candidates;
        if (small) candidates.reserve(want.size());
        for (int32_t z = rz0; z <= rz1; z++)
        {
            for (int32_t x = rx0; x <= rx1; x++)
            {
                if (want[static_cast<size_t>(z - rz0) * region_w + (x - rx0)] != 0)
                {
                    candidates.push_back(static_cast<uint32_t>(z) * cells_x + x);
                }
            }
        }

        if (small && refine_slopes)
        {
            input.stencil.reserve((region_w + 3) * (region_h + 3));
            for (int32_t z = rz0 - 1; z <= rz1 + 2; ++z)
                for (int32_t x = rx0 - 1; x <= rx1 + 2; ++x)
                {
                    // the coarse grid already dips into the valley, the pages carve the untouched ground
                    const uint32_t vertex = static_cast<uint32_t>(clamp(z, 0, cells_z)) * width + static_cast<uint32_t>(clamp(x, 0, cells_x));
                    input.stencil.push_back(m_river_cut.contains(vertex) ? m_positions_seed[vertex].y : m_positions[vertex].y);
                }
        }
        if (prefetch)
        {
            const auto& job = m_detail_next_pages;
            job->key = prefetch_key;
            job->computed.clear();
            job->task = ThreadPool::AddTask([request = weak_ptr<DetailPageJob>(job)]()
            {
                if (auto pending = request.lock())
                    pending->computed = pending->input.Build(true, {}, {}, {});
            });
            SP_PROFILE_CPU_END();
            return false;
        }

        if (small) fresh.reserve(candidates.size());
        vector<vector<float>> computed;
        if (m_detail_next_pages && m_detail_next_pages->Ready() && input.Matches(m_detail_next_pages->input))
            computed = move(m_detail_next_pages->computed);
        if (computed.size() != candidates.size())
        {
            SP_PROFILE_CPU_START("detail_pages_sync");
            computed = input.Build(refine_slopes, m_positions, m_positions_seed, m_river_cut);
            SP_PROFILE_CPU_END();
        }

        for (size_t c = 0; c < candidates.size(); c++)
        {
            const int32_t x = static_cast<int32_t>(candidates[c] % cells_x);
            const int32_t z = static_cast<int32_t>(candidates[c] / cells_x);
            if (computed[c].empty())
            {
                want[static_cast<size_t>(z - rz0) * region_w + (x - rx0)] = 0;
            }
            else
            {
                fresh.emplace(candidates[c], move(computed[c]));
            }
        }

        // the main thread is the only writer, it reads the map without the lock
        auto is_page = [&](int32_t x, int32_t z) -> bool
        {
            if (x < 0 || z < 0 || x >= cells_x || z >= cells_z)
            {
                return false;
            }

            if (x >= rx0 && x <= rx1 && z >= rz0 && z <= rz1)
            {
                return want[static_cast<size_t>(z - rz0) * region_w + (x - rx0)] != 0;
            }

            return m_detail_pages.find(static_cast<uint32_t>(z) * cells_x + x) != m_detail_pages.end();
        };

        // a coarse vertex sinks only when every cell around it is a page, otherwise a coarse cell uses it
        auto corner_interior = [&](int32_t vx, int32_t vz) -> bool
        {
            return is_page(vx - 1, vz - 1) && is_page(vx, vz - 1) && is_page(vx - 1, vz) && is_page(vx, vz);
        };

        SP_PROFILE_CPU_END();

        SP_PROFILE_CPU_START("detail_pin_and_drops");
        // Pin page boundaries in place. A corner touching any coarse cell always
        // takes the exact coarse height, regardless of the two incident edges.
        unordered_map<uint32_t, float> drops;
        for (auto& [key, heights] : fresh)
        {
            const int32_t x = static_cast<int32_t>(key % cells_x);
            const int32_t z = static_cast<int32_t>(key / cells_x);
            const float h00 = coarse(x, z);
            const float h10 = coarse(x + 1, z);
            const float h01 = coarse(x, z + 1);
            const float h11 = coarse(x + 1, z + 1);
            const bool left   = !is_page(x - 1, z);
            const bool right  = !is_page(x + 1, z);
            const bool bottom = !is_page(x, z - 1);
            const bool top    = !is_page(x, z + 1);
            for (uint32_t i = 1; i < n; ++i)
            {
                const float t = fractions[i];
                if (left)   heights[i * stride]     = h00 + (h01 - h00) * t;
                if (right)  heights[i * stride + n] = h10 + (h11 - h10) * t;
                if (bottom) heights[i]              = h00 + (h10 - h00) * t;
                if (top)    heights[n * stride + i] = h01 + (h11 - h01) * t;
            }

            const bool i00 = corner_interior(x, z);
            const bool i10 = corner_interior(x + 1, z);
            const bool i01 = corner_interior(x, z + 1);
            const bool i11 = corner_interior(x + 1, z + 1);
            if (!i00) heights[0]              = h00;
            if (!i10) heights[n]              = h10;
            if (!i01) heights[n * stride]     = h01;
            if (!i11) heights[n * stride + n] = h11;

            // The road bench on the coarse mesh can be many metres wider than
            // the fine cut. Pinning just one row creates a cliff at that seam.
            // Fade the residual relative to the actual coarse triangles over
            // half a cell. Include isolated corners where only a diagonal
            // neighbour is coarse so either side of a shared edge agrees.
            if (!i00 || !i10 || !i01 || !i11)
            {
                const float inv_n = 1.0f / static_cast<float>(n);
                for (uint32_t j = bottom ? 1u : 0u; j < (top ? n : stride); ++j)
                {
                    const float v = static_cast<float>(j) * inv_n;
                    const float vz = 1.0f - v;
                    for (uint32_t i = left ? 1u : 0u; i < (right ? n : stride); ++i)
                    {
                        if ((i == 0 || i == n) && (j == 0 || j == n))
                            continue;

                        const float u = static_cast<float>(i) * inv_n;
                        const float ux = 1.0f - u;
                        float d2 = 0.25f;
                        if (left)   d2 = min(d2, u * u);
                        if (right)  d2 = min(d2, ux * ux);
                        if (bottom) d2 = min(d2, v * v);
                        if (top)    d2 = min(d2, vz * vz);
                        if (!i00)   d2 = min(d2, u * u + v * v);
                        if (!i10)   d2 = min(d2, ux * ux + v * v);
                        if (!i01)   d2 = min(d2, u * u + vz * vz);
                        if (!i11)   d2 = min(d2, ux * ux + vz * vz);
                        if (d2 < 0.25f)
                        {
                            const float base = terrain_placement::triangle_height(h00, h10, h01, h11, u, v);
                            float& y = heights[j * stride + i];
                            y = base + (y - base) * smooth_step(2.0f * sqrtf(d2));
                        }
                    }
                }
            }
            if (!i00 && !i10 && !i01 && !i11)
                continue;

            // All movable vertices of a coarse triangle receive the same drop.
            // Reduce locally before merging shared vertices across pages.
            float lower_drop = -1.0f;
            float upper_drop = -1.0f;
            for (uint32_t j = 0; j < stride; j++)
            {
                const float fz = fractions[j];
                for (uint32_t i = 0; i < stride; i++)
                {
                    const float fx = fractions[i];
                    const float page = heights[static_cast<size_t>(j) * stride + i];

                    // the same diagonal the coarse mesh uses, br to tl
                    float w[3];
                    bool in[3];
                    float surface = 0.0f;
                    const bool lower = fx + fz <= 1.0f;
                    if (lower)
                    {
                        w[0] = 1.0f - fx - fz; in[0] = i00;
                        w[1] = fx;             in[1] = i10;
                        w[2] = fz;             in[2] = i01;
                        surface = h00 * w[0] + h10 * w[1] + h01 * w[2];
                    }
                    else
                    {
                        w[0] = fx + fz - 1.0f; in[0] = i11;
                        w[1] = 1.0f - fx;      in[1] = i01;
                        w[2] = 1.0f - fz;      in[2] = i10;
                        surface = h11 * w[0] + h01 * w[1] + h10 * w[2];
                    }

                    const float excess = surface - (page - detail_sink);
                    if (excess <= 0.0f)
                    {
                        continue;
                    }

                    float movable = 0.0f;
                    for (uint32_t k = 0; k < 3; k++)
                    {
                        movable += in[k] ? w[k] : 0.0f;
                    }

                    if (movable < 0.05f)
                    {
                        continue;
                    }

                    const float drop = min(excess / movable, 500.0f);
                    float& peak = lower ? lower_drop : upper_drop;
                    peak = max(peak, drop);
                }
            }

            const uint32_t v00 = static_cast<uint32_t>(z) * width + x;
            auto merge_drop = [&](uint32_t vertex, float drop)
            {
                if (drop < 0.0f) return;
                float& slot = drops[vertex];
                slot = max(slot, drop);
            };
            if (i00) merge_drop(v00, lower_drop);
            if (i10) merge_drop(v00 + 1, max(lower_drop, upper_drop));
            if (i01) merge_drop(v00 + width, max(lower_drop, upper_drop));
            if (i11) merge_drop(v00 + width + 1, upper_drop);
        }
        SP_PROFILE_CPU_END();

        // a window shift re-derives far more cells than it changes, only the cells whose page appeared,
        // vanished or moved and the coarse vertices whose drop moved cost a mesh, a blas and a cook
        vector<uint32_t> changed_cells;
        int32_t drop_x0 = numeric_limits<int32_t>::max();
        int32_t drop_z0 = numeric_limits<int32_t>::max();
        int32_t drop_x1 = numeric_limits<int32_t>::min();
        int32_t drop_z1 = numeric_limits<int32_t>::min();
        auto drop_moved = [&](int32_t vx, int32_t vz)
        {
            drop_x0 = min(drop_x0, vx);
            drop_z0 = min(drop_z0, vz);
            drop_x1 = max(drop_x1, vx);
            drop_z1 = max(drop_z1, vz);
        };

        // publish, the ring's outer corners are shared with cells outside, they only ever deepen
        {
            SP_PROFILE_CPU_START("detail_publish");
            unique_lock lock(m_detail_mutex);
            for (int32_t z = rz0; z <= rz1; z++)
            {
                for (int32_t x = rx0; x <= rx1; x++)
                {
                    const uint32_t key = static_cast<uint32_t>(z) * cells_x + x;
                    const auto before  = m_detail_pages.find(key);
                    const auto after   = fresh.find(key);
                    const bool had     = before != m_detail_pages.end();
                    const bool has     = after != fresh.end();
                    if (had != has || (had && before->second != after->second))
                    {
                        changed_cells.push_back(key);
                        const uint32_t chunks_x = (static_cast<uint32_t>(cells_x) + detail_chunk_cells - 1) / detail_chunk_cells;
                        m_detail_atlas_dirty.insert((static_cast<uint32_t>(z) / detail_chunk_cells) * chunks_x + static_cast<uint32_t>(x) / detail_chunk_cells);
                    }

                    if (had && !has)
                    {
                        m_detail_pages.erase(before);
                    }
                }
            }

            for (auto& [key, heights] : fresh)
            {
                m_detail_pages[key] = move(heights);
            }

            for (int32_t vz = rz0; vz <= rz1 + 1; vz++)
            {
                for (int32_t vx = rx0; vx <= rx1 + 1; vx++)
                {
                    const uint32_t index  = static_cast<uint32_t>(vz) * width + vx;
                    const bool boundary   = vx == rx0 || vx == rx1 + 1 || vz == rz0 || vz == rz1 + 1;
                    const auto computed   = drops.find(index);
                    const auto existing   = m_detail_drop.find(index);
                    const float previous  = existing != m_detail_drop.end() ? existing->second : 0.0f;
                    if (boundary)
                    {
                        if (computed != drops.end() && computed->second > previous)
                        {
                            m_detail_drop[index] = computed->second;
                            drop_moved(vx, vz);
                        }
                    }
                    else if (computed != drops.end())
                    {
                        if (existing == m_detail_drop.end() || computed->second != previous)
                        {
                            m_detail_drop[index] = computed->second;
                            drop_moved(vx, vz);
                        }
                    }
                    else if (existing != m_detail_drop.end())
                    {
                        m_detail_drop.erase(existing);
                        drop_moved(vx, vz);
                    }
                }
            }
            SP_PROFILE_CPU_END();
        }

        // the coarse mesh picks up the new drops and the collision its new holes, the flush also
        // commits collision an earlier preview left pending
        // drops only move the render vertices and the collision cooked from them, the heights, their
        // texture and the prop mask baked from them stay as they are
        if (drop_x1 >= drop_x0)
        {
            SP_PROFILE_CPU_START("detail_patch_tiles");
            const int32_t px0 = max(drop_x0 - 2, 0);
            const int32_t pz0 = max(drop_z0 - 2, 0);
            const int32_t px1 = min(drop_x1 + 2, static_cast<int32_t>(m_dense_width) - 1);
            const int32_t pz1 = min(drop_z1 + 2, static_cast<int32_t>(m_dense_height) - 1);
            PatchTilesInRegion(
                static_cast<float>(px0) * mapping.scale_x - mapping.offset_x,
                static_cast<float>(pz0) * mapping.scale_z - mapping.offset_z,
                static_cast<float>(px1) * mapping.scale_x - mapping.offset_x,
                static_cast<float>(pz1) * mapping.scale_z - mapping.offset_z
            );
            SP_PROFILE_CPU_END();
        }
        // Detail changes alter collision materials, not the coarse height samples.
        // Keep preview changes pending until commit, including holes without a vertex drop.
        if (!changed_cells.empty()) m_detail_collision_dirty.Merge(rx0, rz0, rx1, rz1);
        FlushHeightEdits(cook_physics);

        // a chunk's skirts and border normals read the cells next to it, so a change reaches one cell out
        unordered_set<uint64_t> chunks;
        for (const uint32_t key : changed_cells)
        {
            const int32_t x = static_cast<int32_t>(key % cells_x);
            const int32_t z = static_cast<int32_t>(key / cells_x);
            for (int32_t nz = max(z - 1, 0); nz <= min(z + 1, cells_z - 1); nz++)
            {
                for (int32_t nx = max(x - 1, 0); nx <= min(x + 1, cells_x - 1); nx++)
                {
                    chunks.insert(detail_chunk_key(static_cast<uint32_t>(nx) / detail_chunk_cells, static_cast<uint32_t>(nz) / detail_chunk_cells));
                }
            }
        }

        // a preview builds chunks without collision, the commit that follows has the same pages but still needs the cook
        const uint32_t chunk_x0 = static_cast<uint32_t>(rx0) / detail_chunk_cells;
        const uint32_t chunk_z0 = static_cast<uint32_t>(rz0) / detail_chunk_cells;
        const uint32_t chunk_x1 = static_cast<uint32_t>(rx1) / detail_chunk_cells;
        const uint32_t chunk_z1 = static_cast<uint32_t>(rz1) / detail_chunk_cells;
        if (cook_physics)
        {
            for (uint32_t cz = chunk_z0; cz <= chunk_z1; cz++)
            {
                for (uint32_t cx = chunk_x0; cx <= chunk_x1; cx++)
                {
                    if (m_detail_meshes.find(detail_chunk_key(cx, cz)) == m_detail_meshes.end())
                    {
                        continue;
                    }

                    const uint64_t key = detail_chunk_key(cx, cz);
                    Entity* child = m_entity_ptr->GetChildByName(detail_chunk_name(cx, cz));
                    if (child && !child->GetComponent<Physics>() && chunks.find(key) == chunks.end())
                    {
                        m_detail_cook_pending.insert(key);
                        CookNearbyDetailChunks(key);
                    }
                }
            }
        }

        // The normal stencil reaches one cell past the published heights.
        const TerrainDirtyRect affected{ rx0 - 1, rz0 - 1, rx1 + 1, rz1 + 1 };
        for (const uint64_t key : chunks)
        {
            RebuildDetailChunk(static_cast<uint32_t>(key & 0xffffffffu), static_cast<uint32_t>(key >> 32), cook_physics, affected);
        }

        if (!changed_cells.empty() && m_entity_ptr && !m_prop_instance_seed.empty())
        {
            // Include bases straddling the edge of a changed detail page.
            const BoundingBox area = BoundingBox(
                Vector3(rx0 * sx - mapping.offset_x - 1.0f, 0, rz0 * sz - mapping.offset_z - 1.0f),
                Vector3((rx1 + 1) * sx - mapping.offset_x + 1.0f, 0, (rz1 + 1) * sz - mapping.offset_z + 1.0f)
            ) * m_entity_ptr->GetMatrix();
            const Vector3 center = area.GetCenter(), half = area.GetExtents();
            SnapPropsToSurface(center.x, center.z, half.x, half.z, 0.0f, 0.0f, 0.0f, true);
        }

        return !changed_cells.empty() || drop_x1 >= drop_x0;
    }

    void Terrain::RebuildDetailChunk(uint32_t chunk_x, uint32_t chunk_z, bool cook_physics, const TerrainDirtyRect& affected)
    {
        SP_PROFILE_CPU();
        if (!m_entity_ptr)
        {
            return;
        }

        const uint32_t cells_x = m_dense_width - 1;
        const uint32_t cells_z = m_dense_height - 1;
        const uint32_t x_begin = chunk_x * detail_chunk_cells;
        const uint32_t z_begin = chunk_z * detail_chunk_cells;
        const uint32_t x_end   = min(x_begin + detail_chunk_cells, cells_x);
        const uint32_t z_end   = min(z_begin + detail_chunk_cells, cells_z);

        const TerrainGridMapping mapping = GetGridMapping();
        const float sx        = max(mapping.scale_x, 1e-4f);
        const float sz        = max(mapping.scale_z, 1e-4f);
        const uint32_t n      = GetDetailSubdivisions();
        const uint32_t stride = n + 1;
        const float sub_x     = sx / static_cast<float>(n);
        const float sub_z     = sz / static_cast<float>(n);
        const float extent_x  = max(mapping.extent_x, 0.001f);
        const float extent_z  = max(mapping.extent_z, 0.001f);

        // the chunk entity sits at its own corner so the vertices stay small, worlds sit kilometres out
        const float origin_x = static_cast<float>(x_begin) * sx - mapping.offset_x;
        const float origin_z = static_cast<float>(z_begin) * sz - mapping.offset_z;

        // Keep the page pointers and their neighbours under one read lock
        // until all vertex jobs finish, instead of locking for every rim normal.
        shared_lock page_lock(m_detail_mutex);
        auto sample_surface = [&](float lx, float lz, bool& uses_coarse)
        {
            float height;
            if (sample_detail_page(m_detail_pages, mapping, cells_x, cells_z, lx, lz, height, n))
                return height;
            uses_coarse = true;
            return TerrainSystem::SampleHeight(m_positions, m_dense_width, m_dense_height, lx, lz, mapping);
        };
        auto has_page = [&](int64_t x, int64_t z) -> bool
        {
            if (x < 0 || z < 0 || x >= static_cast<int64_t>(cells_x) || z >= static_cast<int64_t>(cells_z))
            {
                return false;
            }

            return m_detail_pages.find(static_cast<uint32_t>(z) * cells_x + static_cast<uint32_t>(x)) != m_detail_pages.end();
        };

        SP_PROFILE_CPU_START("detail_chunk_vertices");
        // Count the page grids and exposed skirt edges before emitting them.
        // A fully populated chunk otherwise reallocates and copies both arrays
        // several times while the camera crosses the streaming boundary.
        struct Page
        {
            const float* heights;
            uint32_t x, z, flags, vertex_offset, index_offset;
        };
        Page pages[detail_chunk_cells * detail_chunk_cells];
        uint32_t page_count = 0;
        uint32_t edge_count = 0;
        // Empty cells emit nothing. Only the subdivision count and the ordered
        // skirt flags of the emitted pages affect indices or meshlet remaps.
        DetailMeshLayout layout;
        static_assert(detail_chunk_cells * detail_chunk_cells == 64);
        layout.mapping = mapping;
        auto& topology = layout.topology;
        topology.reserve(1 + detail_chunk_cells * detail_chunk_cells);
        topology.push_back(n);
        for (uint32_t z = z_begin; z < z_end; z++)
        {
            for (uint32_t x = x_begin; x < x_end; x++)
            {
                const auto page = m_detail_pages.find(z * cells_x + x);
                if (page == m_detail_pages.end() || page->second.size() != static_cast<size_t>(stride) * stride)
                {
                    continue;
                }

                const bool left   = !has_page(static_cast<int64_t>(x) - 1, z);
                const bool right  = !has_page(static_cast<int64_t>(x) + 1, z);
                const bool bottom = !has_page(x, static_cast<int64_t>(z) - 1);
                const bool top    = !has_page(x, static_cast<int64_t>(z) + 1);
                topology.push_back(1u | (left << 1) | (right << 2) | (bottom << 3) | (top << 4));
                pages[page_count] = { page->second.data(), x, z, topology.back(),
                    page_count * stride * stride + edge_count * n * 2,
                    page_count * n * n * 6 + edge_count * n * 12 };
                ++page_count;
                edge_count += left + right + bottom + top;
            }
        }

        // A row and a column share each coordinate and half-precision UV.
        // Compute from the absolute sample index to keep border rounding identical.
        struct Coordinate { float local; uint32_t uv; };
        Coordinate columns[detail_chunk_cells * detail_max_subdivisions + 1];
        Coordinate rows[detail_chunk_cells * detail_max_subdivisions + 1];
        if (page_count)
        {
            for (uint32_t i = 0; i <= (x_end - x_begin) * n; ++i)
            {
                const float x = static_cast<float>(x_begin * n + i) * sub_x - mapping.offset_x;
                columns[i] = { x, vertex_pack::float_to_half((x + mapping.offset_x) / extent_x) };
            }
            for (uint32_t i = 0; i <= (z_end - z_begin) * n; ++i)
            {
                const float z = static_cast<float>(z_begin * n + i) * sub_z - mapping.offset_z;
                rows[i] = { z, static_cast<uint32_t>(vertex_pack::float_to_half((z + mapping.offset_z) / extent_z)) << 16 };
            }
        }

        // An active chunk with unchanged topology already has its index buffer.
        // Keep the generator available if a vertex-only update cannot be used.
        const uint64_t key = detail_chunk_key(chunk_x, chunk_z);
        auto topology_key = [](const shared_ptr<Mesh>& candidate) { return reinterpret_cast<uintptr_t>(candidate.get()); };
        auto same_topology = [&](const shared_ptr<Mesh>& candidate)
        {
            const auto it = m_detail_topology.find(topology_key(candidate));
            return it != m_detail_topology.end() && it->second.topology == topology;
        };
        const auto resident = m_detail_meshes.find(key);
        shared_ptr<Mesh> mesh = resident == m_detail_meshes.end() ? nullptr : resident->second;

        // A rim edit rebuilds adjacent chunks. Keep untouched grids from this same
        // chunk, even if the mesh pool below chooses different destination slices.
        // The resident entry retains its source vertices until all jobs have joined.
        const DetailMeshLayout* previous = nullptr;
        const vector<RHI_Vertex_PosTexNorTan>* source = nullptr;
        if (mesh && page_count && (static_cast<int32_t>(x_begin) < affected.x0 || static_cast<int32_t>(x_end - 1) > affected.x1 ||
                                   static_cast<int32_t>(z_begin) < affected.z0 || static_cast<int32_t>(z_end - 1) > affected.z1))
        {
            const auto it = m_detail_topology.find(topology_key(mesh));
            if (it != m_detail_topology.end() && memcmp(&it->second.mapping, &mapping, sizeof(mapping)) == 0)
            {
                previous = &it->second;
                source = &mesh->GetVertices();
            }
        }

        // Neighbour chunks often have the same dimensions. Reuse the caller's staging arrays.
        static thread_local vector<RHI_Vertex_PosTexNorTan> vertex_scratch;
        static thread_local vector<uint32_t> index_scratch;
        vector<RHI_Vertex_PosTexNorTan> vertices;
        vector<uint32_t> indices;
        if (page_count)
        {
            vertices.swap(vertex_scratch);
            indices.swap(index_scratch);
        }
        // Each job owns the same grid and skirt ranges the serial traversal
        // would append. Shared border samples only read published heights.
        vertices.resize(page_count * stride * stride + edge_count * n * 2);
        const uint32_t index_count = page_count * n * n * 6 + edge_count * n * 12;
        // A growing rim often replaces a smaller strip. Preserve its slices
        // for the next strip, even if the chunk itself stays active. Use real
        // capacities since a recycled mesh may now contain a smaller grid.
        if (page_count && (!mesh || !same_topology(mesh)))
        {
            const auto fits = [&](const shared_ptr<Mesh>& candidate)
            {
                return candidate->GetGlobalVertexCapacity() >= vertices.size() &&
                       candidate->GetGlobalIndexCapacity() >= index_count;
            };
            const bool need_space = !mesh || !fits(mesh);
            size_t best = m_detail_mesh_pool.size();
            size_t best_bytes = SIZE_MAX;
            for (size_t i = m_detail_mesh_pool.size(); i-- > 0;)
            {
                const auto& spare = m_detail_mesh_pool[i];
                if (same_topology(spare))
                {
                    best = i;
                    break;
                }
                if (need_space && fits(spare))
                {
                    const size_t bytes = spare->GetGlobalVertexCapacity() * sizeof(vertices[0]) +
                                         spare->GetGlobalIndexCapacity() * sizeof(indices[0]);
                    if (bytes < best_bytes)
                    {
                        best = i;
                        best_bytes = bytes;
                    }
                }
            }
            if (best != m_detail_mesh_pool.size())
            {
                if (mesh) mesh->InvalidateAllBlas();
                mesh.swap(m_detail_mesh_pool[best]);
                if (!m_detail_mesh_pool[best])
                {
                    m_detail_mesh_pool[best].swap(m_detail_mesh_pool.back());
                    m_detail_mesh_pool.pop_back();
                }
            }
        }
        const bool build_indices = !mesh || !same_topology(mesh);
        if (build_indices) indices.resize(index_count);
        // Both vertex and index emission must traverse the skirt segments in the same order.
        auto for_each_skirt = [&](const Page& page, auto&& emit)
        {
            auto edge = [&](uint32_t first, uint32_t step)
            {
                for (uint32_t k = 0; k < n; ++k)
                {
                    const uint32_t a = page.vertex_offset + first + k * step;
                    emit(a, a + step);
                }
            };
            if (page.flags & 8u)  edge(0, 1);
            if (page.flags & 16u) edge(n * stride, 1);
            if (page.flags & 2u)  edge(0, stride);
            if (page.flags & 4u)  edge(n, stride);
        };
        auto emit_indices = [&](const Page& page)
        {
            uint32_t* out = indices.data() + page.index_offset;
            for (uint32_t j = 0; j < n; ++j)
            for (uint32_t i = 0; i < n; ++i)
            {
                const uint32_t bl = page.vertex_offset + j * stride + i;
                const uint32_t br = bl + 1;
                const uint32_t tl = bl + stride;
                const uint32_t quad[] = { br, bl, tl, br, tl, tl + 1 };
                out = copy_n(quad, 6, out);
            }
            // Both windings cover cracks from either side of the coarse border.
            uint32_t low = page.vertex_offset + stride * stride;
            for_each_skirt(page, [&](uint32_t a, uint32_t b)
            {
                const uint32_t wall[] = { a, b, low + 1, a, low + 1, low, a, low + 1, b, a, low, low + 1 };
                out = copy_n(wall, 12, out);
                low += 2;
            });
        };
        // A one-subdivision page or large coordinate rounding can reach beyond
        // the immediate neighbour. Only remember pages inside the normal stencil.
        auto local_stencil = [n](const Coordinate* axis, uint32_t cell, float step, float offset, float scale)
        {
            return (axis[0].local - step + offset) / scale >= static_cast<float>(cell - 1) &&
                   (axis[n].local + step + offset) / scale <  static_cast<float>(cell + 2);
        };
        auto emit_pages = [&](uint32_t begin, uint32_t end)
        {
            for (uint32_t page = begin; page < end; ++page)
            {
                const auto& [heights, x, z, flags, base, index_offset] = pages[page];
                const uint32_t cell = (z - z_begin) * detail_chunk_cells + x - x_begin;
                if (previous && flags == 1 && previous->page_starts[cell] &&
                    (static_cast<int32_t>(x) < affected.x0 || static_cast<int32_t>(x) > affected.x1 ||
                     static_cast<int32_t>(z) < affected.z0 || static_cast<int32_t>(z) > affected.z1))
                {
                    const uint32_t start = previous->page_starts[cell] - 1;
                    if (start + stride * stride <= source->size())
                    {
                        copy_n(source->data() + start, stride * stride, vertices.data() + base);
                        layout.page_starts[cell] = base + 1;
                        if (build_indices) emit_indices(pages[page]);
                        continue;
                    }
                }
                const float page_x = static_cast<float>(x) * sx - mapping.offset_x;
                const float page_z = static_cast<float>(z) * sz - mapping.offset_z;
                const bool river   = m_river_network && m_river_network->Reaches(page_x, page_z, page_x + sx, page_z + sz);
                bool uses_coarse = flags != 1;
                uint32_t vertex_cursor = base;
                const bool left   = (flags & 2u) != 0;
                const bool right  = (flags & 4u) != 0;
                const bool bottom = (flags & 8u) != 0;
                const bool top    = (flags & 16u) != 0;
                for (uint32_t j = 0; j < stride; j++)
                {
                    const auto& row = rows[(z - z_begin) * n + j];
                    const float lz = row.local;
                    for (uint32_t i = 0; i < stride; i++)
                    {
                        const auto& column = columns[(x - x_begin) * n + i];
                        const float lx = column.local;
                        const float y  = heights[static_cast<size_t>(j) * stride + i];

                        // inside the page the neighbours are its own samples, only the rim reads across into the next cell
                        const float h_left   = i > 0 ? heights[static_cast<size_t>(j) * stride + i - 1] : sample_surface(lx - sub_x, lz, uses_coarse);
                        const float h_right  = i < n ? heights[static_cast<size_t>(j) * stride + i + 1] : sample_surface(lx + sub_x, lz, uses_coarse);
                        const float h_bottom = j > 0 ? heights[static_cast<size_t>(j - 1) * stride + i] : sample_surface(lx, lz - sub_z, uses_coarse);
                        const float h_top    = j < n ? heights[static_cast<size_t>(j + 1) * stride + i] : sample_surface(lx, lz + sub_z, uses_coarse);
                        Vector3 normal = Vector3(-(h_right - h_left) / (2.0f * sub_x), 1.0f, -(h_top - h_bottom) / (2.0f * sub_z)).Normalized();

                        float border = numeric_limits<float>::max();
                        if (left)   border = min(border, static_cast<float>(i) * sub_x);
                        if (right)  border = min(border, static_cast<float>(n - i) * sub_x);
                        if (bottom) border = min(border, static_cast<float>(j) * sub_z);
                        if (top)    border = min(border, static_cast<float>(n - j) * sub_z);
                        if (border < detail_normal_blend)
                        {
                            const Vector3 coarse = TerrainSystem::SampleNormal(m_positions, m_dense_width, m_dense_height, lx, lz, mapping);
                            const float t = smooth_step(border / detail_normal_blend);
                            normal = (coarse * (1.0f - t) + normal * t).Normalized();
                        }

                        auto& vertex = vertices[vertex_cursor++];
                        vertex.set_position(Vector3(lx - origin_x, y, lz - origin_z));
                        vertex.uv = column.uv | row.uv;
                        if (river)
                        {
                            // the shader derives the terrain uv from the world position, so these pages carry
                            // the loose sediment as 2..3 and the height over the water around 10
                            const RiverNetwork::Shape shape = m_river_network->Evaluate(lx, lz, y);
                            vertex.uv = vertex_pack::float_to_half(2.0f + shape.sediment) |
                                (static_cast<uint32_t>(vertex_pack::float_to_half(10.0f + clamp(y - shape.level, -4.0f, 6.0f))) << 16);
                        }
                        write_tangent(vertex, normal);
                    }
                }

                if (!uses_coarse &&
                    local_stencil(columns + (x - x_begin) * n, x, sub_x, mapping.offset_x, sx) &&
                    local_stencil(rows + (z - z_begin) * n, z, sub_z, mapping.offset_z, sz))
                    layout.page_starts[cell] = base + 1;
                if (build_indices) emit_indices(pages[page]);

                for_each_skirt(pages[page], [&](uint32_t a, uint32_t b)
                {
                    RHI_Vertex_PosTexNorTan low_a = vertices[a];
                    RHI_Vertex_PosTexNorTan low_b = vertices[b];
                    low_a.pos[1] -= detail_skirt;
                    low_b.pos[1] -= detail_skirt;
                    vertices[vertex_cursor++] = low_a;
                    vertices[vertex_cursor++] = low_b;
                });
            }
        };
        if (page_count > 1 && vertices.size() >= 1024)
            ThreadPool::ParallelLoop(emit_pages, page_count);
        else
            emit_pages(0, page_count);
        page_lock.unlock();
        SP_PROFILE_CPU_END();

        const string name  = detail_chunk_name(chunk_x, chunk_z);
        Entity* child      = m_entity_ptr->GetChildByName(name);
        const bool streaming = Engine::IsPlayingUnpaused() && !ProgressTracker::IsLoading();
        if (vertices.empty())
        {
            if (child)
            {
                // Keep the render and its view entry alive across window shifts. Deleting
                // even one chunk forces the next simulation tick to wait for rendering.
                const auto mesh = m_detail_meshes.find(key);
                const bool recycle = streaming && mesh != m_detail_meshes.end() && reusable_detail(child, mesh->second.get());
                child->SetActive(false);
                if (Render* render = child->GetComponent<Render>()) render->ClearMesh();
                if (recycle)
                {
                    // The next chunk can be visible for several frames before its
                    // collision cook. Never reactivate the previous shape at its new pose.
                    if (Physics* physics = child->GetComponent<Physics>()) physics->Remove();
                    child->SetObjectName("terrain_detail_unused_" + to_string(child->GetObjectId()));
                    m_detail_entity_pool.push_back(child->GetObjectId());
                }
                else
                {
                    World::RemoveEntity(child);
                }
            }
            // Keep the arena slices for incoming chunks instead of leaking them on every window shift.
            if (auto it = m_detail_meshes.find(key); it != m_detail_meshes.end())
            {
                it->second->InvalidateAllBlas();
                m_detail_mesh_pool.push_back(move(it->second));
                m_detail_meshes.erase(it);
            }
            m_detail_cook_pending.erase(key);
            TakeDetailCook(key);
            return;
        }

        SP_PROFILE_CPU_START("detail_chunk_mesh");
        bool recycled = false;
        while (!child && streaming && !m_detail_entity_pool.empty())
        {
            const uint64_t id = m_detail_entity_pool.back();
            m_detail_entity_pool.pop_back();
            // Detached chunks awaiting deferred deletion no longer appear in the child list.
            Entity* spare = m_entity_ptr->GetChildByName("terrain_detail_unused_" + to_string(id));
            if (spare && spare->GetObjectId() == id && !spare->IsActive() && reusable_detail(spare, nullptr))
            {
                child = spare;
                child->SetObjectName(name);
                child->GetComponent<Render>()->ClearMaterialOverride();
                child->SetActive(true);
                recycled = true;
            }
        }
        if (!child)
        {
            child = World::CreateTerrainDetail(m_entity_ptr, name);
        }
        child->SetPositionLocal(Vector3(origin_x, 0.0f, origin_z));

        // Rebuild topology in the existing slices. Only a chunk that outgrows its
        // allocation needs new arena space; normal traversal recycles retired chunks.
        SP_PROFILE_CPU_START("detail_chunk_geometry");
        bool refitted = false;
        bool identical = false;
        if (mesh && same_topology(mesh))
        {
            // A halo edit can leave a neighbour's packed normals and positions
            // unchanged. Keep its resident meshlets and BLAS in that case.
            const auto& current = mesh->GetVertices();
            identical = current.size() == vertices.size() &&
                memcmp(current.data(), vertices.data(), vertices.size() * sizeof(vertices[0])) == 0;
            // A neighbouring page can change a rim normal without moving a
            // triangle. The dynamic BLAS reads positions and indices only.
            const bool moved = !identical && !std::equal(current.begin(), current.end(), vertices.begin(), vertices.end(),
                [](const auto& a, const auto& b) { return memcmp(a.pos, b.pos, sizeof(a.pos)) == 0; });
            refitted = identical || mesh->UpdateVertices(vertices, moved);
        }
        if (!identical || recycled || resident == m_detail_meshes.end() || resident->second != mesh)
            TakeDetailCook(key);
        if (!refitted && !build_indices)
        {
            indices.resize(index_count);
            for (uint32_t page = 0; page < page_count; ++page) emit_indices(pages[page]);
        }
        if (!refitted && (!mesh || !mesh->UpdateGeometry(vertices, indices, true)))
        {
            if (mesh)
            {
                // An undersized slice still fits a future partial chunk. Bound
                // the extra CPU backing retained across repeated growth.
                mesh->InvalidateAllBlas();
                if (m_detail_mesh_pool.size() < 32)
                    m_detail_mesh_pool.push_back(move(mesh));
                else
                    m_detail_topology.erase(topology_key(mesh));
            }
            mesh = make_shared<Mesh>();
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale), false);
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessSkipCache), true);
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessMeshletsScan), true);
            mesh->SetDynamic(true);
            mesh->SetPersistent(false);
            mesh->AddGeometry(vertices, indices);
            mesh->CreateGpuBuffers();
        }
        vertices.swap(vertex_scratch);
        indices.swap(index_scratch);
        mesh->SetObjectName(name);
        SP_PROFILE_CPU_END();

        Render* render = child->GetComponent<Render>();
        if (!render)
        {
            render = child->AddComponent<Render>();
        }
        render->SetMesh(mesh.get());
        if (recycled) World::GetBoundingBox().Merge(render->GetBoundingBox());
        // simplified collision pulls the chunk borders in and opens cracks between neighbouring chunks
        render->SetFlag(RenderFlags::PreserveCollisionGeometry);
        if (m_material && render->GetMaterial() != m_material.get())
        {
            render->SetMaterial(m_material);
        }
        m_detail_meshes[key] = mesh;
        m_detail_topology[topology_key(mesh)] = move(layout);
        SP_PROFILE_CPU_END();

        if (cook_physics)
        {
            m_detail_cook_pending.insert(key);
            CookNearbyDetailChunks(key);
        }
    }

    void Terrain::DestroyDetail()
    {
        if (m_entity_ptr)
        {
            vector<Entity*> children = m_entity_ptr->GetChildren();
            for (Entity* child : children)
            {
                if (child && child->GetObjectName().rfind("terrain_detail_", 0) == 0)
                {
                    // Collision streaming runs again before deferred deletion.
                    child->SetActive(false);
                    if (Render* render = child->GetComponent<Render>())
                    {
                        render->ClearMesh();
                    }
                    World::RemoveEntity(child);
                }
            }
        }

        {
            unique_lock lock(m_detail_mutex);
            m_detail_pages.clear();
            m_detail_drop.clear();
            m_detail_meshes.clear();
            m_detail_mesh_pool.clear();
            m_detail_entity_pool.clear();
            m_detail_topology.clear();
            m_detail_collision_dirty.Clear();
            m_detail_dirty.clear();
            m_detail_dirty_cook = false;
        }
        m_detail_road_chunks.clear();
        m_detail_window_x = INT32_MIN;
        m_detail_window_z = INT32_MIN;
        m_detail_window_queue.clear();
        m_detail_stream_cooldown = false;
        m_detail_next_pages.reset();
        m_detail_window_queued.clear();
        m_detail_cook_pending.clear();
        m_detail_cook.store(nullptr);
        m_detail_cooks = {};
        m_detail_prefetch_epoch = UINT64_MAX;
        m_detail_textures_stale = false;

        if (m_detail_table_gpu)
        {
            UploadDetailTextures();
        }
    }

    void Terrain::UpdateDetailWindow()
    {
        if (!HasHeightfield() || !m_entity_ptr || m_dense_width < 2 || m_dense_height < 2)
        {
            return;
        }

        Camera* camera = World::GetCamera();
        if (!camera || !camera->GetEntity())
        {
            return;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const Vector3 local    = m_entity_ptr->GetMatrix().Inverted() * camera->GetEntity()->GetPosition();
        const int32_t window_x = static_cast<int32_t>(floorf((local.x + mapping.offset_x) / max(mapping.scale_x, 1e-4f) / detail_chunk_cells));
        const int32_t window_z = static_cast<int32_t>(floorf((local.z + mapping.offset_z) / max(mapping.scale_z, 1e-4f) / detail_chunk_cells));
        if (window_x == m_detail_window_x && window_z == m_detail_window_z)
        {
            return;
        }

        const int32_t chunks_x = static_cast<int32_t>((m_dense_width - 1 + detail_chunk_cells - 1) / detail_chunk_cells);
        const int32_t chunks_z = static_cast<int32_t>((m_dense_height - 1 + detail_chunk_cells - 1) / detail_chunk_cells);

        // A stationary pad can enter or leave the GPU window without a mesh
        // edit. Retire its old table entry and upload only the new rim.
        if (m_detail_table_gpu)
        {
            const uint32_t n = GetDetailSubdivisions();
            const DetailAtlasWindow previous(m_detail_window_x, m_detail_window_z, n, chunks_x, chunks_z);
            const DetailAtlasWindow current(window_x, window_z, n, chunks_x, chunks_z);
            auto mark_rim = [&](const DetailAtlasWindow& from, const DetailAtlasWindow& other)
            {
                if (from.center_x == INT32_MIN)
                    return;

                for (int32_t z = max(0, from.center_z - from.radius); z <= min(chunks_z - 1, from.center_z + from.radius); ++z)
                for (int32_t x = max(0, from.center_x - from.radius); x <= min(chunks_x - 1, from.center_x + from.radius); ++x)
                {
                    if (!other.contains(x, z))
                        m_detail_atlas_dirty.insert(static_cast<uint32_t>(z * chunks_x + x));
                }
            };
            mark_rim(previous, current);
            mark_rim(current, previous);
            m_detail_textures_stale |= !m_detail_atlas_dirty.empty();
        }
        else if (!m_detail_pages.empty())
        {
            m_detail_textures_stale = true;
        }

        unordered_set<uint64_t> next;
        for (int32_t z = window_z - detail_road_window; z <= window_z + detail_road_window; z++)
        {
            for (int32_t x = window_x - detail_road_window; x <= window_x + detail_road_window; x++)
            {
                if (x >= 0 && z >= 0 && x < chunks_x && z < chunks_z)
                {
                    next.insert(detail_chunk_key(static_cast<uint32_t>(x), static_cast<uint32_t>(z)));
                }
            }
        }

        // the first window builds in one go, a load expects its surroundings finished, later shifts stream
        const bool first = m_detail_window_x == INT32_MIN;
        vector<uint64_t> changed;
        if (!m_road_carve_jobs.empty() || GetDetailSubdivisions() >= 4)
        {
            for (uint64_t key : next)
            {
                if (m_detail_road_chunks.find(key) == m_detail_road_chunks.end())
                {
                    changed.push_back(key);
                }
            }
            for (uint64_t key : m_detail_road_chunks)
            {
                if (next.find(key) == next.end())
                {
                    changed.push_back(key);
                }
            }
        }

        for (const uint64_t key : changed)
        {
            if (first)
            {
                const int32_t x = static_cast<int32_t>(key & 0xffffffffu) * static_cast<int32_t>(detail_chunk_cells);
                const int32_t z = static_cast<int32_t>(key >> 32) * static_cast<int32_t>(detail_chunk_cells);
                MarkDetailDirtyCells(x, z, x + static_cast<int32_t>(detail_chunk_cells) - 1, z + static_cast<int32_t>(detail_chunk_cells) - 1, true);
            }
            else if (m_detail_window_queued.insert(key).second)
            {
                m_detail_window_queue.push_back(key);
            }
        }

        // nearest first, the chunks the camera heads into are the ones that show
        if (!m_detail_window_queue.empty())
        {
            // A fresh window has no prefetched first page. Give a distant
            // chunk one frame to start its worker. The usual collision and
            // camera checks in FlushDetail still service urgent pages now.
            if (!m_detail_next_pages && Engine::IsPlayingUnpaused() && !ProgressTracker::IsLoading() &&
                ThreadPool::GetThreadCount() > 0 && GetDetailSubdivisions() >= 4)
                m_detail_stream_cooldown = true;
            auto distance = [window_x, window_z](uint64_t key) -> int32_t
            {
                const int32_t dx = static_cast<int32_t>(key & 0xffffffffu) - window_x;
                const int32_t dz = static_cast<int32_t>(key >> 32) - window_z;
                return dx * dx + dz * dz;
            };
            sort(m_detail_window_queue.begin(), m_detail_window_queue.end(), [&](uint64_t a, uint64_t b)
            {
                return distance(a) < distance(b);
            });
        }

        m_detail_road_chunks = move(next);
        m_detail_window_x    = window_x;
        m_detail_window_z    = window_z;
    }

    void Terrain::MarkRoadDetailDirty(int32_t x0, int32_t z0, int32_t x1, int32_t z1)
    {
        if (m_detail_window_x == INT32_MIN)
        {
            return;
        }

        const int32_t span = static_cast<int32_t>(detail_chunk_cells);
        x0 = max(x0, (m_detail_window_x - detail_road_window) * span);
        z0 = max(z0, (m_detail_window_z - detail_road_window) * span);
        x1 = min(x1, (m_detail_window_x + detail_road_window + 1) * span - 1);
        z1 = min(z1, (m_detail_window_z + detail_road_window + 1) * span - 1);
        if (x1 >= x0 && z1 >= z0)
        {
            MarkDetailDirtyCells(x0, z0, x1, z1, true);
        }
    }

    void Terrain::UploadDetailTextures()
    {
        SP_PROFILE_CPU();

        m_detail_atlas_dirty.clear();
        m_detail_table_cpu.clear();

        auto clear = [this]()
        {
            m_detail_table_gpu_retired = move(m_detail_table_gpu);
            m_detail_atlas_gpu_retired = move(m_detail_atlas_gpu);
            m_detail_gpu_subdivisions  = 0;
            PushToRenderer();
        };

        if (m_dense_width < 2 || m_dense_height < 2 || m_detail_window_x == INT32_MIN || m_detail_pages.empty())
        {
            clear();
            return;
        }

        const uint32_t cells_x  = m_dense_width - 1;
        const uint32_t cells_z  = m_dense_height - 1;
        const uint32_t chunks_x = (cells_x + detail_chunk_cells - 1) / detail_chunk_cells;
        const uint32_t chunks_z = (cells_z + detail_chunk_cells - 1) / detail_chunk_cells;
        const uint32_t n        = GetDetailSubdivisions();
        const uint32_t stride   = n + 1;
        const uint32_t block    = detail_chunk_cells * stride;

        shared_lock lock(m_detail_mutex);

        const DetailAtlasWindow window(m_detail_window_x, m_detail_window_z, n, chunks_x, chunks_z);
        const uint32_t rows = (window.width * window.height + detail_atlas_blocks_per_row - 1) / detail_atlas_blocks_per_row;
        vector<uint8_t> table_bytes(static_cast<size_t>(chunks_x) * chunks_z * sizeof(float), 0);
        float* table = reinterpret_cast<float*>(table_bytes.data());

        const uint32_t atlas_w = detail_atlas_blocks_per_row * block;
        const uint32_t atlas_h = rows * block;
        vector<uint8_t> atlas_bytes(static_cast<size_t>(atlas_w) * atlas_h * sizeof(float));
        float* atlas = reinterpret_cast<float*>(atlas_bytes.data());
        fill(atlas, atlas + static_cast<size_t>(atlas_w) * atlas_h, -numeric_limits<float>::max());

        for (const auto& [key, heights] : m_detail_pages)
        {
            if (heights.size() != static_cast<size_t>(stride) * stride)
            {
                continue;
            }

            const uint32_t cx    = key % cells_x;
            const uint32_t cz    = key / cells_x;
            const uint32_t chunk_x = cx / detail_chunk_cells;
            const uint32_t chunk_z = cz / detail_chunk_cells;
            if (!window.contains(chunk_x, chunk_z))
                continue;

            const uint32_t slot = window.slot(chunk_x, chunk_z);
            table[chunk_z * chunks_x + chunk_x] = static_cast<float>(slot + 1);
            const uint32_t base_x = (slot % detail_atlas_blocks_per_row) * block + (cx % detail_chunk_cells) * stride;
            const uint32_t base_z = (slot / detail_atlas_blocks_per_row) * block + (cz % detail_chunk_cells) * stride;
            for (uint32_t z = 0; z < stride; z++)
            {
                memcpy(&atlas[static_cast<size_t>(base_z + z) * atlas_w + base_x], &heights[static_cast<size_t>(z) * stride], stride * sizeof(float));
            }
        }
        lock.unlock();
        m_detail_table_cpu.assign(table, table + static_cast<size_t>(chunks_x) * chunks_z);

        m_detail_table_gpu_retired = move(m_detail_table_gpu);
        m_detail_atlas_gpu_retired = move(m_detail_atlas_gpu);
        m_detail_table_gpu = make_shared<RHI_Texture>(
            RHI_Texture_Type::Type2D,
            chunks_x, chunks_z, 1, 1,
            RHI_Format::R32_Float, RHI_Texture_Srv,
            "terrain_detail_table", to_single_mip_slice(table_bytes)
        );
        m_detail_atlas_gpu = make_shared<RHI_Texture>(
            RHI_Texture_Type::Type2D,
            atlas_w, atlas_h, 1, 1,
            RHI_Format::R32_Float, RHI_Texture_Srv,
            "terrain_detail_atlas", to_single_mip_slice(atlas_bytes)
        );
        m_detail_gpu_subdivisions = n;
        PushToRenderer();
    }

    void Terrain::UpdateDetailTextures()
    {
        SP_PROFILE_CPU();

        const uint32_t cells_x  = m_dense_width - 1;
        const uint32_t cells_z  = m_dense_height - 1;
        const uint32_t chunks_x = (cells_x + detail_chunk_cells - 1) / detail_chunk_cells;
        const uint32_t chunks_z = (cells_z + detail_chunk_cells - 1) / detail_chunk_cells;
        const uint32_t n        = GetDetailSubdivisions();
        const uint32_t stride   = n + 1;
        const uint32_t block    = detail_chunk_cells * stride;
        const DetailAtlasWindow window(m_detail_window_x, m_detail_window_z, n, chunks_x, chunks_z);
        const bool fits =
            m_detail_table_gpu && m_detail_atlas_gpu &&
            m_detail_table_gpu->GetRhiResource() && m_detail_atlas_gpu->GetRhiResource() &&
            m_detail_gpu_subdivisions == n &&
            m_detail_table_gpu->GetWidth() == chunks_x && m_detail_table_gpu->GetHeight() == chunks_z &&
            m_detail_atlas_gpu->GetWidth() == detail_atlas_blocks_per_row * block;
        if (!fits)
        {
            UploadDetailTextures();
            return;
        }

        uint32_t table_x0 = chunks_x;
        uint32_t table_z0 = chunks_z;
        uint32_t table_x1 = 0;
        uint32_t table_z1 = 0;
        auto set_entry = [&](uint32_t x, uint32_t z, float entry)
        {
            float& previous = m_detail_table_cpu[z * chunks_x + x];
            if (previous != entry)
            {
                previous = entry;
                table_x0 = min(table_x0, x);
                table_z0 = min(table_z0, z);
                table_x1 = max(table_x1, x);
                table_z1 = max(table_z1, z);
            }
        };
        vector<float> block_heights(static_cast<size_t>(block) * block);
        {
            shared_lock lock(m_detail_mutex);
            for (const uint32_t chunk : m_detail_atlas_dirty)
            {
                const uint32_t chunk_x = chunk % chunks_x;
                const uint32_t chunk_z = chunk / chunks_x;
                if (!window.contains(chunk_x, chunk_z))
                {
                    set_entry(chunk_x, chunk_z, 0.0f);
                    continue;
                }

                fill(block_heights.begin(), block_heights.end(), -numeric_limits<float>::max());
                bool any = false;
                for (uint32_t cz = chunk_z * detail_chunk_cells; cz < min((chunk_z + 1) * detail_chunk_cells, cells_z); cz++)
                {
                    for (uint32_t cx = chunk_x * detail_chunk_cells; cx < min((chunk_x + 1) * detail_chunk_cells, cells_x); cx++)
                    {
                        const auto page = m_detail_pages.find(cz * cells_x + cx);
                        if (page == m_detail_pages.end() || page->second.size() != static_cast<size_t>(stride) * stride)
                        {
                            continue;
                        }

                        any = true;
                        const uint32_t base_x = (cx % detail_chunk_cells) * stride;
                        const uint32_t base_z = (cz % detail_chunk_cells) * stride;
                        for (uint32_t z = 0; z < stride; z++)
                        {
                            memcpy(&block_heights[static_cast<size_t>(base_z + z) * block + base_x], &page->second[static_cast<size_t>(z) * stride], stride * sizeof(float));
                        }
                    }
                }

                const uint32_t index = window.slot(chunk_x, chunk_z);
                if (any)
                {
                    const uint32_t x = (index % detail_atlas_blocks_per_row) * block;
                    const uint32_t y = (index / detail_atlas_blocks_per_row) * block;
                    Renderer::QueueTextureRegionUpload(m_detail_atlas_gpu, x, y, block, block, block_heights.data());
                }
                set_entry(chunk_x, chunk_z, any ? static_cast<float>(index + 1) : 0.0f);
            }
        }
        m_detail_atlas_dirty.clear();

        if (table_x0 <= table_x1 && table_z0 <= table_z1)
        {
            const uint32_t width  = table_x1 - table_x0 + 1;
            const uint32_t height = table_z1 - table_z0 + 1;
            vector<float> entries(static_cast<size_t>(width) * height);
            for (uint32_t z = 0; z < height; z++)
            {
                memcpy(&entries[static_cast<size_t>(z) * width], &m_detail_table_cpu[static_cast<size_t>(table_z0 + z) * chunks_x + table_x0], width * sizeof(float));
            }

            Renderer::QueueTextureRegionUpload(m_detail_table_gpu, table_x0, table_z0, width, height, entries.data());
        }
    }
}
