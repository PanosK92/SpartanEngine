/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "terrain_system.h"
#include "../world.h"
#include "../entity.h"
#include "../components/terrain.h"
#include "../components/spline.h"
#include "../../core/progress_tracker.h"
#include "terrain_placement.h"
#include "../../rhi/texture.h"
#include "../../core/thread_pool.h"
SP_WARNINGS_OFF
#define FREEIMAGE_LIB
#include <FreeImage/FreeImage.h>
SP_WARNINGS_ON
#include <random>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <queue>
#include <fstream>
#include <iterator>
//=======================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        // erosion runs in cell units, one unit of height equals one cell of horizontal spacing,
        // which keeps every constant below independent of terrain density and scale
        struct erosion_settings
        {
            // hydraulic, droplet model after musgrave 1989, mei 2007 and beyer 2015
            float droplets_per_cell   = 2.0f;
            uint32_t droplet_lifetime = 48;
            uint32_t erode_radius     = 1;
            float inertia             = 0.10f;
            float capacity_factor     = 0.5f;
            float capacity_min        = 0.0005f;
            float erode_rate          = 0.30f;
            float deposit_rate        = 0.30f;
            float evaporation         = 0.03f;
            float gravity             = 2.0f;
            float speed_max           = 3.0f;
            float drag                = 0.05f;

            // thermal, talus angle of repose, steep because one cell already averages a wide
            // patch of ground and real cliffs must survive
            float talus_angle_deg  = 50.0f;
            float thermal_rate     = 0.4f;
            uint32_t thermal_steps = 6;

            // differential erosion, soft and hard rock plus altitude banded strata
            float hardness_amount    = 0.5f;
            float hardness_frequency = 5.0f;
            float strata_amount      = 0.2f;
            float strata_period      = 2.5f;

            // a source height map is usually already an eroded landform, so the solver is only
            // allowed to deviate from it by this fraction of the terrain's vertical relief
            float budget_relief = 0.03f;

            // erosion can only sharpen detail that already exists, on a smooth or quantised
            // height map it just blurs, so seed fine relief for it to organise into rills
            float detail_relief          = 0.012f;
            float detail_wavelength_cell = 8.0f;
            float deterrace_strength     = 0.5f;

            // rain does work on slopes, a flat plain stays a flat plain
            float slope_reference = 0.25f;

            // dry land is guaranteed to stay this far above the water
            float freeboard_cell = 0.05f;

            // hydraulic and thermal are interleaved so valleys and screes co-evolve
            uint32_t passes = 3;
        };

        struct erosion_brush
        {
            vector<int32_t> offset_x;
            vector<int32_t> offset_z;
            vector<float> weight;
        };

        // a radial falloff brush, eroding through it instead of a single cell is what keeps
        // channels smooth, a point sampled erode pits the heightfield
        erosion_brush build_erosion_brush(uint32_t radius)
        {
            erosion_brush brush;
            int32_t r = static_cast<int32_t>(radius);
            float sum = 0.0f;

            for (int32_t z = -r; z <= r; z++)
            {
                for (int32_t x = -r; x <= r; x++)
                {
                    float distance = sqrtf(static_cast<float>(x * x + z * z));
                    if (distance > static_cast<float>(r))
                    {
                        continue;
                    }

                    float w = 1.0f - distance / static_cast<float>(r + 1);
                    brush.offset_x.push_back(x);
                    brush.offset_z.push_back(z);
                    brush.weight.push_back(w);
                    sum += w;
                }
            }

            for (float& w : brush.weight)
            {
                w /= sum;
            }

            return brush;
        }

        uint32_t erosion_hash(uint32_t x, uint32_t z, uint32_t seed)
        {
            uint32_t h = x * 374761393u + z * 668265263u + seed * 362437u;
            h          = (h ^ (h >> 13)) * 1274126177u;
            return h ^ (h >> 16);
        }

        float erosion_value_noise(float x, float z, uint32_t seed)
        {
            float base_x = floorf(x);
            float base_z = floorf(z);
            uint32_t ix  = static_cast<uint32_t>(static_cast<int32_t>(base_x) + 8192);
            uint32_t iz  = static_cast<uint32_t>(static_cast<int32_t>(base_z) + 8192);

            float tx = x - base_x;
            float tz = z - base_z;
            tx       = tx * tx * (3.0f - 2.0f * tx);
            tz       = tz * tz * (3.0f - 2.0f * tz);

            const float to_unit = 1.0f / 4294967295.0f;
            float n00 = static_cast<float>(erosion_hash(ix,     iz,     seed)) * to_unit;
            float n10 = static_cast<float>(erosion_hash(ix + 1, iz,     seed)) * to_unit;
            float n01 = static_cast<float>(erosion_hash(ix,     iz + 1, seed)) * to_unit;
            float n11 = static_cast<float>(erosion_hash(ix + 1, iz + 1, seed)) * to_unit;

            float a = n00 + (n10 - n00) * tx;
            float b = n01 + (n11 - n01) * tx;

            return a + (b - a) * tz;
        }

        float erosion_fbm(float x, float z, uint32_t seed, uint32_t octaves)
        {
            float value     = 0.0f;
            float amplitude = 0.5f;
            float total     = 0.0f;

            for (uint32_t octave = 0; octave < octaves; octave++)
            {
                value     += erosion_value_noise(x, z, seed + octave * 97u) * amplitude;
                total     += amplitude;
                x         *= 2.03f;
                z         *= 2.03f;
                amplitude *= 0.5f;
            }

            return value / total;
        }

        // material erodibility, low frequency noise gives resistant ridges and soft basins
        void build_erodibility(vector<float>& erodibility, uint32_t width, uint32_t depth, const erosion_settings& settings, uint32_t seed)
        {
            float frequency_x = settings.hardness_frequency / static_cast<float>(width);
            float frequency_z = settings.hardness_frequency / static_cast<float>(depth);

            auto fill = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    float x = static_cast<float>(index % width) * frequency_x;
                    float z = static_cast<float>(index / width) * frequency_z;
                    float n = erosion_fbm(x, z, seed, 4) * 2.0f - 1.0f;

                    erodibility[index] = clamp(1.0f + settings.hardness_amount * n, 0.25f, 2.0f);
                }
            };

            ThreadPool::ParallelLoop(fill, width * depth);
        }

        float erosion_smoothstep(float edge0, float edge1, float value)
        {
            float t = clamp((value - edge0) / max(edge1 - edge0, 1e-6f), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        // local slope in cell units, the grid is isotropic so a central difference is enough
        float erosion_slope(const vector<float>& heights, uint32_t width, uint32_t depth, int32_t x, int32_t z)
        {
            int32_t x0 = max(x - 1, 0);
            int32_t x1 = min(x + 1, static_cast<int32_t>(width) - 1);
            int32_t z0 = max(z - 1, 0);
            int32_t z1 = min(z + 1, static_cast<int32_t>(depth) - 1);

            float dx = (heights[static_cast<size_t>(z) * width + x1] - heights[static_cast<size_t>(z) * width + x0]) / static_cast<float>(x1 - x0);
            float dz = (heights[static_cast<size_t>(z1) * width + x] - heights[static_cast<size_t>(z0) * width + x]) / static_cast<float>(z1 - z0);

            return sqrtf(dx * dx + dz * dz);
        }

        // removes the stair steps an eight bit height map bakes in and injects fine relief on
        // slopes, the droplets then organise that relief into gullies instead of smoothing it away
        void seed_detail(
            vector<float>& heights,
            const vector<float>& original,
            vector<float>& scratch,
            uint32_t width,
            uint32_t depth,
            float sea_level,
            float relief,
            const erosion_settings& settings,
            uint32_t seed
        )
        {
            int32_t last_x       = static_cast<int32_t>(width) - 1;
            int32_t last_z       = static_cast<int32_t>(depth) - 1;
            float detail         = settings.detail_relief * relief;
            float frequency      = 1.0f / max(settings.detail_wavelength_cell, 1.0f);
            float shore_fade     = 0.08f * relief;
            float freeboard      = settings.freeboard_cell;

            auto apply = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    scratch[index] = heights[index];

                    // the sea bed is left exactly as it was, noise there would grow new islands
                    if (original[index] <= sea_level)
                    {
                        continue;
                    }

                    int32_t x = static_cast<int32_t>(index % width);
                    int32_t z = static_cast<int32_t>(index / width);
                    if (x < 1 || z < 1 || x >= last_x || z >= last_z)
                    {
                        continue;
                    }

                    float blurred =
                        (heights[index - width - 1] + heights[index - width] * 2.0f + heights[index - width + 1] +
                         heights[index - 1] * 2.0f + heights[index] * 4.0f + heights[index + 1] * 2.0f +
                         heights[index + width - 1] + heights[index + width] * 2.0f + heights[index + width + 1]) * 0.0625f;

                    float h = heights[index] + (blurred - heights[index]) * settings.deterrace_strength;

                    float steep = erosion_smoothstep(0.0f, settings.slope_reference, erosion_slope(heights, width, depth, x, z));
                    float shore = erosion_smoothstep(0.0f, shore_fade, original[index] - sea_level);
                    float n     = erosion_fbm(static_cast<float>(x) * frequency, static_cast<float>(z) * frequency, seed + 31u, 3) * 2.0f - 1.0f;

                    h += n * detail * steep * shore;

                    scratch[index] = max(h, sea_level + freeboard);
                }
            };

            ThreadPool::ParallelLoop(apply, width * depth);

            heights.swap(scratch);
        }

        // cumulative spawn weights so droplets land where there is slope to work with, sampling
        // uniformly instead would spend most of the budget stirring flat ground
        void build_spawn_table(
            vector<float>& table,
            const vector<float>& heights,
            uint32_t width,
            uint32_t depth,
            float sea_level,
            const erosion_settings& settings
        )
        {
            int32_t last_x = static_cast<int32_t>(width) - 3;
            int32_t last_z = static_cast<int32_t>(depth) - 3;

            auto weigh = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    table[index] = 0.0f;

                    int32_t x = static_cast<int32_t>(index % width);
                    int32_t z = static_cast<int32_t>(index / width);
                    if (x < 2 || z < 2 || x >= last_x || z >= last_z || heights[index] <= sea_level)
                    {
                        continue;
                    }

                    float steep  = erosion_smoothstep(0.0f, settings.slope_reference, erosion_slope(heights, width, depth, x, z));
                    table[index] = 0.05f + 0.95f * steep * steep;
                }
            };
            ThreadPool::ParallelLoop(weigh, width * depth);

            double running = 0.0;
            for (uint32_t index = 0; index < width * depth; index++)
            {
                running     += table[index];
                table[index] = static_cast<float>(running);
            }

            float total = table[width * depth - 1];
            if (total <= 0.0f)
            {
                return;
            }

            float inverse = 1.0f / total;
            auto normalize = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    table[index] *= inverse;
                }
            };
            ThreadPool::ParallelLoop(normalize, width * depth);
        }

        // thermal weathering, any slope steeper than the talus angle sheds material downhill,
        // this is what produces cliff faces with scree fans at their base
        void thermal_erosion(
            vector<float>& heights,
            vector<float>& outflow,
            vector<float>& excess,
            vector<float>& scratch,
            uint32_t width,
            uint32_t depth,
            float talus,
            float rate,
            uint32_t steps
        )
        {
            const int32_t neighbor_x[8]  = { -1,  0,  1, -1, 1, -1, 0, 1 };
            const int32_t neighbor_z[8]  = { -1, -1, -1,  0, 0,  1, 1, 1 };
            const float neighbor_dist[8] = { 1.4142136f, 1.0f, 1.4142136f, 1.0f, 1.0f, 1.4142136f, 1.0f, 1.4142136f };

            int32_t last_x = static_cast<int32_t>(width) - 1;
            int32_t last_z = static_cast<int32_t>(depth) - 1;

            for (uint32_t step = 0; step < steps; step++)
            {
                // the scatter is expressed as two gathers so it stays lock free
                auto measure = [&](uint32_t start, uint32_t end)
                {
                    for (uint32_t index = start; index < end; index++)
                    {
                        outflow[index] = 0.0f;
                        excess[index]  = 0.0f;

                        int32_t x = static_cast<int32_t>(index % width);
                        int32_t z = static_cast<int32_t>(index / width);
                        if (x < 1 || z < 1 || x >= last_x || z >= last_z)
                        {
                            continue;
                        }

                        float h            = heights[index];
                        float excess_total = 0.0f;
                        float excess_max   = 0.0f;

                        for (uint32_t n = 0; n < 8; n++)
                        {
                            size_t neighbor  = static_cast<size_t>(z + neighbor_z[n]) * width + (x + neighbor_x[n]);
                            float difference = h - heights[neighbor] - talus * neighbor_dist[n];
                            if (difference > 0.0f)
                            {
                                excess_total += difference;
                                excess_max    = max(excess_max, difference);
                            }
                        }

                        excess[index]  = excess_total;
                        outflow[index] = rate * excess_max * 0.5f;
                    }
                };
                ThreadPool::ParallelLoop(measure, width * depth);

                auto redistribute = [&](uint32_t start, uint32_t end)
                {
                    for (uint32_t index = start; index < end; index++)
                    {
                        float h = heights[index] - outflow[index];

                        int32_t x = static_cast<int32_t>(index % width);
                        int32_t z = static_cast<int32_t>(index / width);

                        // border cells never emit, their excess stays zero, but they still receive rim bound mass
                        for (uint32_t n = 0; n < 8; n++)
                        {
                            int32_t sx = x + neighbor_x[n];
                            int32_t sz = z + neighbor_z[n];
                            if (sx < 0 || sz < 0 || sx > last_x || sz > last_z)
                            {
                                continue;
                            }

                            size_t source = static_cast<size_t>(sz) * width + sx;
                            if (excess[source] <= 0.0f)
                            {
                                continue;
                            }

                            float difference = heights[source] - heights[index] - talus * neighbor_dist[n];
                            if (difference > 0.0f)
                            {
                                h += outflow[source] * (difference / excess[source]);
                            }
                        }

                        scratch[index] = h;
                    }
                };
                ThreadPool::ParallelLoop(redistribute, width * depth);

                heights.swap(scratch);
            }
        }

        // droplet based hydraulic erosion, carves gullies and lays alluvium in the valley floors
        void hydraulic_erosion(
            vector<float>& heights,
            const vector<float>& original,
            const vector<float>& erodibility,
            const vector<float>& spawn_table,
            const erosion_brush& brush,
            uint32_t width,
            uint32_t depth,
            float sea_level,
            float budget,
            uint32_t droplet_count,
            uint32_t seed,
            const erosion_settings& settings
        )
        {
            int32_t last_x     = static_cast<int32_t>(width) - 1;
            int32_t last_z     = static_cast<int32_t>(depth) - 1;
            size_t brush_taps  = brush.weight.size();
            float strata_scale = 6.2831853f / max(settings.strata_period, 0.05f);
            float limit_x      = static_cast<float>(width) - 3.0f;
            float limit_z      = static_cast<float>(depth) - 3.0f;
            float freeboard    = settings.freeboard_cell;
            float inv_budget   = 1.0f / max(budget, 1e-4f);
            uint32_t cells     = width * depth;

            // a land cell may never sink into the sea and a sea cell may never rise out of
            // it, so the coastline the height map describes survives the whole simulation
            auto floor_of = [&](size_t cell) -> float
            {
                return original[cell] > sea_level
                    ? max(original[cell] - budget, sea_level + freeboard)
                    : -numeric_limits<float>::max();
            };

            auto ceiling_of = [&](size_t cell) -> float
            {
                return original[cell] > sea_level
                    ? original[cell] + budget
                    : sea_level - freeboard;
            };

            // fixed chunks with private delta buffers, no shared writes, result independent of thread count
            const uint32_t chunk_count      = 8;
            const uint32_t droplets_chunk   = max((droplet_count + chunk_count - 1) / chunk_count, 1u);
            vector<vector<float>> deltas(chunk_count);
            for (uint32_t chunk = 0; chunk < chunk_count; chunk++)
            {
                deltas[chunk].assign(cells, 0.0f);
            }

            auto simulate_chunk = [&](uint32_t chunk)
            {
                vector<float>& delta_map = deltas[chunk];
                const uint32_t start     = chunk * droplets_chunk;
                const uint32_t end       = min(start + droplets_chunk, droplet_count);
                if (start >= end)
                {
                    return;
                }

                mt19937 rng(seed + chunk * 2654435761u + 1u);
                uniform_real_distribution<float> unit(0.0f, 1.0f);
                uniform_real_distribution<float> spawn_angle(0.0f, 6.2831853f);

                auto view = [&](size_t cell) -> float
                {
                    return heights[cell] + delta_map[cell];
                };

                for (uint32_t droplet = start; droplet < end; droplet++)
                {
                    size_t spawn = static_cast<size_t>(
                        lower_bound(spawn_table.begin(), spawn_table.end(), unit(rng)) - spawn_table.begin()
                    );
                    if (spawn >= cells)
                    {
                        spawn = cells - 1;
                    }

                    float position_x = static_cast<float>(spawn % width) + unit(rng);
                    float position_z = static_cast<float>(spawn / width) + unit(rng);
                    position_x       = clamp(position_x, 2.0f, limit_x - 0.001f);
                    position_z       = clamp(position_z, 2.0f, limit_z - 0.001f);

                    float direction_x = 0.0f;
                    float direction_z = 0.0f;
                    float speed       = 1.0f;
                    float water       = 1.0f;
                    float sediment    = 0.0f;

                    int32_t cell_x = 0;
                    int32_t cell_z = 0;

                    // raises a cell up to its ceiling, returns how much actually stuck
                    auto deposit_at = [&](size_t cell, float amount) -> float
                    {
                        float before = view(cell);
                        float after  = min(before + amount, ceiling_of(cell));
                        float stuck  = max(after - before, 0.0f);
                        delta_map[cell] += stuck;
                        return stuck;
                    };

                    // lowers a cell down to its floor, returns how much was actually removed
                    auto erode_at = [&](size_t cell, float amount) -> float
                    {
                        float before  = view(cell);
                        float after   = max(before - amount, floor_of(cell));
                        float removed = max(before - after, 0.0f);
                        delta_map[cell] -= removed;
                        return removed;
                    };

                    // spreads whatever is still carried over the brush footprint
                    auto dump_sediment = [&](float amount)
                    {
                        if (amount <= 0.0f)
                        {
                            return;
                        }

                        for (size_t tap = 0; tap < brush_taps; tap++)
                        {
                            int32_t brush_x = cell_x + brush.offset_x[tap];
                            int32_t brush_z = cell_z + brush.offset_z[tap];
                            if (brush_x < 1 || brush_z < 1 || brush_x >= last_x || brush_z >= last_z)
                            {
                                continue;
                            }

                            size_t cell = static_cast<size_t>(brush_z) * width + brush_x;
                            deposit_at(cell, amount * brush.weight[tap]);
                        }
                    };

                    for (uint32_t life = 0; life < settings.droplet_lifetime; life++)
                    {
                        cell_x       = static_cast<int32_t>(position_x);
                        cell_z       = static_cast<int32_t>(position_z);
                        float frac_x = position_x - static_cast<float>(cell_x);
                        float frac_z = position_z - static_cast<float>(cell_z);
                        size_t index = static_cast<size_t>(cell_z) * width + cell_x;

                        float h00 = view(index);
                        float h10 = view(index + 1);
                        float h01 = view(index + width);
                        float h11 = view(index + width + 1);

                        float height_here =
                            h00 * (1.0f - frac_x) * (1.0f - frac_z) +
                            h10 * frac_x * (1.0f - frac_z) +
                            h01 * (1.0f - frac_x) * frac_z +
                            h11 * frac_x * frac_z;

                        // rain does not carve the sea bed, sediment arriving there is gone for good
                        if (height_here <= sea_level)
                        {
                            break;
                        }

                        // analytic gradient of the bilinear patch
                        float gradient_x = (h10 - h00) * (1.0f - frac_z) + (h11 - h01) * frac_z;
                        float gradient_z = (h01 - h00) * (1.0f - frac_x) + (h11 - h10) * frac_x;

                        direction_x = direction_x * settings.inertia - gradient_x * (1.0f - settings.inertia);
                        direction_z = direction_z * settings.inertia - gradient_z * (1.0f - settings.inertia);

                        float length = sqrtf(direction_x * direction_x + direction_z * direction_z);
                        if (length < 1e-6f)
                        {
                            float angle = spawn_angle(rng);
                            direction_x = cosf(angle);
                            direction_z = sinf(angle);
                        }
                        else
                        {
                            direction_x /= length;
                            direction_z /= length;
                        }

                        position_x += direction_x;
                        position_z += direction_z;

                        if (position_x < 2.0f || position_z < 2.0f || position_x >= limit_x || position_z >= limit_z)
                        {
                            break;
                        }

                        int32_t next_x = static_cast<int32_t>(position_x);
                        int32_t next_z = static_cast<int32_t>(position_z);
                        float next_fx  = position_x - static_cast<float>(next_x);
                        float next_fz  = position_z - static_cast<float>(next_z);
                        size_t next    = static_cast<size_t>(next_z) * width + next_x;

                        float n00 = view(next);
                        float n10 = view(next + 1);
                        float n01 = view(next + width);
                        float n11 = view(next + width + 1);

                        float height_next =
                            n00 * (1.0f - next_fx) * (1.0f - next_fz) +
                            n10 * next_fx * (1.0f - next_fz) +
                            n01 * (1.0f - next_fx) * next_fz +
                            n11 * next_fx * next_fz;

                        float delta    = height_next - height_here;
                        float capacity = max(-delta, settings.capacity_min) * speed * water * settings.capacity_factor;

                        if (delta > 0.0f || sediment > capacity)
                        {
                            // uphill fills the pit exactly, otherwise shed the surplus load
                            float amount = (delta > 0.0f)
                                ? min(delta, sediment)
                                : (sediment - capacity) * settings.deposit_rate;

                            amount = max(amount, 0.0f);

                            float w00 = (1.0f - frac_x) * (1.0f - frac_z);
                            float w10 = frac_x * (1.0f - frac_z);
                            float w01 = (1.0f - frac_x) * frac_z;
                            float w11 = frac_x * frac_z;

                            // only what the ceilings let stick leaves the droplet
                            float stuck = 0.0f;
                            stuck += deposit_at(index,             amount * w00);
                            stuck += deposit_at(index + 1,         amount * w10);
                            stuck += deposit_at(index + width,     amount * w01);
                            stuck += deposit_at(index + width + 1, amount * w11);
                            sediment = max(sediment - stuck, 0.0f);
                        }
                        else
                        {
                            // strata band the rock by altitude, the noise field varies it laterally
                            float strata = 1.0f + settings.strata_amount * sinf(height_here * strata_scale);

                            // erosion fades out as a cell spends its displacement budget, so the
                            // landform the height map describes is never washed away
                            float spent  = fabsf(view(index) - original[index]) * inv_budget;
                            float left   = clamp(1.0f - spent * spent, 0.0f, 1.0f);

                            float soft   = erodibility[index] * strata * left;
                            float amount = min((capacity - sediment) * settings.erode_rate * soft, -delta);
                            amount       = clamp(amount, 0.0f, max(view(index) - floor_of(index), 0.0f));

                            // only what the floors let go joins the load
                            float removed = 0.0f;
                            for (size_t tap = 0; tap < brush_taps; tap++)
                            {
                                int32_t brush_x = cell_x + brush.offset_x[tap];
                                int32_t brush_z = cell_z + brush.offset_z[tap];
                                if (brush_x < 1 || brush_z < 1 || brush_x >= last_x || brush_z >= last_z)
                                {
                                    continue;
                                }

                                size_t cell = static_cast<size_t>(brush_z) * width + brush_x;
                                removed    += erode_at(cell, amount * brush.weight[tap]);
                            }
                            sediment += removed;
                        }

                        speed = sqrtf(max(0.0f, speed * speed - delta * settings.gravity));
                        speed = min(speed * (1.0f - settings.drag), settings.speed_max);
                        water *= 1.0f - settings.evaporation;

                        if (water < 0.01f)
                        {
                            break;
                        }
                    }

                    // whatever is still in suspension settles, throwing it away would delete mass
                    // from the terrain and grind every mountain down over successive passes
                    dump_sediment(sediment);
                }
            };

            auto simulate = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t chunk = start; chunk < end; chunk++)
                {
                    simulate_chunk(chunk);
                }
            };
            ThreadPool::ParallelLoop(simulate, chunk_count);

            // chunks are summed in a fixed order per cell, so the merge is deterministic too
            auto merge = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    float total = 0.0f;
                    for (uint32_t chunk = 0; chunk < chunk_count; chunk++)
                    {
                        total += deltas[chunk][index];
                    }

                    if (total == 0.0f)
                    {
                        continue;
                    }

                    float h        = heights[index] + total;
                    heights[index] = max(min(h, ceiling_of(index)), floor_of(index));
                }
            };
            ThreadPool::ParallelLoop(merge, cells);
        }

        // keeps every cell inside its erosion budget and on the correct side of the shoreline
        void clamp_to_budget(
            vector<float>& heights,
            const vector<float>& original,
            uint32_t width,
            uint32_t depth,
            float sea_level,
            float budget,
            float freeboard
        )
        {
            auto apply = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    if (original[index] > sea_level)
                    {
                        float low  = max(original[index] - budget, sea_level + freeboard);
                        float high = original[index] + budget;
                        heights[index] = clamp(heights[index], low, high);
                    }
                    else
                    {
                        heights[index] = min(heights[index], sea_level - freeboard);
                    }
                }
            };

            ThreadPool::ParallelLoop(apply, width * depth);
        }

        // pulls back cells that stick out past every neighbor, ridges survive because they are
        // never an extremum along their own crest
        void remove_spikes(vector<float>& heights, vector<float>& scratch, uint32_t width, uint32_t depth, float threshold)
        {
            const int32_t neighbor_x[8] = { -1,  0,  1, -1, 1, -1, 0, 1 };
            const int32_t neighbor_z[8] = { -1, -1, -1,  0, 0,  1, 1, 1 };

            int32_t last_x = static_cast<int32_t>(width) - 1;
            int32_t last_z = static_cast<int32_t>(depth) - 1;

            auto filter = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    scratch[index] = heights[index];

                    int32_t x = static_cast<int32_t>(index % width);
                    int32_t z = static_cast<int32_t>(index / width);
                    if (x < 1 || z < 1 || x >= last_x || z >= last_z)
                    {
                        continue;
                    }

                    float h       = heights[index];
                    float sum     = 0.0f;
                    float lowest  = numeric_limits<float>::max();
                    float highest = -numeric_limits<float>::max();

                    for (uint32_t n = 0; n < 8; n++)
                    {
                        float neighbor = heights[static_cast<size_t>(z + neighbor_z[n]) * width + (x + neighbor_x[n])];
                        sum    += neighbor;
                        lowest  = min(lowest, neighbor);
                        highest = max(highest, neighbor);
                    }

                    if (h > highest + threshold || h < lowest - threshold)
                    {
                        float mean     = sum * 0.125f;
                        scratch[index] = mean + (h - mean) * 0.25f;
                    }
                }
            };

            ThreadPool::ParallelLoop(filter, width * depth);

            heights.swap(scratch);
        }

        float brush_falloff_weight(float distance, float radius, float falloff)
        {
            if (radius <= 0.0f || distance >= radius)
            {
                return 0.0f;
            }

            float t = distance / radius;
            float soft = 1.0f - t;
            soft = soft * soft * (3.0f - 2.0f * soft);
            float hard = 1.0f;
            float f = clamp(falloff, 0.0f, 1.0f);
            return lerp(hard, soft, f);
        }
    }

        float TerrainSystem::ComputeSurfaceAreaKm2(const vector<RHI_Vertex_PosTexNorTan>& vertices, const vector<uint32_t>& indices)
        {
            uint32_t triangle_count = static_cast<uint32_t>(indices.size() / 3);
            vector<float> partial_areas(triangle_count);
            
            auto compute_areas = [&](uint32_t start_tri, uint32_t end_tri)
            {
                for (uint32_t t = start_tri; t < end_tri; t++)
                {
                    size_t i        = static_cast<size_t>(t) * 3;
                    const auto& v0  = vertices[indices[i + 0]].pos;
                    const auto& v1  = vertices[indices[i + 1]].pos;
                    const auto& v2  = vertices[indices[i + 2]].pos;
                    
                    float e1x = v1[0] - v0[0], e1y = v1[1] - v0[1], e1z = v1[2] - v0[2];
                    float e2x = v2[0] - v0[0], e2y = v2[1] - v0[1], e2z = v2[2] - v0[2];
                    float cx  = e1y * e2z - e1z * e2y;
                    float cy  = e1z * e2x - e1x * e2z;
                    float cz  = e1x * e2y - e1y * e2x;
                    
                    partial_areas[t] = 0.5f * sqrtf(cx * cx + cy * cy + cz * cz);
                }
            };
            ThreadPool::ParallelLoop(compute_areas, triangle_count);
            
            float area_m2 = 0.0f;
            for (float a : partial_areas)
                area_m2 += a;
            
            return area_m2 / 1'000'000.0f;
        }
        
        void TerrainSystem::GetValuesFromHeightMap(
            vector<float>& height_data_out,
            RHI_Texture* height_texture,
            float min_y,
            float max_y,
            uint32_t smoothing,
            bool create_border
        )
        {
            vector<byte> height_data = height_texture->GetMip(0, 0)->bytes;
            SP_ASSERT(height_data.size() > 0);

            const uint32_t width  = height_texture->GetWidth();
            const uint32_t height = height_texture->GetHeight();

            // map texture bytes to height values, only the first channel is read
            uint32_t bits_per_channel = height_texture->GetBitsPerChannel();
            uint32_t channel_count    = max(height_texture->GetChannelCount(), 1u);
            if (bits_per_channel != 16 && bits_per_channel != 32)
            {
                bits_per_channel = 8;
            }
            uint32_t bytes_per_pixel = max(channel_count * bits_per_channel / 8, 1u);
            uint32_t pixel_count     = width * height;
            // scanlines can be padded for alignment, so derive the stride instead of assuming it
            size_t row_stride        = height_data.size() / height;
            const uint8_t* bytes     = reinterpret_cast<const uint8_t*>(height_data.data());
            height_data_out.resize(pixel_count);

            auto map_height = [&](uint32_t start_pixel, uint32_t end_pixel)
            {
                for (uint32_t pixel = start_pixel; pixel < end_pixel; pixel++)
                {
                    uint32_t x = pixel % width;
                    uint32_t y = pixel / width;

                    // the first row of the image is north and north is +z, so rows are read back
                    // to front, taking them in order mirrors the terrain against its height map
                    size_t byte_index = static_cast<size_t>(height - 1 - y) * row_stride + static_cast<size_t>(x) * bytes_per_pixel;

                    float normalized_value = 0.0f;
                    if (bits_per_channel == 16)
                    {
                        uint16_t value   = static_cast<uint16_t>(bytes[byte_index]) | (static_cast<uint16_t>(bytes[byte_index + 1]) << 8);
                        normalized_value = static_cast<float>(value) / 65535.0f;
                    }
                    else if (bits_per_channel == 32)
                    {
                        memcpy(&normalized_value, bytes + byte_index, sizeof(float));
                    }
                    else
                    {
                        normalized_value = static_cast<float>(bytes[byte_index]) / 255.0f;
                    }

                    height_data_out[pixel] = min_y + normalized_value * (max_y - min_y);
                }
            };
            ThreadPool::ParallelLoop(map_height, pixel_count);

            // smooth height map to reduce hard edges
            for (uint32_t iteration = 0; iteration < smoothing; iteration++)
            {
                vector<float> smoothed_height_data(height_data_out.size());
                
                auto smooth_pixel = [&](uint32_t start_idx, uint32_t end_idx)
                {
                    for (uint32_t idx = start_idx; idx < end_idx; idx++)
                    {
                        uint32_t x     = idx % width;
                        uint32_t y     = idx / width;
                        float sum      = height_data_out[idx];
                        uint32_t count = 1;
                        
                        for (int ny = -1; ny <= 1; ++ny)
                        {
                            for (int nx = -1; nx <= 1; ++nx)
                            {
                                if (nx == 0 && ny == 0)
                                {
                                    continue;
                                }
                                
                                int neighbor_x = static_cast<int>(x) + nx;
                                int neighbor_y = static_cast<int>(y) + ny;
                                
                                if (neighbor_x >= 0 && neighbor_x < static_cast<int>(width) && 
                                    neighbor_y >= 0 && neighbor_y < static_cast<int>(height))
                                {
                                    sum += height_data_out[neighbor_y * width + neighbor_x];
                                    count++;
                                }
                            }
                        }
                        
                        smoothed_height_data[idx] = sum / static_cast<float>(count);
                    }
                };
                
                ThreadPool::ParallelLoop(smooth_pixel, width * height);
                height_data_out = move(smoothed_height_data);
            }
        
            // create border mountains to prevent player from leaving the terrain
            if (create_border)
            {
                const uint32_t border_backface_width = 2;
                const uint32_t border_plateau_width  = 25;
                const uint32_t border_blend_width    = 20;
                const float border_height_max        = 150.0f;

                auto apply_border = [&](uint32_t start_index, uint32_t end_index)
                {
                    for (uint32_t index = start_index; index < end_index; index++)
                    {
                        uint32_t x        = index % width;
                        uint32_t y        = index / width;
                        uint32_t min_dist = min({x, width - 1 - x, y, height - 1 - y});
                        
                        if (min_dist < border_backface_width)
                        {
                            height_data_out[index] = min_y;
                        }
                        else if (min_dist < border_backface_width + border_plateau_width)
                        {
                            height_data_out[index] += border_height_max;
                        }
                        else if (min_dist < border_backface_width + border_plateau_width + border_blend_width)
                        {
                            float blend = 1.0f - static_cast<float>(min_dist - (border_backface_width + border_plateau_width)) / static_cast<float>(border_blend_width);
                            height_data_out[index] += blend * border_height_max;
                        }
                    }
                };
                ThreadPool::ParallelLoop(apply_border, width * height);
            }
        }

        void TerrainSystem::DensifyHeightMap(vector<float>& height_data, uint32_t width, uint32_t height, uint32_t density)
        {
            if (density <= 1)
            {
                return;
            }
        
            uint32_t dense_width  = density * (width - 1) + 1;
            uint32_t dense_height = density * (height - 1) + 1;
            vector<float> dense_height_data(dense_width * dense_height);
        
            auto get_height = [&height_data, width, height](int x, int y) -> float
            {
                return height_data[static_cast<size_t>(clamp(y, 0, static_cast<int>(height) - 1)) * width +
                    static_cast<size_t>(clamp(x, 0, static_cast<int>(width) - 1))];
            };

            // Monotone cubic interpolation rounds coarse cell boundaries without
            // introducing new peaks, pits or overshoot along either axis.
            auto interpolate = [](float a, float b, float c, float d, float t)
            {
                const float ab = b - a, bc = c - b, cd = d - c;
                const float m0 = ab * bc > 0.0f ? 2.0f * ab * bc / (ab + bc) : 0.0f;
                const float m1 = bc * cd > 0.0f ? 2.0f * bc * cd / (bc + cd) : 0.0f;
                const float t2 = t * t, t3 = t2 * t;
                return (2.0f * t3 - 3.0f * t2 + 1.0f) * b +
                    (t3 - 2.0f * t2 + t) * m0 +
                    (-2.0f * t3 + 3.0f * t2) * c + (t3 - t2) * m1;
            };

            auto compute_dense_pixel = [&](uint32_t start_index, uint32_t end_index)
            {
                for (uint32_t index = start_index; index < end_index; index++)
                {
                    const float u = static_cast<float>(index % dense_width) / static_cast<float>(density);
                    const float v = static_cast<float>(index / dense_width) / static_cast<float>(density);
                    const int x = static_cast<int>(u), y = static_cast<int>(v);
                    const float dx = u - static_cast<float>(x), dy = v - static_cast<float>(y);
                    float rows[4];
                    for (int row = 0; row < 4; row++)
                    {
                        rows[row] = interpolate(get_height(x - 1, y + row - 1), get_height(x, y + row - 1),
                            get_height(x + 1, y + row - 1), get_height(x + 2, y + row - 1), dx);
                    }
                    dense_height_data[index] = interpolate(rows[0], rows[1], rows[2], rows[3], dy);
                }
            };

            ThreadPool::ParallelLoop(compute_dense_pixel, dense_width * dense_height);
            height_data = move(dense_height_data);
        }

        void TerrainSystem::GeneratePositions(vector<Vector3>& positions, const vector<float>& height_map, uint32_t width, uint32_t height, uint32_t density, uint32_t scale)
        {
            SP_ASSERT_MSG(!height_map.empty(), "height map is empty");
        
            positions.resize(width * height);
        
            uint32_t base_width  = (width - 1) / density + 1;
            uint32_t base_height = (height - 1) / density + 1;
            float extent_x       = static_cast<float>(base_width - 1) * scale;
            float extent_z       = static_cast<float>(base_height - 1) * scale;
            float scale_x        = extent_x / static_cast<float>(width - 1);
            float scale_z        = extent_z / static_cast<float>(height - 1);
            float offset_x       = extent_x / 2.0f;
            float offset_z       = extent_z / 2.0f;
        
            auto generate_position = [&](uint32_t start_index, uint32_t end_index)
            {
                for (uint32_t index = start_index; index < end_index; index++)
                {
                    uint32_t x       = index % width;
                    uint32_t y       = index / width;
                    float centered_x = static_cast<float>(x) * scale_x - offset_x;
                    float centered_z = static_cast<float>(y) * scale_z - offset_z;
                    positions[index] = Vector3(centered_x, height_map[index], centered_z);
                }
            };
        
            ThreadPool::ParallelLoop(generate_position, width * height);
        }

        void TerrainSystem::ApplyErosion(vector<Vector3>& positions, uint32_t width, uint32_t height, float level_sea, float intensity, TerrainErosionMaps* maps_out)
        {
            if (maps_out)
            {
                maps_out->wear.clear();
                maps_out->deposition.clear();
            }

            if (positions.size() < static_cast<size_t>(width) * height || width < 16 || height < 16 || intensity <= 0.0f)
            {
                return;
            }

            erosion_settings settings;
            settings.droplets_per_cell *= intensity;
            settings.budget_relief     *= clamp(intensity, 0.25f, 4.0f);

            // horizontal spacing between two samples, heights are normalized by it so the
            // simulation behaves identically at any terrain density or scale
            float cell_size = fabsf(positions[1].x - positions[0].x);
            if (cell_size < 1e-4f)
            {
                cell_size = 1.0f;
            }
            float inv_cell_size = 1.0f / cell_size;

            uint32_t cell_count = width * height;
            vector<float> heights(cell_count);
            vector<float> original(cell_count);
            vector<float> erodibility(cell_count);
            vector<float> spawn_table(cell_count);
            vector<float> scratch_a(cell_count);
            vector<float> scratch_b(cell_count);
            vector<float> scratch_c(cell_count);

            auto to_cell_units = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    heights[index]  = positions[index].y * inv_cell_size;
                    original[index] = heights[index];
                }
            };
            ThreadPool::ParallelLoop(to_cell_units, cell_count);

            float lowest  = numeric_limits<float>::max();
            float highest = -numeric_limits<float>::max();
            for (uint32_t index = 0; index < cell_count; index++)
            {
                lowest  = min(lowest, original[index]);
                highest = max(highest, original[index]);
            }

            float relief = max(highest - lowest, 1e-3f);
            float budget = settings.budget_relief * relief;
            float sea    = level_sea * inv_cell_size;
            uint32_t seed = width * 3000017u + height * 41u + 11111u;

            seed_detail(heights, original, scratch_a, width, height, sea, relief, settings, seed);
            build_erodibility(erodibility, width, height, settings, seed);
            build_spawn_table(spawn_table, heights, width, height, sea, settings);

            // reference taken after the detail seed so the exported delta is erosion only, the
            // clamp and hydraulic solvers keep using original as their budget reference
            vector<float> pre_erosion;
            if (maps_out)
            {
                pre_erosion = heights;
            }

            erosion_brush brush = build_erosion_brush(settings.erode_radius);

            float talus             = tanf(settings.talus_angle_deg * 0.0174532925f);
            uint32_t passes         = max(settings.passes, 1u);
            uint64_t droplet_total  = static_cast<uint64_t>(static_cast<float>(cell_count) * settings.droplets_per_cell);
            uint32_t droplets_pass  = static_cast<uint32_t>(max<uint64_t>(droplet_total / passes, 1ull));
            uint32_t thermal_pass   = max(settings.thermal_steps / passes, 1u);

            // rivers and screes shape each other, so alternate the two solvers
            for (uint32_t pass = 0; pass < passes; pass++)
            {
                hydraulic_erosion(
                    heights,
                    original,
                    erodibility,
                    spawn_table,
                    brush,
                    width,
                    height,
                    sea,
                    budget,
                    droplets_pass,
                    seed + pass * 7919u,
                    settings
                );

                thermal_erosion(
                    heights,
                    scratch_a,
                    scratch_b,
                    scratch_c,
                    width,
                    height,
                    talus,
                    settings.thermal_rate,
                    thermal_pass
                );

                clamp_to_budget(heights, original, width, height, sea, budget, settings.freeboard_cell);
            }

            remove_spikes(heights, scratch_a, width, height, 0.35f);
            clamp_to_budget(heights, original, width, height, sea, budget, settings.freeboard_cell);

            auto to_world_units = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    positions[index].y = heights[index] * cell_size;
                }
            };
            ThreadPool::ParallelLoop(to_world_units, cell_count);

            // split the signed delta into the two signals texturing actually wants, bedrock that
            // the water scoured clean and sediment that came to rest on top of it
            if (maps_out)
            {
                maps_out->wear.resize(cell_count);
                maps_out->deposition.resize(cell_count);

                auto split_delta = [&](uint32_t start, uint32_t end)
                {
                    for (uint32_t index = start; index < end; index++)
                    {
                        const float delta              = (heights[index] - pre_erosion[index]) * cell_size;
                        maps_out->wear[index]          = max(-delta, 0.0f);
                        maps_out->deposition[index]    = max(delta, 0.0f);
                    }
                };
                ThreadPool::ParallelLoop(split_delta, cell_count);
            }
        }

        void TerrainSystem::GenerateVerticesAndIndices(vector<RHI_Vertex_PosTexNorTan>& vertices, vector<uint32_t>& indices, const vector<Vector3>& positions, uint32_t width, uint32_t height)
        {
            SP_ASSERT_MSG(!positions.empty(), "positions are empty");

            const float inv_width  = 1.0f / static_cast<float>(width - 1);
            const float inv_height = 1.0f / static_cast<float>(height - 1);
            
            auto gen_vertices = [&](uint32_t start_idx, uint32_t end_idx)
            {
                for (uint32_t idx = start_idx; idx < end_idx; idx++)
                {
                    uint32_t x   = idx % width;
                    uint32_t y   = idx / width;
                    vertices[idx] = RHI_Vertex_PosTexNorTan(positions[idx], Vector2(x * inv_width, y * inv_height));
                }
            };
            ThreadPool::ParallelLoop(gen_vertices, width * height);
            
            uint32_t quad_count = (width - 1) * (height - 1);
            auto gen_indices = [&](uint32_t start_quad, uint32_t end_quad)
            {
                for (uint32_t quad = start_quad; quad < end_quad; quad++)
                {
                    uint32_t x  = quad % (width - 1);
                    uint32_t y  = quad / (width - 1);
                    uint32_t k  = quad * 6;
                    uint32_t bl = y * width + x;
                    uint32_t br = bl + 1;
                    uint32_t tl = bl + width;
                    uint32_t tr = tl + 1;
                    
                    indices[k]     = br;
                    indices[k + 1] = bl;
                    indices[k + 2] = tl;
                    indices[k + 3] = br;
                    indices[k + 4] = tl;
                    indices[k + 5] = tr;
                }
            };
            ThreadPool::ParallelLoop(gen_indices, quad_count);
        }

        void TerrainSystem::GenerateNormals(vector<RHI_Vertex_PosTexNorTan>& vertices, uint32_t width, uint32_t height)
        {
            SP_ASSERT_MSG(!vertices.empty(), "vertices are empty");
            SP_ASSERT_MSG(width >= 2 && height >= 2, "grid is too small");

            // positions are in metres, a unit-grid gradient turns a 25 m cell into a cliff
            float cell_x = 1.0f;
            float cell_z = 1.0f;
            if (vertices.size() > 1)
            {
                cell_x = max(fabsf(vertices[1].pos[0] - vertices[0].pos[0]), 1e-3f);
            }
            if (vertices.size() > width)
            {
                cell_z = max(fabsf(vertices[width].pos[2] - vertices[0].pos[2]), 1e-3f);
            }

            const float inv_span_x = 0.5f / cell_x;
            const float inv_span_z = 0.5f / cell_z;

            auto write_normal = [&vertices](uint32_t vertex_idx, float dh_dx, float dh_dz)
            {
                float nx      = -dh_dx;
                float ny      = 1.0f;
                float nz      = -dh_dz;
                float inv_len = 1.0f / sqrtf(nx * nx + ny * ny + nz * nz);
                nx *= inv_len;
                ny *= inv_len;
                nz *= inv_len;
                vertices[vertex_idx].set_normal(Vector3(nx, ny, nz));

                float proj = nx;
                float tx   = 1.0f - nx * proj;
                float ty   = -ny * proj;
                float tz   = -nz * proj;
                float t_sq = tx * tx + ty * ty + tz * tz;

                // on a vertical face x lies along the normal, fall back to cross(n, z)
                if (t_sq < 1e-8f)
                {
                    tx   = ny;
                    ty   = -nx;
                    tz   = 0.0f;
                    t_sq = tx * tx + ty * ty;
                }

                float t_inv_len = 1.0f / sqrtf(max(t_sq, 1e-12f));
                vertices[vertex_idx].set_tangent(Vector3(tx * t_inv_len, ty * t_inv_len, tz * t_inv_len));
            };

            uint32_t interior_count = (width - 2) * (height - 2);
            if (interior_count > 0)
            {
                auto compute_interior = [&](uint32_t start, uint32_t end)
                {
                    for (uint32_t index = start; index < end; index++)
                    {
                        uint32_t interior_width = width - 2;
                        uint32_t i              = (index % interior_width) + 1;
                        uint32_t j              = (index / interior_width) + 1;
                        uint32_t vertex_idx     = j * width + i;

                        float h_left   = vertices[vertex_idx - 1].pos[1];
                        float h_right  = vertices[vertex_idx + 1].pos[1];
                        float h_bottom = vertices[vertex_idx - width].pos[1];
                        float h_top    = vertices[vertex_idx + width].pos[1];

                        write_normal(
                            vertex_idx,
                            (h_right - h_left) * inv_span_x,
                            (h_top - h_bottom) * inv_span_z
                        );
                    }
                };
                ThreadPool::ParallelLoop(compute_interior, interior_count);
            }

            uint32_t edge_count = 2 * width + 2 * (height - 2);
            auto compute_edges = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t edge_idx = start; edge_idx < end; edge_idx++)
                {
                    uint32_t i = 0;
                    uint32_t j = 0;
                    uint32_t perimeter = 2 * width + 2 * (height - 2);

                    if (edge_idx < width)
                    {
                        i = edge_idx;
                        j = 0;
                    }
                    else if (edge_idx < width + height - 1)
                    {
                        i = width - 1;
                        j = edge_idx - width + 1;
                    }
                    else if (edge_idx < 2 * width + height - 2)
                    {
                        i = 2 * width + height - 3 - edge_idx;
                        j = height - 1;
                    }
                    else
                    {
                        i = 0;
                        j = perimeter - edge_idx;
                    }

                    uint32_t index   = j * width + i;
                    uint32_t i_left  = (i > 0) ? i - 1 : i;
                    uint32_t i_right = (i < width - 1) ? i + 1 : i;
                    uint32_t j_bot   = (j > 0) ? j - 1 : j;
                    uint32_t j_top   = (j < height - 1) ? j + 1 : j;

                    float h_left  = vertices[j * width + i_left].pos[1];
                    float h_right = vertices[j * width + i_right].pos[1];
                    float h_bot   = vertices[j_bot * width + i].pos[1];
                    float h_top   = vertices[j_top * width + i].pos[1];

                    float span_x = ((i_right != i_left) ? static_cast<float>(i_right - i_left) : 1.0f) * cell_x;
                    float span_z = ((j_top != j_bot) ? static_cast<float>(j_top - j_bot) : 1.0f) * cell_z;

                    write_normal(
                        index,
                        (h_right - h_left) / span_x,
                        (h_top - h_bot) / span_z
                    );
                }
            };
            ThreadPool::ParallelLoop(compute_edges, edge_count);
        }

        void TerrainSystem::ApplyPerlinNoise(vector<Vector3>& positions, uint32_t width, uint32_t height, float level_sea, float amplitude, float frequency, uint32_t octaves, float persistence)
        {
            auto fade = [](float t) -> float { return t * t * t * (t * (t * 6 - 15) + 10); };
            auto lerp = [](float a, float b, float t) -> float { return a + t * (b - a); };
        
            // initialize permutation table and gradients
            vector<uint8_t> permutation(512);
            vector<Vector2> gradients(256);
            
            mt19937 gen(width * 4000037u + height * 53u + 22222u);
            uniform_real_distribution<float> dist(-1.0f, 1.0f);

            for (uint32_t i = 0; i < 256; ++i)
            {
                permutation[i] = static_cast<uint8_t>(i);
                Vector2 grad(dist(gen), dist(gen));
                gradients[i] = grad.Normalized();
            }

            for (uint32_t i = 255; i > 0; --i)
            {
                uniform_int_distribution<uint32_t> swap_dist(0, i);
                swap(permutation[i], permutation[swap_dist(gen)]);
            }
            
            for (uint32_t i = 0; i < 256; ++i)
                permutation[256 + i] = permutation[i];
        
            auto perlin_noise = [&](float x, float z) -> float
            {
                int X = static_cast<int>(floor(x)) & 255;
                int Z = static_cast<int>(floor(z)) & 255;
                x -= floor(x);
                z -= floor(z);
        
                float u = fade(x);
                float v = fade(z);
        
                int aa = permutation[permutation[X] + Z];
                int ab = permutation[permutation[X] + Z + 1];
                int ba = permutation[permutation[X + 1] + Z];
                int bb = permutation[permutation[X + 1] + Z + 1];
        
                float grad00 = gradients[aa & 255].x * x + gradients[aa & 255].y * z;
                float grad10 = gradients[ba & 255].x * (x - 1) + gradients[ba & 255].y * z;
                float grad01 = gradients[ab & 255].x * x + gradients[ab & 255].y * (z - 1);
                float grad11 = gradients[bb & 255].x * (x - 1) + gradients[bb & 255].y * (z - 1);
        
                return lerp(lerp(grad00, grad10, u), lerp(grad01, grad11, u), v);
            };
        
            // noise fades in above the water line, applying it to the sea bed would lift half of
            // it into new islands and applying it to the shore would break the coastline apart
            float shore_fade = max(amplitude * 4.0f, 1e-3f);

            // sampled in world metres, frequency is cycles per 25 m base cell so density 1 keeps the old look
            const float metres_per_reference_cell = 25.0f;
            const float world_frequency           = frequency / metres_per_reference_cell;

            auto apply_noise = [&](uint32_t start_index, uint32_t end_index)
            {
                for (uint32_t index = start_index; index < end_index; ++index)
                {
                    float above_water = positions[index].y - level_sea;
                    if (above_water <= 0.0f)
                    {
                        continue;
                    }

                    float scaled_x          = positions[index].x * world_frequency;
                    float scaled_z          = positions[index].z * world_frequency;
                    float noise_value       = 0.0f;
                    float current_amplitude = amplitude;
                    float current_frequency = 1.0f;
                    float max_amplitude     = 0.0f;
        
                    for (uint32_t octave = 0; octave < octaves; ++octave)
                    {
                        noise_value       += perlin_noise(scaled_x * current_frequency, scaled_z * current_frequency) * current_amplitude;
                        max_amplitude     += current_amplitude;
                        current_amplitude *= persistence;
                        current_frequency *= 2.0f;
                    }
        
                    float gate = clamp(above_water / shore_fade, 0.0f, 1.0f);
                    gate       = gate * gate * (3.0f - 2.0f * gate);

                    float shifted = positions[index].y + (noise_value / max_amplitude) * amplitude * gate;
                    positions[index].y = max(shifted, level_sea + 0.01f);
                }
            };
        
            ThreadPool::ParallelLoop(apply_noise, width * height);
        }
    

    TerrainGridMapping TerrainSystem::ComputeGridMapping(
        uint32_t dense_width,
        uint32_t dense_height,
        uint32_t density,
        uint32_t scale
    )
    {
        TerrainGridMapping mapping;
        uint32_t dens = max(density, 1u);
        uint32_t base_width  = (dense_width - 1) / dens + 1;
        uint32_t base_height = (dense_height - 1) / dens + 1;
        mapping.extent_x = static_cast<float>(base_width - 1) * static_cast<float>(scale);
        mapping.extent_z = static_cast<float>(base_height - 1) * static_cast<float>(scale);
        mapping.scale_x  = mapping.extent_x / static_cast<float>(dense_width - 1);
        mapping.scale_z  = mapping.extent_z / static_cast<float>(dense_height - 1);
        mapping.offset_x = mapping.extent_x / 2.0f;
        mapping.offset_z = mapping.extent_z / 2.0f;
        return mapping;
    }

    void TerrainSystem::CreateFlatHeightfield(
        vector<float>& height_data_out,
        vector<Vector3>& positions_out,
        uint32_t base_width,
        uint32_t base_height,
        uint32_t density,
        uint32_t scale,
        float sea_level
    )
    {
        density = max(density, 1u);
        base_width  = max(base_width, 2u);
        base_height = max(base_height, 2u);

        height_data_out.assign(base_width * base_height, sea_level);
        DensifyHeightMap(height_data_out, base_width, base_height, density);

        uint32_t dense_width  = density * (base_width - 1) + 1;
        uint32_t dense_height = density * (base_height - 1) + 1;
        GeneratePositions(positions_out, height_data_out, dense_width, dense_height, density, scale);
    }

    void TerrainSystem::SyncHeightDataFromPositions(
        vector<float>& height_data,
        const vector<Vector3>& positions
    )
    {
        height_data.resize(positions.size());
        auto copy = [&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                height_data[i] = positions[i].y;
            }
        };
        ThreadPool::ParallelLoop(copy, static_cast<uint32_t>(positions.size()));
    }

    float TerrainSystem::SampleHeight(
        const vector<Vector3>& positions,
        uint32_t width,
        uint32_t height,
        float world_x,
        float world_z,
        const TerrainGridMapping& mapping
    )
    {
        if (positions.empty() || width < 2 || height < 2)
        {
            return 0.0f;
        }

        float gx = (world_x + mapping.offset_x) / max(mapping.scale_x, epsilon);
        float gz = (world_z + mapping.offset_z) / max(mapping.scale_z, epsilon);
        gx       = clamp(gx, 0.0f, static_cast<float>(width - 1));
        gz       = clamp(gz, 0.0f, static_cast<float>(height - 1));
        int ix   = clamp(static_cast<int>(floor(gx)), 0, static_cast<int>(width) - 2);
        int iz   = clamp(static_cast<int>(floor(gz)), 0, static_cast<int>(height) - 2);
        float fx = clamp(gx - static_cast<float>(ix), 0.0f, 1.0f);
        float fz = clamp(gz - static_cast<float>(iz), 0.0f, 1.0f);

        float h00 = positions[static_cast<size_t>(iz) * width + ix].y;
        float h10 = positions[static_cast<size_t>(iz) * width + ix + 1].y;
        float h01 = positions[static_cast<size_t>(iz + 1) * width + ix].y;
        float h11 = positions[static_cast<size_t>(iz + 1) * width + ix + 1].y;

        return terrain_placement::triangle_height(h00, h10, h01, h11, fx, fz);
    }

    Vector3 TerrainSystem::SampleNormal(
        const vector<Vector3>& positions,
        uint32_t width,
        uint32_t height,
        float world_x,
        float world_z,
        const TerrainGridMapping& mapping
    )
    {
        if (positions.empty() || width < 2 || height < 2)
        {
            return Vector3::Up;
        }

        const float step_x = max(mapping.scale_x, epsilon);
        const float step_z = max(mapping.scale_z, epsilon);

        // Clamped edge samples have a shorter baseline; dividing by two cells halves the slope.
        const float left   = clamp(world_x - step_x, -mapping.offset_x, -mapping.offset_x + (width - 1) * step_x);
        const float right  = clamp(world_x + step_x, -mapping.offset_x, -mapping.offset_x + (width - 1) * step_x);
        const float bottom = clamp(world_z - step_z, -mapping.offset_z, -mapping.offset_z + (height - 1) * step_z);
        const float top    = clamp(world_z + step_z, -mapping.offset_z, -mapping.offset_z + (height - 1) * step_z);

        const float h_left = SampleHeight(
            positions, width, height, world_x - step_x, world_z, mapping
        );
        const float h_right = SampleHeight(
            positions, width, height, world_x + step_x, world_z, mapping
        );
        const float h_bottom = SampleHeight(
            positions, width, height, world_x, world_z - step_z, mapping
        );
        const float h_top = SampleHeight(
            positions, width, height, world_x, world_z + step_z, mapping
        );

        const float dh_dx = (h_right - h_left) / max(right - left, epsilon);
        const float dh_dz = (h_top - h_bottom) / max(top - bottom, epsilon);

        Vector3 normal(-dh_dx, 1.0f, -dh_dz);
        if (normal.LengthSquared() < epsilon)
        {
            return Vector3::Up;
        }

        normal.Normalize();
        return normal;
    }

    bool TerrainSystem::RaycastHeightfield(
        const Ray& ray,
        const vector<Vector3>& positions,
        uint32_t width,
        uint32_t height,
        const TerrainGridMapping& mapping,
        Vector3& hit_out,
        float max_distance
    )
    {
        if (positions.empty() || width < 2 || height < 2)
        {
            return false;
        }

        Vector3 direction = ray.GetDirection();
        if (direction.LengthSquared() < epsilon)
        {
            return false;
        }
        direction.Normalize();

        const float step = max(mapping.scale_x, mapping.scale_z) * 0.5f;
        float t = 0.0f;
        bool was_above = true;

        while (t <= max_distance)
        {
            Vector3 p = ray.GetStart() + direction * t;
            float h = SampleHeight(positions, width, height, p.x, p.z, mapping);
            bool above = p.y >= h;

            if (was_above && !above)
            {
                float t0 = max(0.0f, t - step);
                float t1 = t;
                for (int i = 0; i < 8; i++)
                {
                    float tm = (t0 + t1) * 0.5f;
                    Vector3 pm = ray.GetStart() + direction * tm;
                    float hm = SampleHeight(positions, width, height, pm.x, pm.z, mapping);
                    if (pm.y >= hm)
                    {
                        t0 = tm;
                    }
                    else
                    {
                        t1 = tm;
                    }
                }
                hit_out = ray.GetStart() + direction * t1;
                hit_out.y = SampleHeight(positions, width, height, hit_out.x, hit_out.z, mapping);
                return true;
            }

            was_above = above;
            t += step;
        }

        return false;
    }

    bool TerrainBrush::LoadStamp(const string& path)
    {
        const auto format = FreeImage_GetFileType(path.c_str(), 0);
        if (format == FIF_UNKNOWN || !FreeImage_FIFSupportsReading(format)) return false;
        using Bitmap = unique_ptr<FIBITMAP, decltype(&FreeImage_Unload)>;
        Bitmap source(FreeImage_Load(format, path.c_str()), FreeImage_Unload);
        if (!source) return false;
        Bitmap gray(FreeImage_ConvertToGreyscale(source.get()), FreeImage_Unload);
        if (!gray) return false;
        constexpr int size = stamp_size;
        Bitmap scaled(FreeImage_Rescale(gray.get(), size, size, FILTER_BILINEAR), FreeImage_Unload);
        if (!scaled) return false;
        auto pixels = make_shared<vector<uint8_t>>(size * size);
        for (int y = 0; y < size; ++y)
            memcpy(pixels->data() + y * size, FreeImage_GetScanLine(scaled.get(), size - 1 - y), size);
        stamp = pixels;
        tip = TerrainBrushTip::Imported;
        return true;
    }

    float TerrainBrush::Weight(float dx, float dz) const
    {
        const float distance = sqrtf(dx * dx + dz * dz);
        const float edge = brush_falloff_weight(distance, radius, falloff);
        if (edge <= 0.0f || tip == TerrainBrushTip::Round)
            return edge;

        if (tip == TerrainBrushTip::Ring)
            return edge * max(0.0f, 1.0f - fabsf(distance / radius - 0.65f) / 0.35f);

        const float angle = rotation * deg_to_rad;
        const float u = (dx * cosf(angle) + dz * sinf(angle)) / radius;
        if (tip == TerrainBrushTip::Ridge)
            return edge * max(0.0f, 1.0f - fabsf(u) * 3.0f);

        if (!stamp || stamp->size() != stamp_size * stamp_size)
            return 0.0f;
        const float v = (dz * cosf(angle) - dx * sinf(angle)) / radius;
        const float x = clamp(u * 0.5f + 0.5f, 0.0f, 1.0f) * (stamp_size - 1);
        const float z = clamp(v * 0.5f + 0.5f, 0.0f, 1.0f) * (stamp_size - 1);
        const int x0 = static_cast<int>(x), z0 = static_cast<int>(z);
        const int x1 = min(x0 + 1, stamp_size - 1), z1 = min(z0 + 1, stamp_size - 1);
        const auto& pixels = *stamp;
        const float a = lerp(float(pixels[z0 * stamp_size + x0]), float(pixels[z0 * stamp_size + x1]), x - x0);
        const float b = lerp(float(pixels[z1 * stamp_size + x0]), float(pixels[z1 * stamp_size + x1]), x - x0);
        return edge * lerp(a, b, z - z0) / 255.0f;
    }

    void TerrainSystem::ApplyBrush(
        vector<Vector3>& positions,
        vector<float>* height_data,
        uint32_t width,
        uint32_t height,
        const TerrainGridMapping& mapping,
        const Vector3& world_center,
        const TerrainBrush& brush,
        const TerrainSculptLayer* sculpt
    )
    {
        if (positions.empty() || width < 2 || height < 2 || brush.radius <= 0.0f)
        {
            return;
        }

        float gx = (world_center.x + mapping.offset_x) / mapping.scale_x;
        float gz = (world_center.z + mapping.offset_z) / mapping.scale_z;
        int radius_cells_x = static_cast<int>(ceil(brush.radius / max(mapping.scale_x, 0.001f))) + 1;
        int radius_cells_z = static_cast<int>(ceil(brush.radius / max(mapping.scale_z, 0.001f))) + 1;
        int cx = static_cast<int>(floor(gx));
        int cz = static_cast<int>(floor(gz));
        int x0 = max(0, cx - radius_cells_x);
        int z0 = max(0, cz - radius_cells_z);
        int x1 = min(static_cast<int>(width) - 1, cx + radius_cells_x);
        int z1 = min(static_cast<int>(height) - 1, cz + radius_cells_z);

        // smoothing reads neighbours that this same pass may already have written, so it samples a
        // copy, only the brush rect plus a one cell ring, not the whole grid per stroke
        vector<float> smooth_src;
        const int src_x0    = max(x0 - 1, 0);
        const int src_z0    = max(z0 - 1, 0);
        const int src_x1    = min(x1 + 1, static_cast<int>(width) - 1);
        const int src_z1    = min(z1 + 1, static_cast<int>(height) - 1);
        const int src_width = src_x1 - src_x0 + 1;
        if (brush.mode == TerrainBrushMode::Smooth)
        {
            smooth_src.resize(static_cast<size_t>(src_width) * (src_z1 - src_z0 + 1));
            for (int z = src_z0; z <= src_z1; z++)
            {
                for (int x = src_x0; x <= src_x1; x++)
                {
                    smooth_src[static_cast<size_t>(z - src_z0) * src_width + (x - src_x0)] =
                        positions[static_cast<size_t>(z) * width + x].y;
                }
            }
        }

        for (int z = z0; z <= z1; z++)
        {
            for (int x = x0; x <= x1; x++)
            {
                size_t idx = static_cast<size_t>(z) * width + x;
                Vector3& pos = positions[idx];
                float dx = pos.x - world_center.x;
                float dz = pos.z - world_center.z;
                float weight = brush.Weight(dx, dz);
                if (weight <= 0.0f)
                {
                    continue;
                }

                float delta = brush.strength * weight;

                if (brush.mode == TerrainBrushMode::Raise)
                {
                    pos.y += delta;
                }
                else if (brush.mode == TerrainBrushMode::Lower)
                {
                    pos.y -= delta;
                }
                else if (brush.mode == TerrainBrushMode::Noise)
                {
                    const float scale = max(brush.noise_scale, 0.01f);
                    pos.y += delta * (2.0f * erosion_fbm(pos.x / scale, pos.z / scale, 1147u, 3u) - 1.0f);
                }
                else if (brush.mode == TerrainBrushMode::Restore && sculpt)
                {
                    pos.y -= sculpt->GetCell(x, z) * clamp(delta / 10.0f, 0.0f, 1.0f);
                }
                else if (brush.mode == TerrainBrushMode::Flatten || brush.mode == TerrainBrushMode::Terrace)
                {
                    const float step = max(brush.terrace_step, 0.01f);
                    const float target = brush.mode == TerrainBrushMode::Terrace ? roundf(pos.y / step) * step : brush.target_height;
                    pos.y = lerp(pos.y, target, clamp(weight * (brush.strength / 10.0f), 0.0f, 1.0f));
                }
                else if (brush.mode == TerrainBrushMode::Smooth)
                {
                    float sum = 0.0f;
                    uint32_t count = 0;
                    for (int nz = -1; nz <= 1; nz++)
                    {
                        for (int nx = -1; nx <= 1; nx++)
                        {
                            int sx = x + nx;
                            int sz = z + nz;
                            if (sx >= src_x0 && sx <= src_x1 && sz >= src_z0 && sz <= src_z1)
                            {
                                sum += smooth_src[static_cast<size_t>(sz - src_z0) * src_width + (sx - src_x0)];
                                count++;
                            }
                        }
                    }
                    if (count > 0)
                    {
                        float avg = sum / static_cast<float>(count);
                        pos.y = lerp(pos.y, avg, clamp(weight * (brush.strength / 10.0f), 0.0f, 1.0f));
                    }
                }

                if (height_data && idx < height_data->size())
                {
                    (*height_data)[idx] = pos.y;
                }
            }
        }
    }

    bool TerrainSystem::ApplyHeightEdit(
        vector<Vector3>& positions,
        vector<float>* height_data,
        uint32_t width,
        uint32_t height,
        const TerrainHeightEdit& edit,
        const float* weights,
        uint32_t x0,
        uint32_t z0,
        uint32_t x1,
        uint32_t z1
    )
    {
        if (positions.empty() || width < 2 || height < 2)
        {
            return false;
        }

        const uint32_t x_end = min(x1, width);
        const uint32_t z_end = min(z1, height);
        const uint32_t x_start = min(x0, x_end);
        const uint32_t z_start = min(z0, z_end);
        if (x_end <= x_start || z_end <= z_start)
        {
            return false;
        }

        atomic<uint32_t> changed{0};
        auto apply = [&](uint32_t start, uint32_t end)
        {
            for (uint32_t row = start; row < end; row++)
            {
                const uint32_t z = z_start + row;
                for (uint32_t x = x_start; x < x_end; x++)
                {
                    const uint32_t i = z * width + x;
                    if (i >= positions.size())
                    {
                        continue;
                    }

                    float w = weights ? weights[i] : 1.0f;
                    if (w <= 1e-4f)
                    {
                        continue;
                    }

                    w = clamp(w, 0.0f, 1.0f);
                    const float original = positions[i].y;
                    float h = original;

                    if (edit.op == TerrainEditOp::Add)
                    {
                        h = original + edit.amount * w;
                    }
                    else if (edit.op == TerrainEditOp::Set)
                    {
                        h = lerp(original, edit.target, w);
                    }
                    else if (edit.op == TerrainEditOp::LowerTo)
                    {
                        h = min(original, lerp(original, edit.target, w));
                    }
                    else if (edit.op == TerrainEditOp::RaiseTo)
                    {
                        h = max(original, lerp(original, edit.target, w));
                    }

                    if (fabsf(h - original) > 0.01f)
                    {
                        changed.fetch_add(1, memory_order_relaxed);
                    }

                    positions[i].y = h;
                    if (height_data && i < height_data->size())
                    {
                        (*height_data)[i] = h;
                    }
                }
            }
        };
        ThreadPool::ParallelLoop(apply, z_end - z_start);

        return changed.load(memory_order_relaxed) > 0;
    }

    namespace
    {
        void chamfer_distance(
            vector<float>& dist,
            const vector<uint8_t>& seed,
            uint32_t width,
            uint32_t height,
            float cell_x,
            float cell_z
        )
        {
            const uint32_t count = width * height;
            const float inf      = 1.0e8f;
            const float diag     = sqrtf(cell_x * cell_x + cell_z * cell_z);
            dist.assign(count, inf);

            for (uint32_t i = 0; i < count; i++)
            {
                if (seed[i])
                {
                    dist[i] = 0.0f;
                }
            }

            auto relax = [&](uint32_t x, uint32_t z, int nx, int nz, float step)
            {
                int rx = static_cast<int>(x) + nx;
                int rz = static_cast<int>(z) + nz;
                if (rx < 0 || rz < 0 ||
                    rx >= static_cast<int>(width) ||
                    rz >= static_cast<int>(height))
                {
                    return;
                }

                uint32_t src = static_cast<uint32_t>(rz) * width +
                    static_cast<uint32_t>(rx);
                uint32_t dst = z * width + x;
                dist[dst] = min(dist[dst], dist[src] + step);
            };

            for (uint32_t z = 0; z < height; z++)
            {
                for (uint32_t x = 0; x < width; x++)
                {
                    relax(x, z, -1,  0, cell_x);
                    relax(x, z,  0, -1, cell_z);
                    relax(x, z, -1, -1, diag);
                    relax(x, z,  1, -1, diag);
                }
            }

            for (int z = static_cast<int>(height) - 1; z >= 0; z--)
            {
                for (int x = static_cast<int>(width) - 1; x >= 0; x--)
                {
                    uint32_t ux = static_cast<uint32_t>(x);
                    uint32_t uz = static_cast<uint32_t>(z);
                    relax(ux, uz,  1,  0, cell_x);
                    relax(ux, uz,  0,  1, cell_z);
                    relax(ux, uz,  1,  1, diag);
                    relax(ux, uz, -1,  1, diag);
                }
            }
        }

        void flood_ocean_from_border(
            vector<uint8_t>& is_ocean,
            const vector<uint8_t>& is_land,
            uint32_t width,
            uint32_t height
        )
        {
            const uint32_t count = width * height;
            is_ocean.assign(count, 0);
            queue<uint32_t> pending;

            auto try_seed = [&](uint32_t x, uint32_t z)
            {
                uint32_t i = z * width + x;
                if (is_land[i] || is_ocean[i])
                {
                    return;
                }

                is_ocean[i] = 1;
                pending.push(i);
            };

            for (uint32_t x = 0; x < width; x++)
            {
                try_seed(x, 0);
                try_seed(x, height - 1);
            }
            for (uint32_t z = 1; z + 1 < height; z++)
            {
                try_seed(0, z);
                try_seed(width - 1, z);
            }

            const int nx[4] = { 1, -1, 0, 0 };
            const int nz[4] = { 0, 0, 1, -1 };
            while (!pending.empty())
            {
                uint32_t i = pending.front();
                pending.pop();
                uint32_t x = i % width;
                uint32_t z = i / width;
                for (uint32_t n = 0; n < 4; n++)
                {
                    int rx = static_cast<int>(x) + nx[n];
                    int rz = static_cast<int>(z) + nz[n];
                    if (rx < 0 || rz < 0 ||
                        rx >= static_cast<int>(width) ||
                        rz >= static_cast<int>(height))
                    {
                        continue;
                    }

                    uint32_t ni = static_cast<uint32_t>(rz) * width +
                        static_cast<uint32_t>(rx);
                    if (is_land[ni] || is_ocean[ni])
                    {
                        continue;
                    }

                    is_ocean[ni] = 1;
                    pending.push(ni);
                }
            }
        }
    }

    bool TerrainSystem::ApplyCoastalProfile(
        vector<Vector3>& positions,
        vector<float>* height_data,
        uint32_t width,
        uint32_t height,
        const TerrainGridMapping& mapping,
        float sea_level,
        float freeboard,
        float beach_width
    )
    {
        const uint32_t count = width * height;
        if (positions.size() < count || width < 3 || height < 3)
        {
            return false;
        }

        freeboard   = max(freeboard, 0.4f);
        beach_width = max(beach_width, mapping.scale_x * 2.0f);

        const float cell_x = max(mapping.scale_x, 0.001f);
        const float cell_z = max(mapping.scale_z, 0.001f);
        const float wet    = sea_level + 0.05f;
        const float lip    = 0.12f;

        vector<uint8_t> is_land(count, 0);
        for (uint32_t i = 0; i < count; i++)
        {
            is_land[i] = positions[i].y > wet ? 1 : 0;
        }

        vector<uint8_t> is_ocean;
        flood_ocean_from_border(is_ocean, is_land, width, height);

        // interior puddles become land, the coastline itself is not grown
        for (uint32_t i = 0; i < count; i++)
        {
            if (!is_ocean[i])
            {
                is_land[i] = 1;
            }
        }

        vector<float> dist_ocean;
        chamfer_distance(dist_ocean, is_ocean, width, height, cell_x, cell_z);

        atomic<uint32_t> changed{0};
        auto sculpt = [&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                float original = positions[i].y;
                float h        = original;

                if (is_land[i])
                {
                    float t = clamp(dist_ocean[i] / beach_width, 0.0f, 1.0f);
                    t = t * t * (3.0f - 2.0f * t);
                    float beach_y = lerp(sea_level + lip, sea_level + freeboard, t);
                    h = max(original, beach_y);
                }

                if (abs(h - original) > 0.01f)
                {
                    changed.fetch_add(1, memory_order_relaxed);
                }

                positions[i].y = h;
                if (height_data && i < height_data->size())
                {
                    (*height_data)[i] = h;
                }
            }
        };
        ThreadPool::ParallelLoop(sculpt, count);

        return changed.load(memory_order_relaxed) > 0;
    }

    void TerrainSystem::ApplyIslandShore(
        vector<Vector3>& positions,
        vector<float>* height_data,
        uint32_t width,
        uint32_t height,
        const TerrainGridMapping& mapping,
        float shore_width,
        float edge_height_local
    )
    {
        if (positions.empty() || width < 2 || height < 2 || shore_width <= 0.0f)
        {
            return;
        }

        const float cell_x = max(mapping.scale_x, 0.001f);
        const float cell_z = max(mapping.scale_z, 0.001f);

        auto bend = [&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                const uint32_t x = i % width;
                const uint32_t z = i / width;

                // meters to nearest map border
                const float dist_x = static_cast<float>(min(x, width - 1 - x)) * cell_x;
                const float dist_z = static_cast<float>(min(z, height - 1 - z)) * cell_z;
                const float dist_edge = min(dist_x, dist_z);

                if (dist_edge >= shore_width)
                {
                    continue;
                }

                // 0 at border, 1 inland past shore_width
                float t = dist_edge / shore_width;
                t = t * t * (3.0f - 2.0f * t);

                positions[i].y = lerp(edge_height_local, positions[i].y, t);

                if (height_data && i < height_data->size())
                {
                    (*height_data)[i] = positions[i].y;
                }
            }
        };
        ThreadPool::ParallelLoop(bend, static_cast<uint32_t>(positions.size()));
    }

    namespace
    {
        // percentile stretch, raw geomorphometry outputs are heavy tailed and unusable without it
        // a plain min/max normalize gets destroyed by a single outlier cell
        void autolevel(vector<float>& values, float percentile_low = 0.02f, float percentile_high = 0.98f)
        {
            if (values.empty())
            {
                return;
            }

            // two partial selections instead of a full sort, same percentiles at a fraction of the cost
            vector<float> scratch = values;
            const size_t last     = scratch.size() - 1;
            const size_t rank_low = static_cast<size_t>(percentile_low * static_cast<float>(last));
            size_t rank_high      = static_cast<size_t>(percentile_high * static_cast<float>(last));
            rank_high             = max(rank_high, rank_low);

            nth_element(scratch.begin(), scratch.begin() + rank_low, scratch.end());
            const float low = scratch[rank_low];

            // everything left of rank_low is already at or below it, so only the tail is searched
            nth_element(scratch.begin() + rank_low, scratch.begin() + rank_high, scratch.end());
            const float high  = scratch[rank_high];
            const float range = max(high - low, 1e-6f);

            auto stretch = [&values, low, range](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    values[i] = clamp((values[i] - low) / range, 0.0f, 1.0f);
                }
            };
            ThreadPool::ParallelLoop(stretch, static_cast<uint32_t>(values.size()));
        }

        // signed stretch around zero, keeps the sign meaningful and maps zero onto 0.5
        void autolevel_signed(vector<float>& values, float percentile = 0.98f)
        {
            if (values.empty())
            {
                return;
            }

            vector<float> magnitudes(values.size());
            for (size_t i = 0; i < values.size(); i++)
            {
                magnitudes[i] = fabsf(values[i]);
            }
            const size_t rank = static_cast<size_t>(percentile * static_cast<float>(magnitudes.size() - 1));
            nth_element(magnitudes.begin(), magnitudes.begin() + rank, magnitudes.end());

            const float scale = max(magnitudes[rank], 1e-6f);

            auto stretch = [&values, scale](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    values[i] = clamp(values[i] / scale, -1.0f, 1.0f) * 0.5f + 0.5f;
                }
            };
            ThreadPool::ParallelLoop(stretch, static_cast<uint32_t>(values.size()));
        }

        float sample_grid(const vector<float>& grid, uint32_t width, uint32_t height, int32_t x, int32_t z)
        {
            x = clamp(x, 0, static_cast<int32_t>(width) - 1);
            z = clamp(z, 0, static_cast<int32_t>(height) - 1);
            return grid[static_cast<size_t>(z) * width + x];
        }

        float sample_bilinear(const float* grid, uint32_t width, uint32_t height, float x, float z)
        {
            x = clamp(x, 0.0f, static_cast<float>(width) - 1.0f);
            z = clamp(z, 0.0f, static_cast<float>(height) - 1.0f);
            const int32_t x0 = static_cast<int32_t>(floorf(x));
            const int32_t z0 = static_cast<int32_t>(floorf(z));
            const int32_t x1 = min(x0 + 1, static_cast<int32_t>(width) - 1);
            const int32_t z1 = min(z0 + 1, static_cast<int32_t>(height) - 1);
            const float tx = x - static_cast<float>(x0);
            const float tz = z - static_cast<float>(z0);
            const float a = grid[static_cast<size_t>(z0) * width + x0];
            const float b = grid[static_cast<size_t>(z0) * width + x1];
            const float c = grid[static_cast<size_t>(z1) * width + x0];
            const float d = grid[static_cast<size_t>(z1) * width + x1];
            return lerp(lerp(a, b, tx), lerp(c, d, tx), tz);
        }

        Vector3 sample_position_bilinear(
            const vector<Vector3>& positions,
            uint32_t width,
            uint32_t height,
            float x,
            float z
        )
        {
            x = clamp(x, 0.0f, static_cast<float>(width) - 1.0f);
            z = clamp(z, 0.0f, static_cast<float>(height) - 1.0f);
            const int32_t x0 = static_cast<int32_t>(floorf(x));
            const int32_t z0 = static_cast<int32_t>(floorf(z));
            const int32_t x1 = min(x0 + 1, static_cast<int32_t>(width) - 1);
            const int32_t z1 = min(z0 + 1, static_cast<int32_t>(height) - 1);
            const float tx = x - static_cast<float>(x0);
            const float tz = z - static_cast<float>(z0);
            const Vector3 a = positions[static_cast<size_t>(z0) * width + x0];
            const Vector3 b = positions[static_cast<size_t>(z0) * width + x1];
            const Vector3 c = positions[static_cast<size_t>(z1) * width + x0];
            const Vector3 d = positions[static_cast<size_t>(z1) * width + x1];
            return Vector3::Lerp(Vector3::Lerp(a, b, tx), Vector3::Lerp(c, d, tx), tz);
        }

        // box downsample of an arbitrary source grid onto the analysis grid
        void resample_grid(
            vector<float>& destination,
            uint32_t destination_width,
            uint32_t destination_height,
            const vector<float>& source,
            uint32_t source_width,
            uint32_t source_height
        )
        {
            destination.resize(static_cast<size_t>(destination_width) * destination_height);

            const float step_x = static_cast<float>(source_width)  / static_cast<float>(destination_width);
            const float step_z = static_cast<float>(source_height) / static_cast<float>(destination_height);

            auto fill = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    const uint32_t dx = index % destination_width;
                    const uint32_t dz = index / destination_width;

                    const int32_t x0 = static_cast<int32_t>(static_cast<float>(dx)        * step_x);
                    const int32_t x1 = max(static_cast<int32_t>(static_cast<float>(dx + 1) * step_x), x0 + 1);
                    const int32_t z0 = static_cast<int32_t>(static_cast<float>(dz)        * step_z);
                    const int32_t z1 = max(static_cast<int32_t>(static_cast<float>(dz + 1) * step_z), z0 + 1);

                    float sum   = 0.0f;
                    float count = 0.0f;
                    for (int32_t z = z0; z < z1; z++)
                    {
                        for (int32_t x = x0; x < x1; x++)
                        {
                            sum   += sample_grid(source, source_width, source_height, x, z);
                            count += 1.0f;
                        }
                    }

                    destination[index] = sum / max(count, 1.0f);
                }
            };
            ThreadPool::ParallelLoop(fill, destination_width * destination_height);
        }

        // priority flood sink fill, barnes 2014, so flow routing never dead ends in a pit
        // without this every closed depression eats the flow accumulation that should have
        // continued downstream and the river network breaks into disconnected fragments
        void fill_sinks(vector<float>& heights, uint32_t width, uint32_t height, float epsilon_slope)
        {
            const size_t cell_count = static_cast<size_t>(width) * height;
            vector<float> filled(cell_count, numeric_limits<float>::max());
            vector<uint8_t> closed(cell_count, 0);

            struct node
            {
                float value;
                uint32_t index;
                bool operator<(const node& other) const { return value > other.value; } // min heap
            };
            priority_queue<node> open;

            for (uint32_t x = 0; x < width; x++)
            {
                const uint32_t top    = x;
                const uint32_t bottom = (height - 1) * width + x;
                filled[top]           = heights[top];
                filled[bottom]        = heights[bottom];
                open.push({ heights[top], top });
                open.push({ heights[bottom], bottom });
            }
            for (uint32_t z = 1; z < height - 1; z++)
            {
                const uint32_t left  = z * width;
                const uint32_t right = z * width + width - 1;
                filled[left]         = heights[left];
                filled[right]        = heights[right];
                open.push({ heights[left], left });
                open.push({ heights[right], right });
            }

            const int32_t neighbor_x[8] = { -1, 0, 1, -1, 1, -1, 0, 1 };
            const int32_t neighbor_z[8] = { -1, -1, -1, 0, 0, 1, 1, 1 };

            while (!open.empty())
            {
                const node current = open.top();
                open.pop();

                if (closed[current.index])
                {
                    continue;
                }
                closed[current.index] = 1;

                const int32_t cx = static_cast<int32_t>(current.index % width);
                const int32_t cz = static_cast<int32_t>(current.index / width);

                for (uint32_t n = 0; n < 8; n++)
                {
                    const int32_t nx = cx + neighbor_x[n];
                    const int32_t nz = cz + neighbor_z[n];
                    if (nx < 0 || nz < 0 || nx >= static_cast<int32_t>(width) || nz >= static_cast<int32_t>(height))
                    {
                        continue;
                    }

                    const uint32_t neighbor_index = static_cast<uint32_t>(nz) * width + static_cast<uint32_t>(nx);
                    if (closed[neighbor_index])
                    {
                        continue;
                    }

                    // the epsilon keeps a gradient across the filled surface so routing still drains
                    // a cell already queued from a lower donor must never be raised by a higher one
                    const float raised = max(heights[neighbor_index], filled[current.index] + epsilon_slope);
                    if (raised < filled[neighbor_index])
                    {
                        filled[neighbor_index] = raised;
                        open.push({ raised, neighbor_index });
                    }
                }
            }

            for (size_t i = 0; i < cell_count; i++)
            {
                heights[i] = filled[i] == numeric_limits<float>::max() ? heights[i] : filled[i];
            }
        }

        // analysis grid extents, both axes are downsampled by the same factor so the aspect survives
        void analysis_extents(
            uint32_t width,
            uint32_t height,
            uint32_t resolution_max,
            uint32_t& analysis_width,
            uint32_t& analysis_height
        )
        {
            const uint32_t cap = max(resolution_max, 64u);
            const float factor = max(static_cast<float>(max(width, height)) / static_cast<float>(cap), 1.0f);

            analysis_width  = static_cast<uint32_t>(static_cast<float>(width)  / factor + 0.5f);
            analysis_height = static_cast<uint32_t>(static_cast<float>(height) / factor + 0.5f);
            analysis_width  = clamp(analysis_width,  8u, width);
            analysis_height = clamp(analysis_height, 8u, height);
        }

        // metres per analysis cell on each axis, taken from the dense grid spacing
        void analysis_cell_size(
            const vector<Vector3>& positions,
            uint32_t width,
            uint32_t height,
            uint32_t analysis_width,
            uint32_t analysis_height,
            float& cell_x,
            float& cell_z
        )
        {
            float dense_x = fabsf(positions[1].x - positions[0].x);
            float dense_z = fabsf(positions[static_cast<size_t>(width)].z - positions[0].z);
            if (dense_x < 1e-4f)
            {
                dense_x = 1.0f;
            }
            if (dense_z < 1e-4f)
            {
                dense_z = dense_x;
            }

            cell_x = dense_x * (static_cast<float>(width)  / static_cast<float>(analysis_width));
            cell_z = dense_z * (static_cast<float>(height) / static_cast<float>(analysis_height));
        }

        // multiple flow direction accumulation, freeman 1991, weights proportional to (tan beta)^p
        // single direction d8 produces one pixel wide rivers that look like scratches, mfd spreads
        // the flow into the broad wet bands that vegetation actually follows
        void accumulate_flow(
            vector<float>& accumulation,
            const vector<float>& heights,
            uint32_t width,
            uint32_t height,
            float cell_x,
            float cell_z
        )
        {
            const size_t cell_count = static_cast<size_t>(width) * height;
            accumulation.assign(cell_count, 1.0f);

            // process cells from high to low so every donor is resolved before its receivers
            vector<uint32_t> order(cell_count);
            for (uint32_t i = 0; i < cell_count; i++)
            {
                order[i] = i;
            }
            sort(order.begin(), order.end(), [&heights](uint32_t a, uint32_t b) { return heights[a] > heights[b]; });

            const int32_t neighbor_x[8]  = { -1, 0, 1, -1, 1, -1, 0, 1 };
            const int32_t neighbor_z[8]  = { -1, -1, -1, 0, 0, 1, 1, 1 };
            const float   diagonal       = sqrtf(cell_x * cell_x + cell_z * cell_z);
            const float   distances[8]   = { diagonal, cell_z, diagonal, cell_x, cell_x, diagonal, cell_z, diagonal };
            const float   exponent       = 1.1f;

            float weights[8];
            for (uint32_t o = 0; o < cell_count; o++)
            {
                const uint32_t index = order[o];
                const int32_t cx     = static_cast<int32_t>(index % width);
                const int32_t cz     = static_cast<int32_t>(index / width);
                const float   center = heights[index];

                float weight_total = 0.0f;
                for (uint32_t n = 0; n < 8; n++)
                {
                    weights[n]       = 0.0f;
                    const int32_t nx = cx + neighbor_x[n];
                    const int32_t nz = cz + neighbor_z[n];
                    if (nx < 0 || nz < 0 || nx >= static_cast<int32_t>(width) || nz >= static_cast<int32_t>(height))
                    {
                        continue;
                    }

                    const float drop = center - heights[static_cast<size_t>(nz) * width + static_cast<size_t>(nx)];
                    if (drop <= 0.0f)
                    {
                        continue;
                    }

                    weights[n]    = powf(drop / distances[n], exponent);
                    weight_total += weights[n];
                }

                if (weight_total <= 0.0f)
                {
                    continue;
                }

                const float share = accumulation[index] / weight_total;
                for (uint32_t n = 0; n < 8; n++)
                {
                    if (weights[n] <= 0.0f)
                    {
                        continue;
                    }

                    const uint32_t neighbor_index = static_cast<uint32_t>(cz + neighbor_z[n]) * width + static_cast<uint32_t>(cx + neighbor_x[n]);
                    accumulation[neighbor_index] += weights[n] * share;
                }
            }
        }

        void compute_flow_wetness(
            vector<float>& flow_out,
            const vector<float>& heights,
            uint32_t width,
            uint32_t height,
            float cell_x,
            float cell_z
        )
        {
            // scalar stand in where the formula wants one cell length, geometric mean of the two axes
            const float cell_mean = sqrtf(cell_x * cell_z);

            vector<float> drained = heights;
            fill_sinks(drained, width, height, cell_mean * 1e-4f);

            vector<float> accumulation;
            accumulate_flow(accumulation, drained, width, height, cell_x, cell_z);

            const uint32_t cell_count = width * height;
            flow_out.resize(cell_count);
            auto to_wetness = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    const int32_t x = static_cast<int32_t>(index % width);
                    const int32_t z = static_cast<int32_t>(index / width);

                    const float dx = (sample_grid(heights, width, height, x + 1, z) -
                                      sample_grid(heights, width, height, x - 1, z)) / (2.0f * cell_x);
                    const float dz = (sample_grid(heights, width, height, x, z + 1) -
                                      sample_grid(heights, width, height, x, z - 1)) / (2.0f * cell_z);

                    const float tan_beta = max(sqrtf(dx * dx + dz * dz), 0.01f);

                    // drained area over contour length, cell area divided by one mean cell length
                    const float alpha = max(accumulation[index], 1.0f) * cell_mean;

                    flow_out[index] = logf(alpha / tan_beta);
                }
            };
            ThreadPool::ParallelLoop(to_wetness, cell_count);
            autolevel(flow_out, 0.05f, 0.995f);
        }

        // log drainage area, pinched so only the actual streams survive
        void compute_channel_mask(
            vector<float>& channel_out,
            const vector<float>& heights,
            uint32_t width,
            uint32_t height,
            float cell_x,
            float cell_z
        )
        {
            vector<float> drained = heights;
            fill_sinks(drained, width, height, sqrtf(cell_x * cell_z) * 1e-4f);

            vector<float> accumulation;
            accumulate_flow(accumulation, drained, width, height, cell_x, cell_z);

            const uint32_t cell_count = width * height;
            channel_out.resize(cell_count);
            auto to_log = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    channel_out[index] = logf(max(accumulation[index], 1.0f));
                }
            };
            ThreadPool::ParallelLoop(to_log, cell_count);
            autolevel(channel_out, 0.80f, 0.997f);
        }

        // horizon angle in one compass direction, exponential stepping so a handful of samples
        // still reach across the whole map
        float horizon_angle(
            const vector<float>& heights,
            uint32_t width,
            uint32_t height,
            int32_t x,
            int32_t z,
            float direction_x,
            float direction_z,
            float cell_x,
            float cell_z,
            uint32_t steps
        )
        {
            const float center = heights[static_cast<size_t>(z) * width + x];
            float best         = 0.0f;
            float distance     = 1.0f;

            // metres covered by one grid step along this direction
            const float step_x = direction_x * cell_x;
            const float step_z = direction_z * cell_z;
            const float metres_per_step = max(sqrtf(step_x * step_x + step_z * step_z), 1e-4f);

            for (uint32_t step = 0; step < steps; step++)
            {
                const int32_t sx = x + static_cast<int32_t>(direction_x * distance);
                const int32_t sz = z + static_cast<int32_t>(direction_z * distance);
                if (sx < 0 || sz < 0 || sx >= static_cast<int32_t>(width) || sz >= static_cast<int32_t>(height))
                {
                    break;
                }

                const float rise = heights[static_cast<size_t>(sz) * width + sx] - center;
                if (rise > 0.0f)
                {
                    best = max(best, rise / (distance * metres_per_step));
                }

                distance *= 1.42f;
            }

            return atanf(best);
        }
    }

    void TerrainSystem::ComputeAnalysisMaps(
        TerrainAnalysisMaps& maps_out,
        const vector<Vector3>& positions,
        uint32_t width,
        uint32_t height,
        float level_sea,
        const TerrainErosionMaps* erosion,
        uint32_t resolution_max
    )
    {
        maps_out = TerrainAnalysisMaps();

        const size_t dense_count = static_cast<size_t>(width) * height;
        if (positions.size() < dense_count || width < 16 || height < 16)
        {
            return;
        }

        // the analysis grid is capped, curvature at four meters per texel is still curvature and
        // the horizon marches are what dominate the bake time
        uint32_t analysis_width  = 0;
        uint32_t analysis_height = 0;
        analysis_extents(width, height, resolution_max, analysis_width, analysis_height);
        const uint32_t cell_count = analysis_width * analysis_height;

        maps_out.width  = analysis_width;
        maps_out.height = analysis_height;

        // horizontal spacing on the dense grid, scaled up to the analysis grid per axis
        float cell_x = 1.0f;
        float cell_z = 1.0f;
        analysis_cell_size(positions, width, height, analysis_width, analysis_height, cell_x, cell_z);

        vector<float> dense_heights(dense_count);
        {
            auto extract = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    dense_heights[i] = positions[i].y;
                }
            };
            ThreadPool::ParallelLoop(extract, static_cast<uint32_t>(dense_count));
        }

        vector<float> heights;
        resample_grid(heights, analysis_width, analysis_height, dense_heights, width, height);

        // multi scale curvature, laplacian at three octaves so both the gully and the basin register
        {
            maps_out.curvature.resize(cell_count);

            const int32_t radii[3]  = { 1, 4, 16 };
            const float   scales[3] = { 0.5f, 0.32f, 0.18f };

            auto compute = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    const int32_t x = static_cast<int32_t>(index % analysis_width);
                    const int32_t z = static_cast<int32_t>(index / analysis_width);
                    const float center = heights[index];

                    float total = 0.0f;
                    for (uint32_t octave = 0; octave < 3; octave++)
                    {
                        const int32_t r = radii[octave];
                        const float laplacian_x =
                            sample_grid(heights, analysis_width, analysis_height, x - r, z) +
                            sample_grid(heights, analysis_width, analysis_height, x + r, z) -
                            2.0f * center;
                        const float laplacian_z =
                            sample_grid(heights, analysis_width, analysis_height, x, z - r) +
                            sample_grid(heights, analysis_width, analysis_height, x, z + r) -
                            2.0f * center;

                        // divide by the octave span per axis so the octaves are comparable before weighting
                        total += scales[octave] * (
                            laplacian_x / (static_cast<float>(r) * cell_x) +
                            laplacian_z / (static_cast<float>(r) * cell_z)
                        );
                    }

                    maps_out.curvature[index] = total;
                }
            };
            ThreadPool::ParallelLoop(compute, cell_count);
            autolevel_signed(maps_out.curvature);
        }

        // flow accumulation into a topographic wetness index
        compute_flow_wetness(maps_out.flow, heights, analysis_width, analysis_height, cell_x, cell_z);

        // sky occlusion and sun path insolation share the horizon marches
        {
            maps_out.occlusion.resize(cell_count);
            maps_out.insolation.resize(cell_count);

            const uint32_t direction_count = 8;
            const uint32_t march_steps     = 24;

            float direction_x[direction_count];
            float direction_z[direction_count];
            for (uint32_t d = 0; d < direction_count; d++)
            {
                const float angle = (static_cast<float>(d) / static_cast<float>(direction_count)) * pi * 2.0f;
                direction_x[d]    = cosf(angle);
                direction_z[d]    = sinf(angle);
            }

            // the sun traces an arc from east to west, sampling it and integrating the visible
            // fraction is what makes north faces read damp and south faces read parched
            const uint32_t sun_samples = 9;

            auto compute = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    const int32_t x = static_cast<int32_t>(index % analysis_width);
                    const int32_t z = static_cast<int32_t>(index / analysis_width);

                    float horizons[direction_count];
                    float open_total = 0.0f;
                    for (uint32_t d = 0; d < direction_count; d++)
                    {
                        horizons[d] = horizon_angle(
                            heights, analysis_width, analysis_height,
                            x, z, direction_x[d], direction_z[d], cell_x, cell_z, march_steps
                        );
                        open_total += cosf(horizons[d]) * cosf(horizons[d]);
                    }
                    maps_out.occlusion[index] = open_total / static_cast<float>(direction_count);

                    // surface normal from the local gradient, needed for the incidence term
                    const float dx = (sample_grid(heights, analysis_width, analysis_height, x + 1, z) -
                                      sample_grid(heights, analysis_width, analysis_height, x - 1, z)) / (2.0f * cell_x);
                    const float dz = (sample_grid(heights, analysis_width, analysis_height, x, z + 1) -
                                      sample_grid(heights, analysis_width, analysis_height, x, z - 1)) / (2.0f * cell_z);
                    const float normal_length = sqrtf(dx * dx + 1.0f + dz * dz);
                    const float normal_x      = -dx / normal_length;
                    const float normal_y      = 1.0f / normal_length;
                    const float normal_z      = -dz / normal_length;

                    float energy = 0.0f;
                    float energy_max = 0.0f;
                    for (uint32_t s = 0; s < sun_samples; s++)
                    {
                        // east to west arc peaking due south, northern hemisphere summer
                        const float t         = static_cast<float>(s) / static_cast<float>(sun_samples - 1);
                        const float azimuth   = -pi * 0.5f + t * pi;
                        const float elevation = sinf(t * pi) * (pi * 0.42f) + 0.05f;

                        const float sun_x = cosf(elevation) * sinf(azimuth);
                        const float sun_y = sinf(elevation);
                        const float sun_z = cosf(elevation) * cosf(azimuth);

                        const float incidence = max(normal_x * sun_x + normal_y * sun_y + normal_z * sun_z, 0.0f);
                        energy_max += sun_y;
                        if (incidence <= 0.0f)
                        {
                            continue;
                        }

                        // interpolate the horizon between the two marched directions bracketing the azimuth
                        float compass = atan2f(sun_z, sun_x) / (pi * 2.0f);
                        compass       = compass - floorf(compass);
                        const float slot     = compass * static_cast<float>(direction_count);
                        const uint32_t slot0 = static_cast<uint32_t>(slot) % direction_count;
                        const uint32_t slot1 = (slot0 + 1) % direction_count;
                        const float blend    = slot - floorf(slot);
                        const float horizon  = horizons[slot0] * (1.0f - blend) + horizons[slot1] * blend;

                        if (elevation > horizon)
                        {
                            energy += incidence * sun_y;
                        }
                    }

                    maps_out.insolation[index] = energy / max(energy_max, 1e-6f);
                }
            };
            ThreadPool::ParallelLoop(compute, cell_count);
            autolevel(maps_out.occlusion, 0.02f, 0.98f);
            autolevel(maps_out.insolation, 0.02f, 0.98f);
        }

        // talus, ground sitting just under the angle of repose is where scree comes to rest
        // a cliff face is too steep to hold it and flat ground never received it
        {
            maps_out.talus.resize(cell_count);

            const float repose      = 38.0f * deg_to_rad;
            const float band_width  = 14.0f * deg_to_rad;

            auto compute = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    const int32_t x = static_cast<int32_t>(index % analysis_width);
                    const int32_t z = static_cast<int32_t>(index / analysis_width);

                    const float dx = (sample_grid(heights, analysis_width, analysis_height, x + 1, z) -
                                      sample_grid(heights, analysis_width, analysis_height, x - 1, z)) / (2.0f * cell_x);
                    const float dz = (sample_grid(heights, analysis_width, analysis_height, x, z + 1) -
                                      sample_grid(heights, analysis_width, analysis_height, x, z - 1)) / (2.0f * cell_z);
                    const float slope = atanf(sqrtf(dx * dx + dz * dz));

                    // gaussian centred on the repose angle
                    const float offset = (slope - repose) / band_width;
                    float in_band      = expf(-offset * offset);

                    // scree needs a cliff above it to have fallen from, look uphill for one
                    float steepest_above = 0.0f;
                    for (int32_t r = 2; r <= 12; r += 2)
                    {
                        const float up_x   = sample_grid(heights, analysis_width, analysis_height, x + r, z) - heights[index];
                        const float up_z   = sample_grid(heights, analysis_width, analysis_height, x, z + r) - heights[index];
                        const float dn_x   = sample_grid(heights, analysis_width, analysis_height, x - r, z) - heights[index];
                        const float dn_z   = sample_grid(heights, analysis_width, analysis_height, x, z - r) - heights[index];
                        const float rise_x = max(up_x, dn_x) / (static_cast<float>(r) * cell_x);
                        const float rise_z = max(up_z, dn_z) / (static_cast<float>(r) * cell_z);
                        steepest_above     = max(steepest_above, atanf(max(rise_x, rise_z)));
                    }

                    const float cliff_above = clamp((steepest_above - repose) / (0.5f - repose + 0.5f), 0.0f, 1.0f);
                    maps_out.talus[index]   = in_band * (0.35f + 0.65f * cliff_above);
                }
            };
            ThreadPool::ParallelLoop(compute, cell_count);
            autolevel(maps_out.talus, 0.02f, 0.98f);
        }

        // erosion outputs, resampled onto the analysis grid, or a slope derived stand in when the
        // terrain was loaded from a cache written before erosion export existed
        if (erosion && erosion->IsValid(dense_count))
        {
            resample_grid(maps_out.wear,       analysis_width, analysis_height, erosion->wear,       width, height);
            resample_grid(maps_out.deposition, analysis_width, analysis_height, erosion->deposition, width, height);
            // a low percentile at the median would clip half the terrain to zero and stretch the tail,
            // turning both channels into a hard mask instead of the gradient the rules expect
            autolevel(maps_out.wear,       0.05f, 0.99f);
            autolevel(maps_out.deposition, 0.05f, 0.99f);
        }
        else
        {
            maps_out.wear.resize(cell_count);
            maps_out.deposition.resize(cell_count);

            auto approximate = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    // convex and steep reads as scoured, concave and flat reads as filled
                    const float curvature = maps_out.curvature[index] * 2.0f - 1.0f;
                    const float flow      = maps_out.flow[index];
                    maps_out.wear[index]       = clamp(-curvature * 0.5f + flow * 0.5f, 0.0f, 1.0f);
                    maps_out.deposition[index] = clamp(curvature * 0.7f + (1.0f - flow) * 0.3f, 0.0f, 1.0f);
                }
            };
            ThreadPool::ParallelLoop(approximate, cell_count);
        }

        // everything below the water line is sediment by definition, no erosion signal survives there
        {
            auto drown = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t index = start; index < end; index++)
                {
                    if (heights[index] < level_sea)
                    {
                        maps_out.deposition[index] = 1.0f;
                        maps_out.wear[index]       = 0.0f;
                    }
                }
            };
            ThreadPool::ParallelLoop(drown, cell_count);
        }
    }

    void TerrainSystem::BuildWeightsFromMap(
        vector<float>& weights_out,
        const vector<Vector3>& positions,
        uint32_t width,
        uint32_t height,
        const float* source,
        uint32_t source_width,
        uint32_t source_height,
        const TerrainWeightFromMap& remap
    )
    {
        const uint32_t count = width * height;
        weights_out.assign(count, 0.0f);
        if (!source || source_width < 1 || source_height < 1 || positions.size() < count)
        {
            return;
        }

        const float scale_x = static_cast<float>(source_width)  / static_cast<float>(width);
        const float scale_z = static_cast<float>(source_height) / static_cast<float>(height);
        const float range   = max(remap.value_high - remap.value_low, 1e-4f);

        auto fill = [&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                const uint32_t x = i % width;
                const uint32_t z = i / width;
                const float fx = (static_cast<float>(x) + 0.5f) * scale_x - 0.5f;
                const float fz = (static_cast<float>(z) + 0.5f) * scale_z - 0.5f;
                const float value = sample_bilinear(source, source_width, source_height, fx, fz);

                float w = clamp((value - remap.value_low) / range, 0.0f, 1.0f);
                w = w * w * (3.0f - 2.0f * w);

                const float h = positions[i].y;
                float height_w = 1.0f;
                if (h < remap.height_min)
                {
                    height_w = remap.height_soft > 1e-4f
                        ? 1.0f - clamp((remap.height_min - h) / remap.height_soft, 0.0f, 1.0f)
                        : 0.0f;
                }
                else if (h > remap.height_max)
                {
                    height_w = remap.height_soft > 1e-4f
                        ? 1.0f - clamp((h - remap.height_max) / remap.height_soft, 0.0f, 1.0f)
                        : 0.0f;
                }
                height_w = height_w * height_w * (3.0f - 2.0f * height_w);

                weights_out[i] = w * height_w;
            }
        };
        ThreadPool::ParallelLoop(fill, count);
    }

    void TerrainSystem::ComputeFlowMap(
        vector<float>& flow_out,
        uint32_t& width_out,
        uint32_t& height_out,
        const vector<Vector3>& positions,
        uint32_t width,
        uint32_t height,
        TerrainFlowSignal signal,
        uint32_t resolution_max
    )
    {
        flow_out.clear();
        width_out  = 0;
        height_out = 0;

        const size_t dense_count = static_cast<size_t>(width) * height;
        if (positions.size() < dense_count || width < 16 || height < 16)
        {
            return;
        }

        uint32_t analysis_width  = 0;
        uint32_t analysis_height = 0;
        analysis_extents(width, height, resolution_max, analysis_width, analysis_height);

        float cell_x = 1.0f;
        float cell_z = 1.0f;
        analysis_cell_size(positions, width, height, analysis_width, analysis_height, cell_x, cell_z);

        vector<float> dense_heights(dense_count);
        auto extract = [&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                dense_heights[i] = positions[i].y;
            }
        };
        ThreadPool::ParallelLoop(extract, static_cast<uint32_t>(dense_count));

        vector<float> heights;
        resample_grid(heights, analysis_width, analysis_height, dense_heights, width, height);

        if (signal == TerrainFlowSignal::Channel)
        {
            compute_channel_mask(flow_out, heights, analysis_width, analysis_height, cell_x, cell_z);
        }
        else
        {
            compute_flow_wetness(flow_out, heights, analysis_width, analysis_height, cell_x, cell_z);
        }

        width_out  = analysis_width;
        height_out = analysis_height;
    }

    bool TerrainSystem::CarveFlowChannels(
        vector<Vector3>& positions,
        vector<float>* height_data,
        uint32_t width,
        uint32_t height,
        const TerrainChannelCarve& params
    )
    {
        vector<float> channel;
        uint32_t channel_width  = 0;
        uint32_t channel_height = 0;
        ComputeFlowMap(
            channel,
            channel_width,
            channel_height,
            positions,
            width,
            height,
            TerrainFlowSignal::Channel
        );

        if (channel.empty() || channel_width == 0 || channel_height == 0)
        {
            return false;
        }

        TerrainWeightFromMap remap;
        remap.value_low   = params.flow_low;
        remap.value_high  = params.flow_high;
        remap.height_min  = params.sea_level - 2.0f;
        remap.height_max  = params.sea_level + params.reach;
        remap.height_soft = max(params.reach * 0.35f, 1.0f);

        vector<float> weights;
        BuildWeightsFromMap(
            weights,
            positions,
            width,
            height,
            channel.data(),
            channel_width,
            channel_height,
            remap
        );

        const float reach = max(params.reach, 1e-3f);
        auto fade_by_reach = [&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                if (weights[i] <= 0.0f)
                {
                    continue;
                }

                const float above = positions[i].y - params.sea_level;
                float reach_w = 1.0f - clamp(above / reach, 0.0f, 1.0f);
                reach_w = reach_w * reach_w * (3.0f - 2.0f * reach_w);
                weights[i] *= reach_w;
            }
        };
        ThreadPool::ParallelLoop(fade_by_reach, width * height);

        // only open channels the ocean can actually reach, inland bowls stay dry
        {
            const uint32_t count = width * height;
            const float wet = params.sea_level + 0.05f;
            vector<uint8_t> is_land(count, 0);
            for (uint32_t i = 0; i < count; i++)
            {
                is_land[i] = (positions[i].y > wet && weights[i] < 0.15f) ? 1 : 0;
            }

            vector<uint8_t> is_ocean;
            flood_ocean_from_border(is_ocean, is_land, width, height);

            auto keep_draining = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    if (!is_ocean[i])
                    {
                        weights[i] = 0.0f;
                    }
                }
            };
            ThreadPool::ParallelLoop(keep_draining, count);
        }

        TerrainHeightEdit edit;
        edit.op     = TerrainEditOp::LowerTo;
        edit.target = params.sea_level - max(params.bed_depth, 0.05f);

        return ApplyHeightEdit(positions, height_data, width, height, edit, weights.data());
    }

    void TerrainSystem::TraceFlowPaths(
        vector<TerrainFlowPath>& paths_out,
        const vector<Vector3>& positions,
        uint32_t width,
        uint32_t height,
        float sea_level,
        uint32_t path_max
    )
    {
        paths_out.clear();

        const size_t dense_count = static_cast<size_t>(width) * height;
        if (positions.size() < dense_count || width < 16 || height < 16 || path_max == 0)
        {
            return;
        }

        uint32_t analysis_width  = 0;
        uint32_t analysis_height = 0;
        analysis_extents(width, height, 1024u, analysis_width, analysis_height);
        const uint32_t cell_count = analysis_width * analysis_height;

        float cell_x = 1.0f;
        float cell_z = 1.0f;
        analysis_cell_size(positions, width, height, analysis_width, analysis_height, cell_x, cell_z);

        vector<float> dense_heights(dense_count);
        auto extract = [&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                dense_heights[i] = positions[i].y;
            }
        };
        ThreadPool::ParallelLoop(extract, static_cast<uint32_t>(dense_count));

        vector<float> heights;
        resample_grid(heights, analysis_width, analysis_height, dense_heights, width, height);

        vector<float> drained = heights;
        fill_sinks(drained, analysis_width, analysis_height, sqrtf(cell_x * cell_z) * 1e-4f);

        // Only border-connected salt water is an outlet. Route each land cell along
        // its steepest descent on the filled grid, including through shallow sinks.
        vector<uint8_t> land(cell_count), ocean;
        for (uint32_t i = 0; i < cell_count; ++i)
            land[i] = heights[i] > sea_level;
        flood_ocean_from_border(ocean, land, analysis_width, analysis_height);

        vector<uint32_t> down(cell_count), upstream(cell_count), area(cell_count, 1), donors(cell_count);
        queue<uint32_t> ready;
        for (uint32_t i = 0; i < cell_count; ++i)
        {
            down[i] = upstream[i] = i;
            if (ocean[i]) continue;

            float steepest = 0.0f;
            for (int dz = -1; dz <= 1; ++dz)
            for (int dx = -1; dx <= 1; ++dx)
            {
                const int x = int(i % analysis_width) + dx;
                const int z = int(i / analysis_width) + dz;
                if ((!dx && !dz) || x < 0 || z < 0 || x >= int(analysis_width) || z >= int(analysis_height)) continue;
                const uint32_t j = z * analysis_width + x;
                const float slope = (drained[i] - drained[j]) / sqrtf(dx * dx * cell_x * cell_x + dz * dz * cell_z * cell_z);
                if (slope > steepest)
                {
                    steepest = slope;
                    down[i] = j;
                }
            }
            if (down[i] != i) ++donors[down[i]];
        }

        // Accumulate contributing area in topological order, retaining the main
        // stem at every fork. Small coastal gullies never compete with whole basins.
        for (uint32_t i = 0; i < cell_count; ++i)
            if (!donors[i] && !ocean[i]) ready.push(i);

        vector<uint32_t> mouths;
        const float cell_area = cell_x * cell_z;
        while (!ready.empty())
        {
            const uint32_t i = ready.front();
            ready.pop();
            const uint32_t j = down[i];
            if (j == i) continue;
            if (ocean[j])
            {
                if (area[i] * cell_area >= 1500000.0f) mouths.push_back(i);
                continue;
            }
            if (upstream[j] == j || area[i] > area[upstream[j]]) upstream[j] = i;
            area[j] += area[i];
            if (--donors[j] == 0) ready.push(j);
        }
        sort(mouths.begin(), mouths.end(), [&](uint32_t a, uint32_t b)
        {
            return area[a] == area[b] ? a < b : area[a] > area[b];
        });

        const float pitch = max(positions[1].x - positions[0].x, positions[width].z - positions[0].z);
        for (uint32_t mouth : mouths)
        {
            if (paths_out.size() >= path_max) break;
            vector<Vector3> route;
            for (uint32_t i = down[mouth]; ; )
            {
                const float x = (i % analysis_width + 0.5f) * width / analysis_width - 0.5f;
                const float z = (i / analysis_width + 0.5f) * height / analysis_height - 0.5f;
                route.push_back(sample_position_bilinear(positions, width, height, x, z));
                if (ocean[i]) i = mouth;
                else if (upstream[i] == i || area[upstream[i]] * cell_area < 250000.0f) break;
                else i = upstream[i];
            }
            if (route.size() < 10 || route.back().y < sea_level + 5.0f) continue;

            // Round grid corners while keeping both ends anchored. Reject a path
            // through a deep basin instead of cutting a canyon through its rim.
            for (int pass = 0; pass < 5; ++pass)
            {
                const auto old = route;
                for (size_t i = 1; i + 1 < route.size(); ++i)
                    route[i] = old[i] * 0.5f + (old[i - 1] + old[i + 1]) * 0.25f;
            }

            TerrainFlowPath path;
            path.width_start = max(10.0f, pitch * 2.4f);
            path.width_end = max(path.width_start * 1.35f, min(48.0f, 12.0f + sqrtf(area[mouth] * cell_area) * 0.006f));
            float level = sea_level - 0.25f;
            float distance = 0.0f;
            for (size_t i = 0; i < route.size(); ++i)
            {
                Vector3 point = route[i];
                const float ground = sample_position_bilinear(positions, width, height,
                    (point.x - positions.front().x) / (positions[1].x - positions.front().x),
                    (point.z - positions.front().z) / (positions[width].z - positions.front().z)).y;
                if (i > 0)
                {
                    const float rise = max(0.0f, min(point.y, ground) - 0.65f - level);
                    const float length = Vector3(point.x - route[i - 1].x, 0, point.z - route[i - 1].z).Length();
                    level += clamp(rise, length * 0.0004f, length * 0.18f);
                    if (ground < level - 1.5f || ground > level + 9.0f)
                        break;
                    distance += length;
                }
                point.y = level;
                path.points.push_back(point);
            }
            if (path.points.size() < 10 || distance < 550.0f || path.points.back().y < sea_level + 4.0f) continue;

            // Smooth grade changes with a positive kernel to preserve downhill flow.
            const auto profile = path.points;
            for (size_t i = 1; i + 1 < profile.size(); ++i)
                path.points[i].y = (profile[i - 1].y + 2.0f * profile[i].y + profile[i + 1].y) * 0.25f;
            reverse(path.points.begin(), path.points.end());
            paths_out.push_back(move(path));
        }
    }

    uint64_t TerrainSculptLayer::make_key(int32_t tx, int32_t tz)
    {
        return (static_cast<uint64_t>(static_cast<uint32_t>(tx)) << 32) | static_cast<uint32_t>(tz);
    }

    int32_t TerrainSculptLayer::floor_div(int32_t value, int32_t divisor)
    {
        return (value >= 0) ? value / divisor : -((-value - 1) / divisor) - 1;
    }

    const TerrainSculptLayer::Tile* TerrainSculptLayer::find_tile(int32_t tx, int32_t tz) const
    {
        auto it = m_tiles.find(make_key(tx, tz));
        return (it != m_tiles.end()) ? &it->second : nullptr;
    }

    TerrainSculptLayer::Tile& TerrainSculptLayer::get_or_create_tile(int32_t tx, int32_t tz)
    {
        Tile& tile = m_tiles[make_key(tx, tz)];
        if (tile.delta.empty())
        {
            tile.tx = tx;
            tile.tz = tz;
            tile.delta.assign(static_cast<size_t>(tile_cells) * tile_cells, 0.0f);
        }
        return tile;
    }

    void TerrainSculptLayer::Clear()
    {
        m_tiles.clear();
    }

    bool TerrainSculptLayer::MatchesGrid(float origin_x, float origin_z, float cell_x, float cell_z) const
    {
        return
            fabsf(m_origin_x - origin_x) < 1e-4f &&
            fabsf(m_origin_z - origin_z) < 1e-4f &&
            fabsf(m_cell_x - cell_x) < 1e-6f &&
            fabsf(m_cell_z - cell_z) < 1e-6f;
    }

    void TerrainSculptLayer::SetGrid(float origin_x, float origin_z, float cell_x, float cell_z)
    {
        if (cell_x <= 0.0f || cell_z <= 0.0f || MatchesGrid(origin_x, origin_z, cell_x, cell_z))
        {
            return;
        }

        if (m_tiles.empty() || !HasGrid())
        {
            m_origin_x = origin_x;
            m_origin_z = origin_z;
            m_cell_x   = cell_x;
            m_cell_z   = cell_z;
            return;
        }

        // the density or scale changed under the layer, resample the old lattice onto the new one
        // so the same ground keeps the same sculpt
        TerrainSculptLayer old = *this;
        m_tiles.clear();
        m_origin_x = origin_x;
        m_origin_z = origin_z;
        m_cell_x   = cell_x;
        m_cell_z   = cell_z;

        float min_x = 0.0f;
        float min_z = 0.0f;
        float max_x = 0.0f;
        float max_z = 0.0f;
        old.GetBounds(min_x, min_z, max_x, max_z);

        const int32_t cx0 = static_cast<int32_t>(floorf((min_x - m_origin_x) / m_cell_x));
        const int32_t cz0 = static_cast<int32_t>(floorf((min_z - m_origin_z) / m_cell_z));
        const int32_t cx1 = static_cast<int32_t>(ceilf((max_x - m_origin_x) / m_cell_x));
        const int32_t cz1 = static_cast<int32_t>(ceilf((max_z - m_origin_z) / m_cell_z));
        for (int32_t cz = cz0; cz <= cz1; cz++)
        {
            const float z = m_origin_z + static_cast<float>(cz) * m_cell_z;
            for (int32_t cx = cx0; cx <= cx1; cx++)
            {
                const float x     = m_origin_x + static_cast<float>(cx) * m_cell_x;
                const float value = old.Sample(x, z);
                if (fabsf(value) > 1e-6f)
                {
                    AddCell(cx, cz, value);
                }
            }
        }
    }

    float TerrainSculptLayer::GetCell(int32_t cx, int32_t cz) const
    {
        const int32_t n  = static_cast<int32_t>(tile_cells);
        const int32_t tx = floor_div(cx, n);
        const int32_t tz = floor_div(cz, n);
        const Tile* tile = find_tile(tx, tz);
        if (!tile)
        {
            return 0.0f;
        }

        const int32_t lx = cx - tx * n;
        const int32_t lz = cz - tz * n;
        return tile->delta[static_cast<size_t>(lz) * tile_cells + static_cast<size_t>(lx)];
    }

    void TerrainSculptLayer::AddCell(int32_t cx, int32_t cz, float amount)
    {
        if (amount == 0.0f)
        {
            return;
        }

        const int32_t n  = static_cast<int32_t>(tile_cells);
        const int32_t tx = floor_div(cx, n);
        const int32_t tz = floor_div(cz, n);
        Tile& tile       = get_or_create_tile(tx, tz);
        const int32_t lx = cx - tx * n;
        const int32_t lz = cz - tz * n;
        tile.delta[static_cast<size_t>(lz) * tile_cells + static_cast<size_t>(lx)] += amount;
    }

    float TerrainSculptLayer::Sample(float x, float z) const
    {
        if (m_tiles.empty() || !HasGrid())
        {
            return 0.0f;
        }

        const float gx   = (x - m_origin_x) / m_cell_x;
        const float gz   = (z - m_origin_z) / m_cell_z;
        const int32_t ix = static_cast<int32_t>(floorf(gx));
        const int32_t iz = static_cast<int32_t>(floorf(gz));
        const float fx   = gx - static_cast<float>(ix);
        const float fz   = gz - static_cast<float>(iz);

        // on lattice, one lookup
        if (fx < 1e-4f && fz < 1e-4f)
        {
            return GetCell(ix, iz);
        }

        const float d00 = GetCell(ix, iz);
        const float d10 = GetCell(ix + 1, iz);
        const float d01 = GetCell(ix, iz + 1);
        const float d11 = GetCell(ix + 1, iz + 1);
        const float top = d00 + fx * (d10 - d00);
        const float bot = d01 + fx * (d11 - d01);
        return top + fz * (bot - top);
    }

    void TerrainSculptLayer::ClearRect(float min_x, float min_z, float max_x, float max_z)
    {
        if (m_tiles.empty() || !HasGrid())
        {
            return;
        }

        const int32_t cx0 = static_cast<int32_t>(floorf((min_x - m_origin_x) / m_cell_x));
        const int32_t cz0 = static_cast<int32_t>(floorf((min_z - m_origin_z) / m_cell_z));
        const int32_t cx1 = static_cast<int32_t>(ceilf((max_x - m_origin_x) / m_cell_x));
        const int32_t cz1 = static_cast<int32_t>(ceilf((max_z - m_origin_z) / m_cell_z));
        const int32_t n   = static_cast<int32_t>(tile_cells);

        for (auto& [key, tile] : m_tiles)
        {
            const int32_t tx0 = tile.tx * n;
            const int32_t tz0 = tile.tz * n;
            if (tx0 + n - 1 < cx0 || tx0 > cx1 || tz0 + n - 1 < cz0 || tz0 > cz1)
            {
                continue;
            }

            const int32_t lx0 = max(cx0 - tx0, 0);
            const int32_t lz0 = max(cz0 - tz0, 0);
            const int32_t lx1 = min(cx1 - tx0, n - 1);
            const int32_t lz1 = min(cz1 - tz0, n - 1);
            for (int32_t lz = lz0; lz <= lz1; lz++)
            {
                float* row = tile.delta.data() + static_cast<size_t>(lz) * tile_cells;
                for (int32_t lx = lx0; lx <= lx1; lx++)
                {
                    row[lx] = 0.0f;
                }
            }
        }

        Prune();
    }

    void TerrainSculptLayer::Prune()
    {
        for (auto it = m_tiles.begin(); it != m_tiles.end();)
        {
            bool empty = true;
            for (const float value : it->second.delta)
            {
                if (fabsf(value) > 1e-6f)
                {
                    empty = false;
                    break;
                }
            }

            it = empty ? m_tiles.erase(it) : next(it);
        }
    }

    bool TerrainSculptLayer::GetBounds(float& min_x, float& min_z, float& max_x, float& max_z) const
    {
        if (m_tiles.empty() || !HasGrid())
        {
            return false;
        }

        int32_t tx0 = numeric_limits<int32_t>::max();
        int32_t tz0 = numeric_limits<int32_t>::max();
        int32_t tx1 = numeric_limits<int32_t>::min();
        int32_t tz1 = numeric_limits<int32_t>::min();
        for (const auto& [key, tile] : m_tiles)
        {
            tx0 = min(tx0, tile.tx);
            tz0 = min(tz0, tile.tz);
            tx1 = max(tx1, tile.tx);
            tz1 = max(tz1, tile.tz);
        }

        const float n = static_cast<float>(tile_cells);
        min_x = m_origin_x + static_cast<float>(tx0) * n * m_cell_x;
        min_z = m_origin_z + static_cast<float>(tz0) * n * m_cell_z;
        max_x = m_origin_x + (static_cast<float>(tx1 + 1) * n - 1.0f) * m_cell_x;
        max_z = m_origin_z + (static_cast<float>(tz1 + 1) * n - 1.0f) * m_cell_z;
        return true;
    }

    bool TerrainSculptLayer::SaveToFile(const string& path) const
    {
        // the tiles have no order, so the same terrain would be a new 10 MB file with every save
        if (TerrainSculptLayer current; current.LoadFromFile(path) && current.m_origin_x == m_origin_x && current.m_origin_z == m_origin_z &&
            current.m_cell_x == m_cell_x && current.m_cell_z == m_cell_z && current.m_tiles.size() == m_tiles.size() &&
            all_of(m_tiles.begin(), m_tiles.end(), [&current](const auto& entry)
            {
                const auto found = current.m_tiles.find(entry.first);
                return found != current.m_tiles.end() && found->second.delta == entry.second.delta;
            }))
        {
            return true;
        }

        ofstream file(path, ios::binary | ios::trunc);
        if (!file.is_open())
        {
            return false;
        }

        const uint32_t magic      = 0x4c435053; // spsl
        const uint32_t version    = 1;
        const uint32_t cells      = tile_cells;
        const uint32_t tile_count = static_cast<uint32_t>(m_tiles.size());
        file.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
        file.write(reinterpret_cast<const char*>(&version), sizeof(version));
        file.write(reinterpret_cast<const char*>(&m_origin_x), sizeof(float));
        file.write(reinterpret_cast<const char*>(&m_origin_z), sizeof(float));
        file.write(reinterpret_cast<const char*>(&m_cell_x), sizeof(float));
        file.write(reinterpret_cast<const char*>(&m_cell_z), sizeof(float));
        file.write(reinterpret_cast<const char*>(&cells), sizeof(cells));
        file.write(reinterpret_cast<const char*>(&tile_count), sizeof(tile_count));

        for (const auto& [key, tile] : m_tiles)
        {
            file.write(reinterpret_cast<const char*>(&tile.tx), sizeof(int32_t));
            file.write(reinterpret_cast<const char*>(&tile.tz), sizeof(int32_t));
            file.write(reinterpret_cast<const char*>(tile.delta.data()), tile.delta.size() * sizeof(float));
        }

        return static_cast<bool>(file);
    }

    bool TerrainSculptLayer::LoadFromFile(const string& path)
    {
        ifstream file(path, ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        uint32_t magic      = 0;
        uint32_t version    = 0;
        uint32_t cells      = 0;
        uint32_t tile_count = 0;
        float origin_x      = 0.0f;
        float origin_z      = 0.0f;
        float cell_x        = 0.0f;
        float cell_z        = 0.0f;
        file.read(reinterpret_cast<char*>(&magic), sizeof(magic));
        file.read(reinterpret_cast<char*>(&version), sizeof(version));
        file.read(reinterpret_cast<char*>(&origin_x), sizeof(float));
        file.read(reinterpret_cast<char*>(&origin_z), sizeof(float));
        file.read(reinterpret_cast<char*>(&cell_x), sizeof(float));
        file.read(reinterpret_cast<char*>(&cell_z), sizeof(float));
        file.read(reinterpret_cast<char*>(&cells), sizeof(cells));
        file.read(reinterpret_cast<char*>(&tile_count), sizeof(tile_count));
        if (!file || magic != 0x4c435053 || version != 1 || cells != tile_cells || cell_x <= 0.0f || cell_z <= 0.0f || tile_count > 1000000)
        {
            return false;
        }

        unordered_map<uint64_t, Tile> tiles;
        tiles.reserve(tile_count);
        for (uint32_t i = 0; i < tile_count; i++)
        {
            Tile tile;
            file.read(reinterpret_cast<char*>(&tile.tx), sizeof(int32_t));
            file.read(reinterpret_cast<char*>(&tile.tz), sizeof(int32_t));
            tile.delta.resize(static_cast<size_t>(tile_cells) * tile_cells);
            file.read(reinterpret_cast<char*>(tile.delta.data()), tile.delta.size() * sizeof(float));
            if (!file)
            {
                return false;
            }
            tiles[make_key(tile.tx, tile.tz)] = move(tile);
        }

        m_origin_x = origin_x;
        m_origin_z = origin_z;
        m_cell_x   = cell_x;
        m_cell_z   = cell_z;
        m_tiles    = move(tiles);
        return true;
    }
}

