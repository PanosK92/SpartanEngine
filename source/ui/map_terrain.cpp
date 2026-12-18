/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "map_terrain.h"
#include "../core/thread_pool.h"
#include "../core/timer.h"
#include "../rendering/render_thread.h"
#include "../rhi/texture.h"
#include "../world/entity.h"
#include "../world/terrain/terrain_habitat.h"
#include "../world/world.h"
#include "../world/components/terrain.h"

using namespace std;
using namespace spartan::math;

namespace spartan::map_terrain
{
    namespace
    {
        struct Surface
        {
            uint64_t id       = 0;
            uint64_t revision = 0;
            float sea         = 0.0f;
            Vector2 canopy;
            Vector2 min_xz;
            Vector2 max_xz;

            bool operator==(const Surface&) const = default;
        };

        struct Snapshot
        {
            Surface surface;
            uint32_t width       = 0;
            uint32_t height      = 0;
            uint32_t mask_width  = 0;
            uint32_t mask_height = 0;
            vector<float> elevations;
            vector<uint8_t> mask;
            shared_ptr<RHI_Texture> image;
        };

        Surface displayed;
        shared_ptr<RHI_Texture> texture, retired;
        shared_ptr<Snapshot> pending;
        future<void> task;
        double next_check = 0.0;

        // Woodland and olive groves share the biome mask but have different placement rules.
        Vector2 canopy_cover(const Terrain& terrain)
        {
            Vector2 density;
            if (terrain.GetSpawnBiomeProps())
            {
                for (const TerrainScatterLayer& layer : terrain.GetScatterLayers())
                {
                    if ((layer.flags & TerrainScatterFlags_Canopy) && terrain.IsScatterActive(layer))
                    {
                        float& trees = layer.habitat == 2 ? density.y : density.x;
                        trees += max(layer.density, 0.0f);
                    }
                }
            }
            // Projected crown coverage saturates as the tree density per hectare rises.
            return density / (density + Vector2(400.0f));
        }

        // Like the ocean renderer, only flood low ground connected to the edge. The island
        // has a nearly flat seabed, so depth alone cannot distinguish reefs from open water.
        vector<uint8_t> distance_to_land(const Snapshot& map)
        {
            const int w = static_cast<int>(map.width);
            const int h = static_cast<int>(map.height);
            vector<uint8_t> distance(w * h);
            vector<int> queue;
            auto flood = [&](int i)
            {
                if (!distance[i] && map.elevations[i] <= 0.0f)
                {
                    distance[i] = 255;
                    queue.push_back(i);
                }
            };
            for (int x = 0; x < w; ++x)
            {
                flood(x);
                flood((h - 1) * w + x);
            }
            for (int y = 0; y < h; ++y)
            {
                flood(y * w);
                flood(y * w + w - 1);
            }
            for (size_t head = 0; head < queue.size(); ++head)
            {
                const int i = queue[head];
                if (i % w > 0)     flood(i - 1);
                if (i % w < w - 1) flood(i + 1);
                if (i >= w)        flood(i - w);
                if (i < w * h - w) flood(i + w);
            }

            // Two chamfer sweeps give the width of the shallows in thirds of a cell.
            for (int step : {1, -1})
            {
                int i = step == 1 ? 0 : w * h - 1;
                for (int y = 0; y < h; ++y)
                {
                    for (int x = 0; x < w; ++x, i += step)
                    {
                        int d = distance[i];
                        if (!d) continue;
                        if (x) d = min(d, distance[i - step] + 3);
                        if (y)
                        {
                            const int row = i - step * w;
                            d = min(d, distance[row] + 3);
                            if (x)         d = min(d, distance[row - step] + 4);
                            if (x < w - 1) d = min(d, distance[row + step] + 4);
                        }
                        distance[i] = static_cast<uint8_t>(d);
                    }
                }
            }
            return distance;
        }

        Vector3 cover(const Snapshot& map, float u, float v)
        {
            if (map.mask.empty()) return Vector3(0.75f, 0.5f, 0.5f);

            const float x = u * (map.mask_width - 1);
            const float y = v * (map.mask_height - 1);
            const uint32_t ix = min(static_cast<uint32_t>(x), map.mask_width - 2);
            const uint32_t iy = min(static_cast<uint32_t>(y), map.mask_height - 2);
            auto tap = [&](uint32_t cx, uint32_t cy)
            {
                const uint8_t* rgb = &map.mask[(cy * map.mask_width + cx) * 4];
                return Vector3(rgb[0], rgb[1], rgb[2]);
            };
            return Vector3::Lerp(
                Vector3::Lerp(tap(ix, iy),     tap(ix + 1, iy),     x - ix),
                Vector3::Lerp(tap(ix, iy + 1), tap(ix + 1, iy + 1), x - ix), y - iy
            ) * (1.0f / 255.0f);
        }

