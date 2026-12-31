/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================================
#include "pch.h"
#include "terrain_deformation.h"
#include "../../commands/console/console_commands.h"
#include "../../core/thread_pool.h"
#include "../../rhi/vertex.h"
#include "../../car/car_tire_patches.h"
#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>
//============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        TConsoleVar<int32_t> cvar_deformation("terrain.deformation", 1, "tire ruts in soft terrain, 0 off, 1 on");
        TConsoleVar<float> cvar_softness("terrain.deformation_softness", 1.0f, "scales how deep tires sink, 1 is a soft loam");
        TConsoleVar<float> cvar_resistance("terrain.deformation_resistance", 1.0f, "scales the drag of pushing a fresh rut");
        TConsoleVar<int32_t> cvar_debug("terrain.deformation_debug", 0, "log rut stamping stats about once a second");

        atomic<uint32_t> stat_calls   = 0;
        atomic<uint32_t> stat_touched = 0;
        atomic<uint32_t> stat_rejected = 0;
        atomic<float> stat_depth      = 0.0f;
        atomic<float> stat_load       = 0.0f;

        // bekker pressure sinkage, p = (kc / b + kphi) * z^n, a soft loam between wong's sandy loam and his clay
        constexpr float soil_n           = 0.8f;
        constexpr float soil_kc          = 4000.0f;   // N / m^(n + 1)
        constexpr float soil_kphi        = 900000.0f; // N / m^(n + 2)
        constexpr float depth_max        = 0.25f;
        constexpr float load_min         = 150.0f;    // N, below this the tire is skimming

        constexpr int32_t res  = static_cast<int32_t>(TerrainDeformation::resolution);
        constexpr int32_t mask = res - 1;
        static_assert((TerrainDeformation::resolution & (TerrainDeformation::resolution - 1)) == 0, "the toroidal wrap masks, the resolution must be a power of two");

        struct Rect
        {
            int32_t x0 = 1;
            int32_t z0 = 1;
            int32_t x1 = 0;
            int32_t z1 = 0;

            bool IsEmpty() const { return x1 < x0 || z1 < z0; }

            int64_t Area() const
            {
                return IsEmpty() ? 0 : static_cast<int64_t>(x1 - x0 + 1) * static_cast<int64_t>(z1 - z0 + 1);
            }

            void Merge(int32_t a_x0, int32_t a_z0, int32_t a_x1, int32_t a_z1)
            {
                if (IsEmpty())
                {
                    x0 = a_x0; z0 = a_z0; x1 = a_x1; z1 = a_z1;
                    return;
                }
                x0 = min(x0, a_x0);
                z0 = min(z0, a_z0);
                x1 = max(x1, a_x1);
                z1 = max(z1, a_z1);
            }
        };

        struct State
        {
            mutex lock;
            vector<float> cells;
            // cell coordinates of the window's min corner
            int32_t origin_x  = 0;
            int32_t origin_z  = 0;
            bool origin_valid = false;
            Rect content;           // world cells that hold anything, inclusive
            vector<Rect> dirty;     // storage texels to upload, inclusive
            bool full_upload = true;
        };

        State& state()
        {
            static State instance;
            return instance;
        }

        atomic<bool> content_flag = false;

        // ruts that left the window, 4 m squares in hundredths of a millimetre, about 60 km of tracks
        constexpr int32_t chunk_size     = 64;
        constexpr size_t chunk_count_max = 16384; // 128 MB
        constexpr float chunk_unit       = 0.00001f;
        struct Chunk
        {
            array<int16_t, chunk_size * chunk_size> cells = {};
            uint64_t written = 0;
        };
        unordered_map<uint64_t, unique_ptr<Chunk>> archive; // under the state lock
        uint64_t archive_clock = 0;

        uint64_t chunk_key(int32_t x, int32_t z)
        {
            return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(z);
        }

        size_t cell_index(int32_t cx, int32_t cz)
        {
            return static_cast<size_t>(cz & mask) * res + static_cast<size_t>(cx & mask);
        }

        void ensure_cells(State& s)
        {
            if (s.cells.empty())
            {
                s.cells.assign(static_cast<size_t>(res) * res, 0.0f);
                s.full_upload = true;
            }
        }

        void reset_content(State& s)
        {
            s.content = Rect();
            content_flag.store(false, memory_order_relaxed);
        }

        void add_storage_dirty(State& s, int32_t sx0, int32_t sz0, int32_t sx1, int32_t sz1)
        {
            if (sx1 < sx0 || sz1 < sz0)
            {
                return;
            }
            if (sx0 == 0 && sx1 == mask && sz0 == 0 && sz1 == mask)
            {
                s.full_upload = true;
                s.dirty.clear();
                return;
            }

            Rect incoming{ sx0, sz0, sx1, sz1 };
            for (Rect& existing : s.dirty)
            {
                Rect merged = existing;
                merged.Merge(sx0, sz0, sx1, sz1);
                // merge only when it does not bloat across disjoint wrapped edges
                if (merged.Area() <= existing.Area() + incoming.Area() + 4096)
                {
                    existing = merged;
                    return;
                }
            }

            if (s.dirty.size() < 16)
            {
                s.dirty.push_back(incoming);
            }
            else
            {
                s.dirty.back().Merge(sx0, sz0, sx1, sz1);
            }
        }

        // a world cell rect lands in storage as up to four rects once the wrap splits it
        void mark_dirty(State& s, int32_t cx0, int32_t cz0, int32_t cx1, int32_t cz1)
        {
            if (cx1 < cx0 || cz1 < cz0 || s.full_upload)
            {
                return;
            }

            const bool full_x = (cx1 - cx0 + 1) >= res;
            const bool full_z = (cz1 - cz0 + 1) >= res;
            if (full_x && full_z)
            {
                s.full_upload = true;
                s.dirty.clear();
                return;
            }

            int32_t xs[2][2];
            int32_t x_count = 1;
            if (full_x)
            {
                xs[0][0] = 0;
                xs[0][1] = mask;
            }
            else
            {
                const int32_t sx0 = cx0 & mask;
                const int32_t sx1 = cx1 & mask;
                xs[0][0] = sx0;
                xs[0][1] = sx0 <= sx1 ? sx1 : mask;
                xs[1][0] = 0;
                xs[1][1] = sx1;
                x_count  = sx0 <= sx1 ? 1 : 2;
            }

            int32_t zs[2][2];
            int32_t z_count = 1;
            if (full_z)
            {
                zs[0][0] = 0;
                zs[0][1] = mask;
            }
            else
            {
                const int32_t sz0 = cz0 & mask;
                const int32_t sz1 = cz1 & mask;
                zs[0][0] = sz0;
                zs[0][1] = sz0 <= sz1 ? sz1 : mask;
                zs[1][0] = 0;
                zs[1][1] = sz1;
                z_count  = sz0 <= sz1 ? 1 : 2;
            }

            for (int32_t i = 0; i < x_count; i++)
            {
                for (int32_t j = 0; j < z_count; j++)
                {
                    add_storage_dirty(s, xs[i][0], zs[j][0], xs[i][1], zs[j][1]);
                }
            }
        }

        // row-major clear of a world cell rectangle in the toroidal storage buffer
        void clear_world_rect(State& s, int32_t cx0, int32_t cz0, int32_t cx1, int32_t cz1)
        {
            if (cx1 < cx0 || cz1 < cz0)
            {
                return;
            }

            const bool full_x = (cx1 - cx0 + 1) >= res;
            const bool full_z = (cz1 - cz0 + 1) >= res;
            if (full_x && full_z)
            {
                fill(s.cells.begin(), s.cells.end(), 0.0f);
                s.full_upload = true;
                s.dirty.clear();
                return;
            }

            int32_t xs[2][2];
            int32_t x_count = 1;
            if (full_x)
            {
                xs[0][0] = 0;
                xs[0][1] = mask;
            }
            else
            {
                const int32_t sx0 = cx0 & mask;
                const int32_t sx1 = cx1 & mask;
                xs[0][0] = sx0;
                xs[0][1] = sx0 <= sx1 ? sx1 : mask;
                xs[1][0] = 0;
                xs[1][1] = sx1;
                x_count  = sx0 <= sx1 ? 1 : 2;
            }

            int32_t zs[2][2];
            int32_t z_count = 1;
            if (full_z)
            {
                zs[0][0] = 0;
                zs[0][1] = mask;
            }
            else
            {
                const int32_t sz0 = cz0 & mask;
                const int32_t sz1 = cz1 & mask;
                zs[0][0] = sz0;
                zs[0][1] = sz0 <= sz1 ? sz1 : mask;
                zs[1][0] = 0;
                zs[1][1] = sz1;
                z_count  = sz0 <= sz1 ? 1 : 2;
            }

            for (int32_t j = 0; j < z_count; j++)
            {
                for (int32_t sz = zs[j][0]; sz <= zs[j][1]; sz++)
                {
                    float* row = s.cells.data() + static_cast<size_t>(sz) * res;
                    for (int32_t i = 0; i < x_count; i++)
                    {
                        fill(row + xs[i][0], row + xs[i][1] + 1, 0.0f);
                    }
                }
            }

            for (int32_t i = 0; i < x_count; i++)
            {
                for (int32_t j = 0; j < z_count; j++)
                {
                    add_storage_dirty(s, xs[i][0], zs[j][0], xs[i][1], zs[j][1]);
                }
            }
        }

        bool in_window(const State& s, int32_t cx, int32_t cz)
        {
            return cx >= s.origin_x && cx < s.origin_x + res && cz >= s.origin_z && cz < s.origin_z + res;
        }

        float cell_value(const State& s, int32_t cx, int32_t cz)
        {
            return in_window(s, cx, cz) ? s.cells[cell_index(cx, cz)] : 0.0f;
        }

        // copies a world cell rectangle of the window into the archive
        void archive_rect(const State& s, int32_t cx0, int32_t cz0, int32_t cx1, int32_t cz1)
        {
            if (cx1 < cx0 || cz1 < cz0)
            {
                return;
            }

            archive_clock++;
            for (int32_t z = cz0 >> 6; z <= cz1 >> 6; z++)
            {
                for (int32_t x = cx0 >> 6; x <= cx1 >> 6; x++)
                {
                    const auto found = archive.find(chunk_key(x, z));
                    Chunk* chunk     = found != archive.end() ? found->second.get() : nullptr;
                    for (int32_t cz = max(cz0, z * chunk_size); cz <= min(cz1, z * chunk_size + chunk_size - 1); cz++)
                    {
                        for (int32_t cx = max(cx0, x * chunk_size); cx <= min(cx1, x * chunk_size + chunk_size - 1); cx++)
                        {
                            const int16_t value = static_cast<int16_t>(clamp(lroundf(s.cells[cell_index(cx, cz)] / chunk_unit), -32767l, 32767l));
                            if (!chunk)
                            {
                                if (value == 0)
                                {
                                    continue;
                                }
                                chunk = archive.emplace(chunk_key(x, z), make_unique<Chunk>()).first->second.get();
                            }
                            chunk->cells[(cz & (chunk_size - 1)) * chunk_size + (cx & (chunk_size - 1))] = value;
                            chunk->written = archive_clock;
                        }
                    }
                }
            }

            // the oldest eighth makes room once the memory is full
            if (archive.size() > chunk_count_max)
            {
                vector<uint64_t> ages;
                ages.reserve(archive.size());
                for (const auto& [key, chunk] : archive)
                {
                    ages.push_back(chunk->written);
                }
                const auto limit = ages.begin() + (archive.size() - chunk_count_max + chunk_count_max / 8);
                nth_element(ages.begin(), limit, ages.end());
                erase_if(archive, [oldest = *limit](const auto& entry) { return entry.second->written < oldest; });
            }
        }

        // brings back the archived cells the window now covers and did not cover before
        void restore_window(State& s, int32_t old_x, int32_t old_z)
        {
            if (archive.empty())
            {
                return;
            }

            const int32_t end_x = s.origin_x + res - 1;
            const int32_t end_z = s.origin_z + res - 1;
            for (int32_t z = s.origin_z >> 6; z <= end_z >> 6; z++)
            {
                for (int32_t x = s.origin_x >> 6; x <= end_x >> 6; x++)
                {
                    const auto found = archive.find(chunk_key(x, z));
                    if (found == archive.end())
                    {
                        continue;
                    }

                    const Chunk& chunk = *found->second;
                    Rect restored;
                    for (int32_t cz = max(s.origin_z, z * chunk_size); cz <= min(end_z, z * chunk_size + chunk_size - 1); cz++)
                    {
                        for (int32_t cx = max(s.origin_x, x * chunk_size); cx <= min(end_x, x * chunk_size + chunk_size - 1); cx++)
                        {
                            const int16_t value = chunk.cells[(cz & (chunk_size - 1)) * chunk_size + (cx & (chunk_size - 1))];
                            const bool was_here = cx >= old_x && cx < old_x + res && cz >= old_z && cz < old_z + res;
                            if (value == 0 || was_here)
                            {
                                continue;
                            }
                            s.cells[cell_index(cx, cz)] = value * chunk_unit;
                            restored.Merge(cx, cz, cx, cz);
                        }
                    }
                    if (!restored.IsEmpty())
                    {
                        mark_dirty(s, restored.x0, restored.z0, restored.x1, restored.z1);
                        s.content.Merge(restored.x0, restored.z0, restored.x1, restored.z1);
                        content_flag.store(true, memory_order_relaxed);
                    }
                }
            }
        }

        // cell centres sit at (c + 0.5) * cell_size, the gpu texel centres sit at the same places
        float sample_locked(const State& s, float world_x, float world_z)
        {
            const float gx  = world_x / TerrainDeformation::cell_size - 0.5f;
            const float gz  = world_z / TerrainDeformation::cell_size - 0.5f;
            const float fx0 = floorf(gx);
            const float fz0 = floorf(gz);
            const int32_t x0 = static_cast<int32_t>(fx0);
            const int32_t z0 = static_cast<int32_t>(fz0);
            const float tx   = gx - fx0;
            const float tz   = gz - fz0;
            const float a    = cell_value(s, x0, z0)         * (1.0f - tx) + cell_value(s, x0 + 1, z0)     * tx;
            const float b    = cell_value(s, x0, z0 + 1)     * (1.0f - tx) + cell_value(s, x0 + 1, z0 + 1) * tx;
            return a * (1.0f - tz) + b * tz;
        }

        float smoothstep(float edge0, float edge1, float x)
        {
            const float t = clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        float lerp_f(float a, float b, float t)
        {
            return a + (b - a) * t;
        }

        // the moduli span orders of magnitude, they blend in log space
        float lerp_log(float a, float b, float t)
        {
            return a * powf(b / a, t);
        }

        struct Soil
        {
            float n    = soil_n;
            float kc   = soil_kc;
            float kphi = soil_kphi;
            float sand = 0.0f; // 0 loam, 1 sand
            float wet  = 0.0f; // of the sand, 0 dry, 1 saturated and packed by the swash
        };

        // wong's dry sand from the land locomotion lab, loose grains with no cohesion, and a saturated sand
        // the swash packs, it takes a shallow print and its capillary bridges hold a steep wall
        constexpr float sand_dry_n    = 1.1f;
        constexpr float sand_dry_kc   = 990.0f;
        constexpr float sand_dry_kphi = 1528000.0f;
        constexpr float sand_wet_n    = 0.85f;
        constexpr float sand_wet_kc   = 1000.0f;
        constexpr float sand_wet_kphi = 3000000.0f;
        constexpr float repose_dry    = 0.675f; // tan 34 degrees
        constexpr float repose_wet    = 1.6f;   // tan 58 degrees
        constexpr float wash_rate     = 0.35f;  // 1/s under a running swash sheet, a print lasts five or six waves
        constexpr float firm_give     = 0.5f;   // loam and meadow keep half the rut sand takes

        TerrainDeformationSand sand_band;
        mutex sand_lock;

        TerrainDeformationSand get_sand_band()
        {
            lock_guard<mutex> guard(sand_lock);
            return sand_band;
        }

        Soil soil_at(const TerrainDeformationSand& band, const Vector3& position, float normal_y)
        {
            Soil soil;
            if (!band.valid)
            {
                return soil;
            }

            const float altitude = position.y - band.sea_level;
            const float slope    = acosf(clamp(normal_y, -1.0f, 1.0f)) * rad_to_deg;
            float sand = smoothstep(band.height_min - 0.5f, band.height_min + 0.5f, altitude);
            sand      *= 1.0f - smoothstep(band.height_max - 0.75f, band.height_max + 0.75f, altitude);
            sand      *= 1.0f - smoothstep(band.slope_max - 4.0f, band.slope_max + 2.0f, slope);
            if (band.slope_min > 0.0f)
            {
                sand *= smoothstep(band.slope_min - 2.0f, band.slope_min + 2.0f, slope);
            }
            if (sand <= 0.0f)
            {
                return soil;
            }

            // the swash keeps the low beach saturated, the berm above it dries loose
            const float wet = 1.0f - smoothstep(0.3f, 1.2f, altitude);
            soil.sand = sand;
            soil.wet  = wet;
            soil.n    = lerp_f(soil_n, lerp_f(sand_dry_n, sand_wet_n, wet), sand);
            soil.kc   = lerp_log(soil_kc, lerp_log(sand_dry_kc, sand_wet_kc, wet), sand);
            soil.kphi = lerp_log(soil_kphi, lerp_log(sand_dry_kphi, sand_wet_kphi, wet), sand);
            return soil;
        }

        // grains roll down any wall steeper than the angle of repose, half the excess moves per pass so the
        // relaxation conserves volume and stays stable
        void slump(State& s, int32_t cx0, int32_t cz0, int32_t cx1, int32_t cz1, float drop_max, float amount)
        {
            cx0 = max(cx0, s.origin_x);
            cz0 = max(cz0, s.origin_z);
            cx1 = min(cx1, s.origin_x + res - 1);
            cz1 = min(cz1, s.origin_z + res - 1);
            for (uint32_t iteration = 0; iteration < 4; iteration++)
            {
                for (int32_t cz = cz0; cz <= cz1; cz++)
                {
                    for (int32_t cx = cx0; cx <= cx1; cx++)
                    {
                        float& h = s.cells[cell_index(cx, cz)];
                        const int32_t neighbours[2][2] = { { cx + 1, cz }, { cx, cz + 1 } };
                        for (const auto& neighbour : neighbours)
                        {
                            if (neighbour[0] > cx1 || neighbour[1] > cz1)
                            {
                                continue;
                            }
                            float& other = s.cells[cell_index(neighbour[0], neighbour[1])];
                            const float drop   = h - other;
                            const float excess = fabsf(drop) - drop_max;
                            if (excess > 0.0f)
                            {
                                const float move = copysignf(excess * 0.25f * amount, drop);
                                h     -= move;
                                other += move;
                            }
                        }
                    }
                }
            }
        }

        struct Walker
        {
            Vector3 last;
            float travelled = 0.0f;
            float side      = 1.0f;
        };
        unordered_map<uint64_t, Walker> walkers;
        mutex walkers_lock;

        float wash_elapsed = 0.0f;

        int32_t floor_div(int32_t value, int32_t divisor)
        {
            return static_cast<int32_t>(floorf(static_cast<float>(value) / static_cast<float>(divisor)));
        }
    }

    bool TerrainDeformation::IsEnabled()
    {
        return cvar_deformation.GetValue() != 0;
    }

    void TerrainDeformation::Clear()
    {
        State& s = state();
        lock_guard<mutex> guard(s.lock);
        if (!s.cells.empty() && !s.content.IsEmpty())
        {
            clear_world_rect(s, s.content.x0, s.content.z0, s.content.x1, s.content.z1);
        }
        reset_content(s);
        archive.clear();
    }

    void TerrainDeformation::SetFocus(const Vector3& position)
    {
        if (!isfinite(position.x) || !isfinite(position.z))
        {
            return;
        }

        State& s = state();
        lock_guard<mutex> guard(s.lock);
        ensure_cells(s);

        const int32_t want_x = static_cast<int32_t>(floorf(position.x / cell_size)) - res / 2;
        const int32_t want_z = static_cast<int32_t>(floorf(position.z / cell_size)) - res / 2;
        if (!s.origin_valid)
        {
            s.origin_x     = want_x;
            s.origin_z     = want_z;
            s.origin_valid = true;
            return;
        }

        // the window only moves in eighths, a car crawling along does not rewrite strips every frame
        const int32_t dx = want_x - s.origin_x;
        const int32_t dz = want_z - s.origin_z;
        if (abs(dx) < res / 8 && abs(dz) < res / 8)
        {
            return;
        }

        // When no ruts exist in the window, every cell is already zero on CPU and GPU; just shift the origin.
        if (s.content.IsEmpty())
        {
            s.origin_x = want_x;
            s.origin_z = want_z;
            restore_window(s, want_x - dx, want_z - dz);
            return;
        }

        // everything that leaves is remembered before any of it is cleared, the two strips share a corner
        const Rect held = s.content;
        if (abs(dx) >= res || abs(dz) >= res)
        {
            archive_rect(s, held.x0, held.z0, held.x1, held.z1);
        }
        else
        {
            if (dx != 0)
            {
                archive_rect(s, max(dx > 0 ? s.origin_x : want_x + res, held.x0), held.z0, min(dx > 0 ? want_x - 1 : s.origin_x + res - 1, held.x1), held.z1);
            }
            if (dz != 0)
            {
                archive_rect(s, held.x0, max(dz > 0 ? s.origin_z : want_z + res, held.z0), held.x1, min(dz > 0 ? want_z - 1 : s.origin_z + res - 1, held.z1));
            }
        }

        if (abs(dx) >= res || abs(dz) >= res)
        {
            clear_world_rect(s, s.content.x0, s.content.z0, s.content.x1, s.content.z1);
            reset_content(s);
        }
        else
        {
            // Only cells inside s.content can be non-zero in the leaving strips that get reused by entering coordinates.
            if (dx != 0)
            {
                const int32_t leave_x0 = dx > 0 ? s.origin_x : want_x + res;
                const int32_t leave_x1 = dx > 0 ? want_x - 1 : s.origin_x + res - 1;
                const int32_t clear_x0 = max(leave_x0, s.content.x0);
                const int32_t clear_x1 = min(leave_x1, s.content.x1);
                if (clear_x0 <= clear_x1)
                {
                    clear_world_rect(s, clear_x0, s.content.z0, clear_x1, s.content.z1);
                }
            }

            if (dz != 0)
            {
                const int32_t leave_z0 = dz > 0 ? s.origin_z : want_z + res;
                const int32_t leave_z1 = dz > 0 ? want_z - 1 : s.origin_z + res - 1;
                const int32_t clear_z0 = max(leave_z0, s.content.z0);
                const int32_t clear_z1 = min(leave_z1, s.content.z1);
                if (clear_z0 <= clear_z1)
                {
                    clear_world_rect(s, s.content.x0, clear_z0, s.content.x1, clear_z1);
                }
            }
        }

        s.origin_x = want_x;
        s.origin_z = want_z;

        // whatever stayed is still where it was, the bounds only shrink to the new window
        if (!s.content.IsEmpty())
        {
            s.content.x0 = max(s.content.x0, s.origin_x);
            s.content.z0 = max(s.content.z0, s.origin_z);
            s.content.x1 = min(s.content.x1, s.origin_x + res - 1);
            s.content.z1 = min(s.content.z1, s.origin_z + res - 1);
            if (s.content.IsEmpty())
            {
                reset_content(s);
            }
        }
        restore_window(s, want_x - dx, want_z - dz);
    }

    bool TerrainDeformation::SampleSoil(const Vector3& normal, const Vector3* points, int count, car::soil_sample* samples)
    {
        if (!IsEnabled() || !points || !samples || count <= 0)
        {
            return false;
        }

        // rock and scree do not give, the soil softens in over the gentle slopes
        const float softness = max(cvar_softness.GetValue(), 0.0f) * smoothstep(0.707f, 0.906f, normal.y);
        if (softness < 0.02f)
        {
            return false;
        }

        // the force law is linear in depth, it matches bekker's plate at 10 cm
        constexpr float plate_width = 0.25f;
        constexpr float plate_depth = 0.1f;
        const Soil soil    = soil_at(get_sand_band(), points[count / 2], normal.y);
        const float give   = softness * lerp_f(firm_give, 1.0f, soil.sand);
        const float stress = (soil.kc / plate_width + soil.kphi) * powf(plate_depth, soil.n - 1.0f) / give;
        const float drag   = max(cvar_resistance.GetValue(), 0.0f);
        for (int i = 0; i < count; i++)
        {
            samples[i].depth  = 0.0f;
            samples[i].stress = stress;
            samples[i].drag   = drag;
        }

        if (content_flag.load(memory_order_relaxed))
        {
            State& s = state();
            lock_guard<mutex> guard(s.lock);
            if (!s.cells.empty() && s.origin_valid)
            {
                for (int i = 0; i < count; i++)
                {
                    samples[i].depth = -sample_locked(s, points[i].x, points[i].z);
                }
            }
        }
        return true;
    }

    void TerrainDeformation::Stamp(const TerrainDeformationStamp& stamp)
    {
        stat_calls.fetch_add(1, memory_order_relaxed);
        stat_load.store(stamp.load, memory_order_relaxed);
        if (!IsEnabled() || !stamp.patches || stamp.row_count <= 0 || !(stamp.load > load_min) || !(stamp.dt > 0.0f))
        {
            stat_rejected.fetch_add(1, memory_order_relaxed);
            return;
        }

        const float width  = clamp(stamp.width, 0.08f, 0.6f);
        const Soil soil    = soil_at(get_sand_band(), stamp.position, stamp.normal.y);
        const float give   = lerp_f(firm_give, 1.0f, soil.sand);

        float depth = 0.0f, reach_forward = 0.0f;
        for (int r = 0; r < stamp.row_count; r++)
        {
            for (float pressed : stamp.patches[r].pressed)
            {
                depth = max(depth, pressed);
            }
            const float strip_end = stamp.patches[r].strip_start + stamp.patches[r].strip_spacing * (car::tire_strip_nodes - 1);
            reach_forward = max(reach_forward, max(fabsf(stamp.patches[r].strip_start), fabsf(strip_end)));
        }

        Vector3 delta(stamp.position.x - stamp.position_previous.x, 0.0f, stamp.position.z - stamp.position_previous.z);
        const float travel = delta.Length();
        if (!isfinite(travel) || travel > 5.0f)
        {
            delta = Vector3::Zero;
        }
        Vector3 forward(stamp.forward.x, 0.0f, stamp.forward.z);
        if (forward.LengthSquared() < 1e-4f)
        {
            forward = travel > 1e-3f && travel <= 5.0f ? delta / travel : Vector3::Forward;
        }
        forward.Normalize();
        const Vector3 right(forward.z, 0.0f, -forward.x);

        // wheelspin digs below the static sinkage, the tread throws soil out at its slip speed, a slip ratio
        // would read a creeping tire as spinning
        const float rolled     = delta.Dot(forward);
        const float slip_speed = fabsf(stamp.tread_speed) - fabsf(rolled) / stamp.dt;
        // dry sand has no cohesion to resist the tread, a spinning tire buries itself in it
        const float loose      = lerp_f(1.0f, 2.5f, soil.sand * (1.0f - soil.wet));
        const float dig        = slip_speed > 1.0f ? min(slip_speed - 1.0f, 10.0f) * 0.004f * loose * give * stamp.dt : 0.0f;
        if (!isfinite(depth) || (depth < 0.0005f && dig <= 0.0f))
        {
            return;
        }

        const Vector3& center = stamp.position;
        // half a cell more, so the outer rows read the floor of their own rut and not its wall
        const float half_wid  = width * 0.5f + cell_size * 0.5f + fabsf(delta.Dot(right)) * 0.5f;
        const float berm_wid  = width * 0.8f;
        const float reach     = half_wid + berm_wid;
        const float half_len  = max(reach_forward, 0.06f + fabsf(rolled));
        const float half_dig  = 0.06f + fabsf(rolled) * 0.5f;

        State& s = state();
        lock_guard<mutex> guard(s.lock);
        if (!s.origin_valid)
        {
            return;
        }
        ensure_cells(s);

        const float extent_x = fabsf(forward.x) * half_len + fabsf(right.x) * reach;
        const float extent_z = fabsf(forward.z) * half_len + fabsf(right.z) * reach;
        const int32_t cx0 = max(static_cast<int32_t>(floorf((center.x - extent_x) / cell_size)), s.origin_x);
        const int32_t cz0 = max(static_cast<int32_t>(floorf((center.z - extent_z) / cell_size)), s.origin_z);
        const int32_t cx1 = min(static_cast<int32_t>(floorf((center.x + extent_x) / cell_size)), s.origin_x + res - 1);
        const int32_t cz1 = min(static_cast<int32_t>(floorf((center.z + extent_z) / cell_size)), s.origin_z + res - 1);
        if (cx1 < cx0 || cz1 < cz0)
        {
            return;
        }

        bool touched = false;
        for (int32_t cz = cz0; cz <= cz1; cz++)
        {
            for (int32_t cx = cx0; cx <= cx1; cx++)
            {
                const float wx     = (static_cast<float>(cx) + 0.5f) * cell_size - center.x;
                const float wz     = (static_cast<float>(cz) + 0.5f) * cell_size - center.z;
                const float u      = wx * forward.x + wz * forward.z;
                const float across = wx * right.x + wz * right.z;
                const float v      = fabsf(across);
                if (fabsf(u) > half_len || v > reach)
                {
                    continue;
                }

                // each cell takes the depth of the patch that stood on it, the soil ahead of the tire stays fresh
                const float pressed = min(car::tire_pressed_depth(stamp.patches, stamp.row_count, width, u, across), depth_max);
                float& h = s.cells[cell_index(cx, cz)];
                if (v <= half_wid)
                {
                    float target = -pressed;
                    if (dig > 0.0f && fabsf(u - rolled * 0.5f) <= half_dig)
                    {
                        target = min(target, h - dig);
                    }
                    target = max(target, -depth_max);
                    if (target < h && target < 0.0f)
                    {
                        h = target;
                        touched = true;
                    }
                }
                else if (h > -0.005f)
                {
                    // the displaced soil heaps up beside the tread
                    const float t    = (v - half_wid) / berm_wid;
                    const float berm = pressed * 0.45f * 4.0f * t * (1.0f - t);
                    if (berm > h)
                    {
                        h = berm;
                        touched = true;
                    }
                }
            }
        }

        stat_depth.store(depth, memory_order_relaxed);
        if (touched)
        {
            stat_touched.fetch_add(1, memory_order_relaxed);
            int32_t x0 = cx0, z0 = cz0, x1 = cx1, z1 = cz1;
            if (soil.sand > 0.2f)
            {
                x0 -= 3; z0 -= 3; x1 += 3; z1 += 3;
                slump(s, x0, z0, x1, z1, lerp_f(repose_dry, repose_wet, soil.wet) * cell_size, soil.sand);
            }
            mark_dirty(s, x0, z0, x1, z1);
            s.content.Merge(x0, z0, x1, z1);
            content_flag.store(true, memory_order_relaxed);
        }
    }

    void TerrainDeformation::SetSand(const TerrainDeformationSand& sand)
    {
        lock_guard<mutex> guard(sand_lock);
        sand_band = sand;
    }

    float TerrainDeformation::StampFoot(const TerrainDeformationFoot& foot)
    {
        if (!IsEnabled() || !(foot.load > load_min))
        {
            return 0.0f;
        }

        // firm ground keeps no print worth seeing, sand does
        const Soil soil  = soil_at(get_sand_band(), foot.position, 1.0f);
        const float give = smoothstep(0.2f, 0.6f, soil.sand) * max(cvar_softness.GetValue(), 0.0f);
        if (give <= 0.0f)
        {
            return 0.0f;
        }

        // a sole presses like a 0.1 m wide plate of about 0.02 m^2, z = (p / (kc / b + kphi))^(1 / n)
        constexpr float sole_area  = 0.02f;
        constexpr float sole_width = 0.1f;
        float depth = powf((foot.load / sole_area) / (soil.kc / sole_width + soil.kphi), 1.0f / soil.n) * give;
        depth       = min(depth, 0.12f);
        if (!isfinite(depth) || depth < 0.002f)
        {
            return 0.0f;
        }

        Vector3 forward(foot.forward.x, 0.0f, foot.forward.z);
        if (forward.LengthSquared() < 1e-4f)
        {
            return 0.0f;
        }
        forward.Normalize();
        const Vector3 right(forward.z, 0.0f, -forward.x);

        // heel and ball as two ellipses, a walk lands on the heel, a run pushes off the ball, the ball sits
        // a little toward the inside of the foot
        struct Pad
        {
            float u, v, a, b, weight;
        };
        const Pad pads[2] =
        {
            { -0.08f, 0.0f,                0.05f,  0.042f, lerp_f(1.0f, 0.6f, foot.push) },
            {  0.045f, -0.012f * foot.side, 0.09f, 0.05f,  lerp_f(0.8f, 1.0f, foot.push) }
        };
        const float rim_width = 0.07f;
        const float rim_high  = depth * lerp_f(0.25f, 0.45f, (1.0f - soil.wet) * (0.5f + 0.5f * foot.push));
        const float reach     = 0.15f + rim_width;

        State& s = state();
        lock_guard<mutex> guard(s.lock);
        if (!s.origin_valid)
        {
            return 0.0f;
        }
        ensure_cells(s);

        const int32_t cx0 = max(static_cast<int32_t>(floorf((foot.position.x - reach) / cell_size)), s.origin_x);
        const int32_t cz0 = max(static_cast<int32_t>(floorf((foot.position.z - reach) / cell_size)), s.origin_z);
        const int32_t cx1 = min(static_cast<int32_t>(floorf((foot.position.x + reach) / cell_size)), s.origin_x + res - 1);
        const int32_t cz1 = min(static_cast<int32_t>(floorf((foot.position.z + reach) / cell_size)), s.origin_z + res - 1);
        if (cx1 < cx0 || cz1 < cz0)
        {
            return 0.0f;
        }

        bool touched = false;
        for (int32_t cz = cz0; cz <= cz1; cz++)
        {
            for (int32_t cx = cx0; cx <= cx1; cx++)
            {
                const float wx = (static_cast<float>(cx) + 0.5f) * cell_size - foot.position.x;
                const float wz = (static_cast<float>(cz) + 0.5f) * cell_size - foot.position.z;
                const float u  = wx * forward.x + wz * forward.z;
                const float v  = wx * right.x + wz * right.z;

                float press   = 0.0f;
                float outside = rim_width;
                for (const Pad& pad : pads)
                {
                    const float du = (u - pad.u) / pad.a;
                    const float dv = (v - pad.v) / pad.b;
                    const float r  = sqrtf(du * du + dv * dv);
                    if (r < 1.0f)
                    {
                        const float r2 = r * r;
                        press = max(press, (1.0f - r2 * r2) * pad.weight);
                    }
                    else
                    {
                        outside = min(outside, (r - 1.0f) * min(pad.a, pad.b));
                    }
                }

                float& h = s.cells[cell_index(cx, cz)];
                if (press > 0.0f)
                {
                    const float target = max(-depth * press, -depth_max);
                    if (target < h)
                    {
                        h = target;
                        touched = true;
                    }
                }
                else if (outside < rim_width && h > -0.005f)
                {
                    const float t    = outside / rim_width;
                    const float berm = rim_high * 4.0f * t * (1.0f - t);
                    if (berm > h)
                    {
                        h = berm;
                        touched = true;
                    }
                }
            }
        }

        if (touched)
        {
            const int32_t x0 = cx0 - 2, z0 = cz0 - 2, x1 = cx1 + 2, z1 = cz1 + 2;
            slump(s, x0, z0, x1, z1, lerp_f(repose_dry, repose_wet, soil.wet) * cell_size, soil.sand);
            mark_dirty(s, x0, z0, x1, z1);
            s.content.Merge(x0, z0, x1, z1);
            content_flag.store(true, memory_order_relaxed);
        }

        return depth;
    }

    bool TerrainDeformation::Walk(uint64_t id, const Vector3& feet, const Vector3& velocity, bool grounded, float mass, TerrainDeformationFoot* stepped)
    {
        TerrainDeformationFoot foot;
        {
            lock_guard<mutex> guard(walkers_lock);
            if (!grounded || !feet.IsFinite())
            {
                walkers.erase(id);
                return false;
            }

            auto [entry, inserted] = walkers.try_emplace(id);
            Walker& walker = entry->second;
            const float dx = feet.x - walker.last.x;
            const float dz = feet.z - walker.last.z;
            walker.last    = feet;
            if (inserted)
            {
                // start mid-stride so the first footstep lands promptly as the walker moves off
                walker.travelled = 0.35f;
                return false;
            }

            const float step = sqrtf(dx * dx + dz * dz);
            if (!isfinite(step) || step > 3.0f)
            {
                walker.travelled = 0.0f;
                return false;
            }

            // one step is about 0.7 m at a 1.4 m/s walk and 1.2 m running at 4 m/s
            const float speed  = sqrtf(velocity.x * velocity.x + velocity.z * velocity.z);
            const float stride = clamp(0.45f + 0.18f * speed, 0.6f, 1.4f);
            walker.travelled  += step;
            if (walker.travelled < stride || speed < 0.3f)
            {
                return false;
            }
            walker.travelled = min(walker.travelled - stride, stride);

            const Vector3 forward(velocity.x / speed, 0.0f, velocity.z / speed);
            const Vector3 right(forward.z, 0.0f, -forward.x);
            foot.position = feet + right * (0.125f * walker.side);
            foot.forward  = forward;
            foot.side     = walker.side;
            foot.push     = smoothstep(2.0f, 5.0f, speed);
            // the ground pushes back about 1.2 body weights at the peak of a walking step and 2.5 running
            foot.load     = mass * 9.81f * lerp_f(1.2f, 2.5f, foot.push);
            walker.side   = -walker.side;
        }
        if (stepped)
        {
            *stepped = foot;
        }
        StampFoot(foot);
        return true;
    }

    void TerrainDeformation::Wash(float dt, float (*swash_depth)(float world_x, float world_z))
    {
        wash_elapsed += dt;
        if (wash_elapsed < 0.125f || !swash_depth || !content_flag.load(memory_order_relaxed) || !IsEnabled())
        {
            return;
        }
        const float elapsed = min(wash_elapsed, 0.5f);
        wash_elapsed = 0.0f;

        // one metre blocks, only the ones holding a rut or a print ask the ocean
        constexpr int32_t block = 16;
        static vector<int32_t> blocks;
        static vector<float> sheets;
        blocks.clear();

        State& s = state();
        {
            lock_guard<mutex> guard(s.lock);
            if (s.cells.empty() || s.content.IsEmpty())
            {
                return;
            }
            const Rect c = s.content;
            for (int32_t bz = floor_div(c.z0, block); bz <= floor_div(c.z1, block); bz++)
            {
                for (int32_t bx = floor_div(c.x0, block); bx <= floor_div(c.x1, block); bx++)
                {
                    bool occupied = false;
                    for (int32_t cz = max(bz * block, c.z0); cz <= min(bz * block + block - 1, c.z1) && !occupied; cz++)
                    {
                        for (int32_t cx = max(bx * block, c.x0); cx <= min(bx * block + block - 1, c.x1); cx++)
                        {
                            if (fabsf(s.cells[cell_index(cx, cz)]) > 1e-4f)
                            {
                                occupied = true;
                                break;
                            }
                        }
                    }
                    if (occupied)
                    {
                        blocks.push_back(bx);
                        blocks.push_back(bz);
                    }
                }
            }
        }

        // the ocean query samples the terrain, it runs outside the lock the physics thread stamps through
        sheets.resize(blocks.size() / 2);
        bool any = false;
        for (size_t i = 0; i < sheets.size(); i++)
        {
            const float x = (static_cast<float>(blocks[i * 2 + 0] * block) + block * 0.5f) * cell_size;
            const float z = (static_cast<float>(blocks[i * 2 + 1] * block) + block * 0.5f) * cell_size;
            sheets[i] = swash_depth(x, z);
            any |= sheets[i] > 0.002f;
        }
        if (!any)
        {
            return;
        }

        lock_guard<mutex> guard(s.lock);
        for (size_t i = 0; i < sheets.size(); i++)
        {
            const float keep = expf(-elapsed * wash_rate * smoothstep(0.002f, 0.02f, sheets[i]));
            if (keep >= 0.999f)
            {
                continue;
            }
            const int32_t x0 = blocks[i * 2 + 0] * block;
            const int32_t z0 = blocks[i * 2 + 1] * block;
            const int32_t x1 = x0 + block - 1;
            const int32_t z1 = z0 + block - 1;
            for (int32_t cz = z0; cz <= z1; cz++)
            {
                for (int32_t cx = x0; cx <= x1; cx++)
                {
                    if (in_window(s, cx, cz))
                    {
                        s.cells[cell_index(cx, cz)] *= keep;
                    }
                }
            }
            mark_dirty(s, x0, z0, x1, z1);
        }
    }

    float TerrainDeformation::SampleOffset(float world_x, float world_z)
    {
        if (!content_flag.load(memory_order_relaxed) || !IsEnabled())
        {
            return 0.0f;
        }

        State& s = state();
        lock_guard<mutex> guard(s.lock);
        if (s.cells.empty() || !s.origin_valid)
        {
            return 0.0f;
        }
        return sample_locked(s, world_x, world_z);
    }

    bool TerrainDeformation::CollectUploads(vector<TerrainDeformationUpload>& uploads)
    {
        uploads.clear();

        State& s = state();
        lock_guard<mutex> guard(s.lock);
        ensure_cells(s);

        vector<Rect> rects;
        if (s.full_upload)
        {
            rects.push_back({ 0, 0, mask, mask });
        }
        else
        {
            rects.swap(s.dirty);
        }
        s.dirty.clear();
        s.full_upload = false;

        if (rects.empty())
        {
            return false;
        }

        uploads.reserve(rects.size());
        for (const Rect& rect : rects)
        {
            if (rect.IsEmpty())
            {
                continue;
            }

            TerrainDeformationUpload& upload = uploads.emplace_back();
            upload.x      = static_cast<uint32_t>(rect.x0);
            upload.y      = static_cast<uint32_t>(rect.z0);
            upload.width  = static_cast<uint32_t>(rect.x1 - rect.x0 + 1);
            upload.height = static_cast<uint32_t>(rect.z1 - rect.z0 + 1);
            const size_t texel_count = static_cast<size_t>(upload.width) * upload.height;
            upload.texels.resize(texel_count);

            auto convert_rows = [&](uint32_t z_begin, uint32_t z_end)
            {
                for (uint32_t z = z_begin; z < z_end; z++)
                {
                    const float* source = s.cells.data() + static_cast<size_t>(upload.y + z) * res + upload.x;
                    uint16_t* target    = upload.texels.data() + static_cast<size_t>(z) * upload.width;
                    for (uint32_t x = 0; x < upload.width; x++)
                    {
                        target[x] = vertex_pack::float_to_half(source[x]);
                    }
                }
            };

            if (upload.height >= 64 && texel_count >= 65536)
            {
                ThreadPool::ParallelLoop(convert_rows, upload.height);
            }
            else
            {
                convert_rows(0, upload.height);
            }
        }

        return !uploads.empty();
    }

    Vector4 TerrainDeformation::GetMapping()
    {
        State& s = state();
        lock_guard<mutex> guard(s.lock);
        const bool active = IsEnabled() && s.origin_valid && !s.content.IsEmpty();
        return Vector4(
            static_cast<float>(s.origin_x) * cell_size,
            static_cast<float>(s.origin_z) * cell_size,
            1.0f / window_size,
            active ? 1.0f : 0.0f
        );
    }

    Vector4 TerrainDeformation::GetBounds()
    {
        State& s = state();
        lock_guard<mutex> guard(s.lock);
        if (s.content.IsEmpty())
        {
            return Vector4::Zero;
        }
        // one cell of margin, a bilinear tap half a cell outside still reads the edge
        return Vector4(
            static_cast<float>(s.content.x0 - 1) * cell_size,
            static_cast<float>(s.content.z0 - 1) * cell_size,
            static_cast<float>(s.content.x1 + 2) * cell_size,
            static_cast<float>(s.content.z1 + 2) * cell_size
        );
    }

    bool TerrainDeformation::HasContent()
    {
        return content_flag.load(memory_order_relaxed) && IsEnabled();
    }

    void TerrainDeformation::LogStats(bool gpu_ready)
    {
        static uint32_t frame = 0;
        if (cvar_debug.GetValue() == 0 || (++frame % 60) != 0)
        {
            return;
        }

        State& s = state();
        float deepest = 0.0f;
        Rect content;
        int32_t origin_x = 0;
        int32_t origin_z = 0;
        {
            lock_guard<mutex> guard(s.lock);
            content  = s.content;
            origin_x = s.origin_x;
            origin_z = s.origin_z;
            for (float h : s.cells)
            {
                deepest = min(deepest, h);
            }
        }

        SP_LOG_INFO("terrain deformation: calls %u, rejected %u, touched %u, last load %.0f N, last depth %.3f m, deepest %.3f m, origin (%.1f, %.1f), content x %d..%d z %d..%d, gpu %d",
            stat_calls.exchange(0), stat_rejected.exchange(0), stat_touched.exchange(0), stat_load.load(), stat_depth.load(), deepest,
            origin_x * cell_size, origin_z * cell_size, content.x0, content.x1, content.z0, content.z1, gpu_ready ? 1 : 0);
    }
}