namespace spartan
{
    bool TerrainSystem::PrepareWorld(const std::vector<Entity*>& entities, const ProgressTask& progress)
    {
        progress.SetDetail("Terrain surface, vegetation and roads");
        World::ProcessPendingAdditions();
        bool terrain_busy = false;
        bool surface_busy = false;
        // Run only preparation components. Scripts, gameplay and ordinary editor ticks
        // must not observe a world whose roads, collision and vegetation are incomplete.
        const vector<Entity*> preparation_entities = entities;
        bool initial_commit_pending = false;
        for (Entity* entity : preparation_entities)
        {
            if (Terrain* terrain = entity->GetComponent<Terrain>(); terrain && entity->GetActive())
            {
                initial_commit_pending |= terrain->IsCpuGenerationPending() || terrain->IsMeshCommitPending();
            }
        }
        // Once Terrain::CommitGpu has queued roads, finish all splines (including attached
        // splines that wait for their source road to upload) BEFORE Terrain::Tick finalizes
        // its surface and populates vegetation, so road carves and biome props run once.
        if (!initial_commit_pending)
        {
            for (uint32_t pass = 0; pass < 4; ++pass)
            {
                for (Entity* entity : preparation_entities)
                    if (Spline* spline = entity->GetComponent<Spline>(); spline && entity->GetActive()) spline->Tick();
                const bool had_work = Spline::HasPendingRoadWork();
                Spline::ProcessPendingRoadMeshes();
                Spline::RebuildRoadJunctions();
                if (!had_work && !Spline::HasPendingRoadWork())
                {
                    break;
                }
            }
        }
        for (Entity* entity : preparation_entities)
        {
            if (Terrain* terrain = entity->GetComponent<Terrain>(); terrain && entity->GetActive())
            {
                if (!terrain->IsCpuGenerationPending()) terrain->Tick();
                surface_busy |= terrain->IsCpuGenerationPending() || terrain->IsMeshCommitPending();
                terrain_busy |= terrain->IsGenerating();
            }
        }
        World::ProcessPendingAdditions();
        if (initial_commit_pending && !surface_busy)
        {
            for (Entity* entity : preparation_entities)
                if (Spline* spline = entity->GetComponent<Spline>(); spline && entity->GetActive()) spline->Tick();
            Spline::ProcessPendingRoadMeshes();
            Spline::RebuildRoadJunctions();
        }
        else if (!initial_commit_pending && !surface_busy && terrain_busy)
        {
            // Flush newly added terrain children before the next tick runs CommitProps.
            for (Entity* entity : entities)
                if (Spline* spline = entity->GetComponent<Spline>(); spline && entity->GetActive()) spline->Tick();
            Spline::ProcessPendingRoadMeshes();
            Spline::RebuildRoadJunctions();
        }
        return !terrain_busy && !Spline::HasPendingRoadWork();
    }
}