        void build(Snapshot& map)
        {
            using terrain_habitat::smooth;
            const auto distance = distance_to_land(map);
            const auto& heights = map.elevations;
            const uint32_t w    = map.width;
            const uint32_t h    = map.height;
            const Vector2 cell  = (map.surface.max_xz - map.surface.min_xz) / Vector2(w - 1, h - 1);

            vector<RHI_Texture_Slice> slices(1);
            slices[0].mips.resize(1);
            auto& bytes = slices[0].mips[0].bytes;
            bytes.resize(w * h * 4);
            auto* pixel = reinterpret_cast<uint8_t*>(bytes.data());
            for (uint32_t y = 0; y < h; ++y)
            {
                const float wz = map.surface.min_xz.y + y * cell.y;
                for (uint32_t x = 0; x < w; ++x)
                {
                    const uint32_t i = y * w + x;
                    const float wx = map.surface.min_xz.x + x * cell.x;
                    Vector3 color(9, 41, 71);
                    if (distance[i])
                    {
                        if (distance[i] < 255)
                        {
                            const float shelf = 0.80f + 0.40f * terrain_habitat::noise(wx / 165, wz / 165, 135u);
                            const float depth = (distance[i] * cell.x / 3.0f - heights[i] * 8.0f) * shelf;
                            color = color.Lerp(Vector3(12, 98, 135), 1.0f - smooth(depth / 700.0f));
                            color = color.Lerp(Vector3(47, 184, 183), 1.0f - smooth(depth / 235.0f));
                            color = color.Lerp(Vector3(152, 231, 207), 1.0f - smooth(depth / 65.0f));
                        }
                    }
                    else
                    {
                        // Sun from the north-west. Blend local slope with the broader hillside so
                        // steps in the height samples don't turn into speckles at island scale.
                        auto gradient = [&](uint32_t radius)
                        {
                            const float dx = heights[y * w + min(w - 1, x + radius)] - heights[y * w + (x > radius ? x - radius : 0)];
                            const float dz = heights[min(h - 1, y + radius) * w + x] - heights[(y > radius ? y - radius : 0) * w + x];
                            return Vector2(dx, dz) / (cell * (2.0f * radius));
                        };
                        const Vector2 normal = gradient(1) * 0.15f + gradient(4) * 0.50f + gradient(12) * 0.35f;
                        const float dx = normal.x;
                        const float dz = normal.y;
                        const float slope = sqrtf(dx * dx + dz * dz);
                        const float light = clamp((1.0f + 1.15f * (dx - dz)) / sqrtf(1.0f + slope * slope), 0.46f, 1.37f);
                        const float grain = (terrain_habitat::hash(i) & 255u) / 255.0f;
                        const float patch = terrain_habitat::noise(wx / 95, wz / 95, 11939u);
                        const Vector3 mask = cover(map, float(x) / (w - 1), float(y) / (h - 1));
                        const float woodland = terrain_habitat::weight(1, wx, wz);
                        const float grove = terrain_habitat_shared::habitat_grove(
                            wx, wz, heights[i], atanf(slope) * rad_to_deg, woodland
                        );
                        const float trees = mask.y * (woodland * map.surface.canopy.x + grove * map.surface.canopy.y);
                        const float rock = max(0.35f * smooth((mask.z - 0.6f) / 0.4f), smooth((slope - 0.28f) / 0.5f));
                        const float sand = 1.0f - smooth((heights[i] - 0.8f) / 3.5f);

                        color = Vector3::Lerp(Vector3(124, 113, 78), Vector3(105, 126, 72), mask.x);
                        color = color.Lerp(Vector3(39, 76, 48), trees);
                        color = color.Lerp(Vector3(167, 160, 134), rock);
                        color = color.Lerp(Vector3(232, 214, 168), sand * (1.0f - rock));
                        color *= light * (0.86f + 0.16f * patch + 0.12f * grain);
                    }
                    *pixel++ = static_cast<uint8_t>(min(color.x, 255.0f));
                    *pixel++ = static_cast<uint8_t>(min(color.y, 255.0f));
                    *pixel++ = static_cast<uint8_t>(min(color.z, 255.0f));
                    *pixel++ = 255;
                }
            }

            map.image = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D, w, h, 1, 1, RHI_Format::R8G8B8A8_Unorm,
                RHI_Texture_Srv | RHI_Texture_AsyncUpload, "map_terrain", move(slices)
            );
            map.image->ClearData();
        }
    }

    void Update()
    {
        if (task.valid() && task.wait_for(chrono::seconds(0)) != future_status::ready) return;
        const double now = Timer::GetTimeSec();
        if (!pending && now < next_check) return;
        next_check = now + 0.5;
        retired.reset();
        if (task.valid()) task.get();

        Terrain* terrain = nullptr;
        for (Entity* entity : World::GetTerrainCandidates())
        {
            if (!entity || !entity->GetActive()) continue;
            terrain = entity->GetComponent<Terrain>();
            if (terrain) break;
        }
        if (!terrain || !terrain->HasHeightfield() || !terrain->GetHeightMapGpu())
        {
            pending.reset();
            if (!terrain)
            {
                retired = move(texture);
                displayed = {};
            }
            return;
        }

        const auto& positions = terrain->GetPositions();
        const Vector3 origin  = terrain->GetEntity()->GetMatrix().GetTranslation();
        const Surface current = {
            terrain->GetObjectId(), terrain->GetSurfaceRevision(), terrain->GetSeaLevelLocal(), canopy_cover(*terrain),
            Vector2(origin.x + positions.front().x, origin.z + positions.front().z),
            Vector2(origin.x + positions.back().x, origin.z + positions.back().z)
        };
        if (pending && pending->image)
        {
            if (pending->surface == current && pending->image->GetResourceState() == ResourceState::PreparedForGpu)
            {
                // ImGui's previous draw list may still be in use by the render thread.
                retired   = move(texture);
                texture   = move(pending->image);
                displayed = current;
            }
            pending.reset();
        }
        if (texture && displayed == current)
        {
            pending.reset();
            return;
        }

        // A few rows per frame keep the snapshot bounded. If the terrain changes mid-copy,
        // restart rather than combining two revisions. Only the copy goes to the worker.
        const uint32_t w = terrain->GetDenseWidth();
        const uint32_t h = terrain->GetDenseHeight();
        if (!pending || pending->surface != current)
        {
            constexpr uint32_t limit = 3072;
            const uint32_t step = (max(w, h) + limit - 1) / limit;
            pending = make_shared<Snapshot>();
            pending->surface = current;
            pending->width   = max((w - 1) / step + 1, 2u);
            pending->height  = max((h - 1) / step + 1, 2u);
            pending->elevations.reserve(pending->width * pending->height);
        }
        Snapshot& map = *pending;
        const uint32_t row = static_cast<uint32_t>(map.elevations.size()) / map.width;
        const uint32_t end = min(row + 512 * 1024 / map.width, map.height);
        for (uint32_t y = row; y < end; ++y)
        {
            const uint32_t source = (y * (h - 1) / (map.height - 1)) * w;
            for (uint32_t x = 0; x < map.width; ++x)
            {
                const uint32_t column = w == map.width ? x : x * (w - 1) / (map.width - 1);
                map.elevations.push_back(positions[source + column].y - current.sea);
            }
        }
        if (end != map.height) return;

        if (RHI_Texture* mask = terrain->GetPropMask())
        {
            map.mask_width = mask->GetWidth();
            map.mask_height = mask->GetHeight();
            const auto& pixels = terrain->GetPropMaskPixels();
            if (map.mask_width >= 2 && map.mask_height >= 2 && pixels.size() == map.mask_width * map.mask_height * 4)
                map.mask = pixels;
        }
        task = ThreadPool::AddTask([snapshot = pending]() { build(*snapshot); });
    }

    void Clear()
    {
        if (task.valid()) task.wait();
        task = {};
        pending.reset();
        if (texture || retired) RenderThread::WaitForIdle();
        retired.reset();
        texture.reset();
        displayed  = {};
        next_check = 0.0;
    }

    RHI_Texture* GetTexture() { return texture.get(); }
    Vector2 GetMin() { return displayed.min_xz; }
    Vector2 GetMax() { return displayed.max_xz; }
}
