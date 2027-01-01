/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================================
#include "pch.h"
#include <filesystem>
#include <charconv>
#include "../../../third_party/lz4/lz4.h"
#include <cctype>
#include "../../profiling/profiler.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <fstream>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include "terrain.h"
#include "terrain_common.h"
#include "../../rhi/buffer.h"
#include "../../rhi/command_list.h"
#include "../terrain/terrain_habitat.h"
#include "render.h"
#include "physics.h"
#include "water.h"
#include "spline.h"
#include "../../geometry/generated_cache.h"
#include "road_edit_regions.h"
#include "light.h"
#include "camera.h"
#include "../entity.h"
#include "../world.h"
#include "../terrain/terrain_system.h"
#include "../terrain/terrain_placement.h"
#include "../terrain/river_network.h"
#include "../terrain/river_bridge.h"
#include "../../rhi/texture.h"
#include "../../resource/resource_cache.h"
#include "../../geometry/mesh.h"
#include "../../rendering/materials/material.h"
#include "../../rendering/materials/color.h"
#include "../../rendering/renderer.h"
#include "../../geometry/geometry_processing.h"
#include "../../core/thread_pool.h"
#include "../../core/progress_tracker.h"
#include "../../core/engine.h"
#include "../../core/timer.h"
#include "../../file_system/file_system.h"
#include "../../physics/physics_world.h"
#include "../../math/ray.h"
#include "../../math/bounding_box.h"
#include "../world_helpers.h"
#include "../roads/street_fit.h"
SP_WARNINGS_OFF
#include "../../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    using namespace terrain_common;

    namespace
    {
        // marks the calling thread as the one allowed to touch the heightfield while it is rebuilt
        struct worker_scope
        {
            atomic<uint32_t>& busy;
            worker_scope(atomic<uint32_t>& busy_flag, thread::id& worker_id) : busy(busy_flag)
            {
                worker_id = this_thread::get_id();
                busy.fetch_add(1, memory_order_acq_rel);
            }
            ~worker_scope()
            {
                busy.fetch_sub(1, memory_order_acq_rel);
            }
        };

        // A fixed-size normalized mask follows a terrain through changes to its sample density.
        // Compress before embedding in XML so world saves and editor history own the same bytes.
        string encode_paint(const vector<uint8_t>& pixels)
        {
            if (pixels.empty()) return {};
            const int size = static_cast<int>(pixels.size());
            vector<char> packed(LZ4_compressBound(size));
            const int count = LZ4_compress_default(reinterpret_cast<const char*>(pixels.data()), packed.data(), size, static_cast<int>(packed.size()));
            constexpr char digits[] = "0123456789abcdef";
            string encoded(count * 2, '0');
            for (int i = 0; i < count; ++i)
            {
                const uint8_t byte = static_cast<uint8_t>(packed[i]);
                encoded[2 * i] = digits[byte >> 4];
                encoded[2 * i + 1] = digits[byte & 15];
            }
            return encoded;
        }

        vector<uint8_t> decode_paint(const string& encoded)
        {
            constexpr int size = Terrain::paint_resolution * Terrain::paint_resolution;
            if (encoded.empty() || encoded.size() % 2 || encoded.size() / 2 > LZ4_compressBound(size))
                return {};
            vector<char> packed(encoded.size() / 2);
            for (size_t i = 0; i < packed.size(); ++i)
            {
                const char* hex = encoded.data() + 2 * i;
                uint8_t byte = 0;
                auto result = from_chars(hex, hex + 2, byte, 16);
                if (result.ec != errc{} || result.ptr != hex + 2) return {};
                packed[i] = static_cast<char>(byte);
            }
            vector<uint8_t> pixels(size);
            if (LZ4_decompress_safe(packed.data(), reinterpret_cast<char*>(pixels.data()), static_cast<int>(packed.size()), size) != size)
                return {};
            return pixels;
        }

        string get_terrain_cache_directory()
        {
            const string& world_path = World::GetFilePath();
            string directory;

            if (!world_path.empty())
            {
                directory = World::GetResourceDirectory(world_path);
            }
            else
            {
                directory = string(ResourceCache::GetProjectDirectory());
            }

            replace(directory.begin(), directory.end(), '\\', '/');
            if (!directory.empty() && directory.back() != '/')
            {
                directory += '/';
            }

            directory += "terrain/";
            FileSystem::CreateDirectory_(directory);
            return directory;
        }

        string get_terrain_cache_bin_path()
        {
            return get_terrain_cache_directory() + "terrain_cache.bin";
        }

        string get_terrain_mesh_cache_path()
        {
            return get_terrain_cache_directory() + "terrain_mesh_cache.mesh";
        }

        string get_terrain_maps_cache_path()
        {
            return get_terrain_cache_directory() + "terrain_maps_cache.bin";
        }

        // world data, not a cache, World::SaveToFile writes it next to the other world resources
        constexpr const char* terrain_sculpt_file_name = "terrain_sculpt.bin";

        string get_terrain_sculpt_path()
        {
            return get_terrain_cache_directory() + terrain_sculpt_file_name;
        }
    }

    namespace placement
    {
        struct ClusterData
        {
            Vector3 center_position;
            uint32_t center_tri_idx;
        };

        void compute_triangle_data(
            const vector<vector<RHI_Vertex_PosTexNorTan>>& vertices_terrain,
            const vector<vector<uint32_t>>& indices_terrain,
            uint32_t tile_index,
            unordered_map<uint64_t, vector<TriangleData>>& triangle_data_out
        )
        {
            const vector<RHI_Vertex_PosTexNorTan>& vertices_tile = vertices_terrain[tile_index];
            const vector<uint32_t>& indices_tile                 = indices_terrain[tile_index];

            uint32_t triangle_count  = static_cast<uint32_t>(indices_tile.size() / 3);
            auto& tile_triangle_data = triangle_data_out[tile_index];
            tile_triangle_data.resize(triangle_count);

            auto compute_triangle = [&vertices_tile, &indices_tile, &tile_triangle_data](uint32_t start_index, uint32_t end_index)
            {
                for (uint32_t i = start_index; i < end_index; i++)
                {
                    uint32_t idx0 = indices_tile[i * 3];
                    uint32_t idx1 = indices_tile[i * 3 + 1];
                    uint32_t idx2 = indices_tile[i * 3 + 2];

                    Vector3 v0(vertices_tile[idx0].pos[0], vertices_tile[idx0].pos[1], vertices_tile[idx0].pos[2]);
                    Vector3 v1(vertices_tile[idx1].pos[0], vertices_tile[idx1].pos[1], vertices_tile[idx1].pos[2]);
                    Vector3 v2(vertices_tile[idx2].pos[0], vertices_tile[idx2].pos[1], vertices_tile[idx2].pos[2]);

                    Vector3 v1_minus_v0           = v1 - v0;
                    Vector3 v2_minus_v0           = v2 - v0;
                    Vector3 normal                = Vector3::Cross(v1_minus_v0, v2_minus_v0).Normalized();
                    float slope_radians           = acos(clamp(Vector3::Dot(normal, Vector3::Up), -1.0f, 1.0f));
                    Quaternion rotation_to_normal = Quaternion::FromRotation(Vector3::Up, normal);
                    Vector3 centroid              = v0 + (v1_minus_v0 + v2_minus_v0) / 3.0f;

                    tile_triangle_data[i] = {
                        normal, v0, v1_minus_v0, v2_minus_v0, slope_radians,
                        min({ v0.y, v1.y, v2.y }), max({ v0.y, v1.y, v2.y }),
                        rotation_to_normal, centroid
                    };
                }
            };

            ThreadPool::ParallelLoop(compute_triangle, triangle_count);
        }

        // the parts of the terrain a scatter rule needs that do not live on the rule itself
        struct ScatterContext
        {
            float sea_local           = 0.0f;   // sea level in tile local y
            float triangle_area       = 312.5f; // square meters, turns density per hectare into a count
            math::Vector3 tile_offset = math::Vector3::Zero;
            function<bool(float, float, TerrainSurfaceSample&, bool)> sample_surface;
            function<bool(float, float, terrain_placement::Surface&)> sample_ground;
            const BoundingBox* mesh_bounds = nullptr;
        };

        void find_transforms(
            const TerrainScatterLayer& layer,
            const ScatterContext& ctx,
            uint32_t tile_index,
            vector<Matrix>& transforms_out,
            const unordered_map<uint64_t, vector<TriangleData>>& triangle_data,
            float* coverage_out = nullptr
        )
        {
            transforms_out.clear();
            if (coverage_out)
                *coverage_out = 0.0f;
            auto it = triangle_data.find(tile_index);
            if (it == triangle_data.end())
            {
                SP_LOG_ERROR("no triangle data found for tile %d", tile_index);
                return;
            }
            const vector<TriangleData>& tile_triangle_data = it->second;
            SP_ASSERT(!tile_triangle_data.empty());

            // compute tile bounds using parallel reduction
            uint32_t tri_count_bounds = static_cast<uint32_t>(tile_triangle_data.size());
            uint32_t num_chunks = min(tri_count_bounds, static_cast<uint32_t>(thread::hardware_concurrency()));
            if (num_chunks == 0)
            {
                num_chunks = 1;
            }

            struct Bounds { float min_x, max_x, min_z, max_z; };
            vector<Bounds> chunk_bounds(num_chunks, {
                numeric_limits<float>::max(), numeric_limits<float>::lowest(),
                numeric_limits<float>::max(), numeric_limits<float>::lowest()
            });

            uint32_t chunk_size = (tri_count_bounds + num_chunks - 1) / num_chunks;
            auto parallel_bounds = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t c = start; c < end; c++)
                {
                    uint32_t chunk_start = c * chunk_size;
                    uint32_t chunk_end   = min(chunk_start + chunk_size, tri_count_bounds);
                    Bounds& b            = chunk_bounds[c];

                    for (uint32_t i = chunk_start; i < chunk_end; i++)
                    {
                        const auto& tri = tile_triangle_data[i];
                        for (const Vector3& vertex : {tri.v0, tri.v0 + tri.v1_minus_v0, tri.v0 + tri.v2_minus_v0})
                        {
                            b.min_x = min(b.min_x, vertex.x);
                            b.max_x = max(b.max_x, vertex.x);
                            b.min_z = min(b.min_z, vertex.z);
                            b.max_z = max(b.max_z, vertex.z);
                        }
                    }
                }
            };
            ThreadPool::ParallelLoop(parallel_bounds, num_chunks);

            // merge chunk results
            float tile_min_x = numeric_limits<float>::max();
            float tile_max_x = numeric_limits<float>::lowest();
            float tile_min_z = numeric_limits<float>::max();
            float tile_max_z = numeric_limits<float>::lowest();
            for (const auto& b : chunk_bounds)
            {
                tile_min_x = min(tile_min_x, b.min_x);
                tile_max_x = max(tile_max_x, b.max_x);
                tile_min_z = min(tile_min_z, b.min_z);
                tile_max_z = max(tile_max_z, b.max_z);
            }

            const float slope_min_rad = layer.slope_min * math::deg_to_rad;
            const float slope_max_rad = layer.slope_max * math::deg_to_rad;
            const float slope_range   = max(slope_max_rad - slope_min_rad, 1e-3f);
            const bool reads_surface  = (layer.habitat >= 1 && layer.habitat <= 3) || layer.ground_mask != 0 ||
                                        layer.mask_channel >= 0 ||
                                        layer.curvature_influence  != 0.0f ||
                                        layer.flow_influence       != 0.0f ||
                                        layer.occlusion_influence  != 0.0f ||
                                        layer.insolation_influence != 0.0f ||
                                        layer.wear_influence       != 0.0f ||
                                        layer.deposition_influence != 0.0f ||
                                        layer.talus_influence      != 0.0f;

            auto mask_of = [&layer](const TerrainSurfaceSample& s) -> float
            {
                if (layer.mask_channel == 0)
                {
                    return s.mask_grass;
                }
                if (layer.mask_channel == 1)
                {
                    return s.mask_trees;
                }
                if (layer.mask_channel == 2)
                {
                    return s.mask_rocks;
                }

                return 1.0f;
            };

            // one weight per triangle, 0 rejects the ground and 1 is ground the rule fully accepts,
            // the count follows the sum so density stays an honest instances per hectare figure
            auto weigh_point = [&](const Vector3& position, float slope, bool footprint = false) -> float
            {
                const float height = position.y - ctx.sea_local;
                if (!footprint && (slope < slope_min_rad ||
                    slope > slope_max_rad ||
                    height < layer.height_min ||
                    height > layer.height_max))
                {
                    return 0.0f;
                }

                float weight = 1.0f;

                if (!footprint && layer.habitat == 4)
                    weight *= terrain_habitat::weight(layer.habitat,
                        position.x + ctx.tile_offset.x, position.z + ctx.tile_offset.z);

                if (!footprint && layer.height_fade > 0.0f)
                {
                    weight *= saturate((height - layer.height_min) / layer.height_fade);
                }

                if (!footprint && layer.slope_bias != 0.0f)
                {
                    const float t = saturate((slope - slope_min_rad) / slope_range);
                    weight *= layer.slope_bias > 0.0f ?
                        powf(t, layer.slope_bias) :
                        powf(1.0f - t, -layer.slope_bias);
                }

                if (reads_surface && ctx.sample_surface)
                {
                    TerrainSurfaceSample sample;
                    if (!ctx.sample_surface(
                        position.x + ctx.tile_offset.x,
                        position.z + ctx.tile_offset.z,
                        sample, !footprint && layer.habitat >= 1 && layer.habitat <= 3
                    ))
                        return 0.0f;

                    if (layer.ground_mask != 0 && (layer.ground_mask & (1u << sample.dominant_layer)) == 0)
                    {
                        return 0.0f;
                    }

                    if (layer.mask_channel >= 0)
                    {
                        const float mask = mask_of(sample);
                        if (mask < layer.mask_min)
                        {
                            return 0.0f;
                        }
                        weight *= mask;
                    }

                    // Flatter ground at the foot of a cliff is valid support. Keep actual
                    // exclusions, but slope and analysis preferences only choose the anchor.
                    if (footprint)
                        return weight;

                    // same push the surface rules use, so an influence reads the same on both sides
                    if (layer.habitat == 1) weight *= sample.woodland;
                    if (layer.habitat == 2) weight *= sample.grove;
                    if (layer.habitat == 3) weight *= sample.scrub;

                    float push = 0.0f;
                    push += layer.curvature_influence  * (sample.curvature * 2.0f - 1.0f);
                    push += layer.flow_influence       * (sample.flow * 2.0f - 1.0f);
                    push += layer.occlusion_influence  * (1.0f - sample.occlusion * 2.0f);
                    push += layer.insolation_influence * (sample.insolation * 2.0f - 1.0f);
                    push += layer.wear_influence       * (sample.wear * 2.0f - 1.0f);
                    push += layer.deposition_influence * (sample.deposition * 2.0f - 1.0f);
                    push += layer.talus_influence      * (sample.talus * 2.0f - 1.0f);
                    weight *= exp2f(clamp(push, -1.0f, 1.0f) * 1.25f);
                }

                return saturate(weight);
            };

            if (layer.mountain_rocks)
            {
                if (!ctx.mesh_bounds || !ctx.sample_ground)
                    return;
                auto sample = [&](float x, float z, terrain_placement::Surface& ground) -> bool
                {
                    if (!ctx.sample_ground(x, z, ground))
                        return false;
                    const Vector3 local = Vector3(x, ground.height, z) - ctx.tile_offset;
                    ground.weight = weigh_point(local, acosf(saturate(ground.normal.y)));
                    ground.allowed = weigh_point(local, 0.0f, true) > 0.0f;
                    return true;
                };
                terrain_placement::mountain_formations(layer, *ctx.mesh_bounds,
                    tile_min_x + ctx.tile_offset.x, tile_min_z + ctx.tile_offset.z,
                    tile_max_x + ctx.tile_offset.x, tile_max_z + ctx.tile_offset.z,
                    ctx.sea_local + ctx.tile_offset.y, ctx.tile_offset, sample, transforms_out);
                if (coverage_out)
                {
                    float accepted = 0.0f;
                    for (const TriangleData& tri : tile_triangle_data)
                        accepted += weigh_point(tri.centroid, tri.slope_radians);
                    *coverage_out = accepted / max(static_cast<float>(tile_triangle_data.size()), 1.0f);
                }
                return;
            }

            vector<uint32_t> acceptable_triangles;
            vector<float> acceptable_weights;
            acceptable_triangles.reserve(tile_triangle_data.size());
            acceptable_weights.reserve(tile_triangle_data.size());
            float weight_sum = 0.0f;
            for (uint32_t i = 0; i < tile_triangle_data.size(); i++)
            {
                const TriangleData& tri = tile_triangle_data[i];

                // centroid only, a triangle that merely clips the snow line must still be able to
                // hold trees on the side that is actually below it
                const float weight = weigh_point(tri.centroid, tri.slope_radians);
                if (weight <= 1e-6f)
                {
                    continue;
                }

                acceptable_triangles.push_back(i);
                acceptable_weights.push_back(weight);
                weight_sum += weight;
            }

            if (coverage_out)
            {
                *coverage_out = weight_sum / max(static_cast<float>(tile_triangle_data.size()), 1.0f);
            }

            if (acceptable_triangles.empty() || weight_sum <= 1e-6f)
            {
                return;
            }

            vector<float> weight_prefix(acceptable_weights.size());
            {
                float running = 0.0f;
                for (size_t i = 0; i < acceptable_weights.size(); i++)
                {
                    running += acceptable_weights[i];
                    weight_prefix[i] = running;
                }
            }

            auto pick_weighted_local = [&](mt19937& generator) -> uint32_t
            {
                uniform_real_distribution<float> pick_dist(0.0f, weight_sum);
                const float x = pick_dist(generator);
                auto it = lower_bound(weight_prefix.begin(), weight_prefix.end(), x);
                uint32_t local = static_cast<uint32_t>(distance(weight_prefix.begin(), it));
                if (local >= acceptable_triangles.size())
                {
                    local = static_cast<uint32_t>(acceptable_triangles.size() - 1);
                }
                return local;
            };

            // instance count follows the accepted weight, a tile that is 10 percent meadow gets 10
            // percent of the instances instead of a flat scatter across every triangle that passed
            // the area factor is what makes density independent of the mesh resolution
            const float per_triangle = layer.density * ctx.triangle_area * (1.0f / 10000.0f);
            const float expected     = per_triangle * weight_sum;
            uint32_t adjusted_count  = static_cast<uint32_t>(expected);
            {
                uint32_t h = tile_index * 2654435761u + layer.seed * 2246822519u + 1013904223u;
                h = (h ^ (h >> 16)) * 0x7feb352du;
                h = (h ^ (h >> 15)) * 0x846ca68bu;
                h = h ^ (h >> 16);
                const float roll = static_cast<float>(h & 0xffffu) * (1.0f / 65535.0f);
                if (roll < (expected - floorf(expected)))
                {
                    adjusted_count++;
                }
            }
            if (layer.max_per_tile > 0 && adjusted_count > layer.max_per_tile)
            {
                adjusted_count = layer.max_per_tile;
            }
            transforms_out.resize(adjusted_count);
            if (adjusted_count == 0)
            {
                return;
            }

            // setup cluster parameters
            const float clump_radius = max(layer.clump_radius, 0.0f);
            float safe_min_x   = tile_min_x + clump_radius;
            float safe_max_x   = tile_max_x - clump_radius;
            float safe_min_z   = tile_min_z + clump_radius;
            float safe_max_z   = tile_max_z - clump_radius;
            bool has_safe_zone = (safe_min_x < safe_max_x) && (safe_min_z < safe_max_z);

            uint32_t cluster_count              = adjusted_count;
            uint32_t base_instances_per_cluster = 1;
            uint32_t remainder_instances        = 0;
            if (layer.clump_count > 1)
            {
                cluster_count              = max(1u, adjusted_count / layer.clump_count);
                base_instances_per_cluster = adjusted_count / cluster_count;
                remainder_instances        = adjusted_count % cluster_count;
            }
            vector<ClusterData> clusters(cluster_count);

            // place cluster centers
            auto place_cluster = [&](uint32_t start_index, uint32_t end_index)
            {
                uniform_real_distribution<float> dist(0.0f, 1.0f);
                const uint32_t max_attempts = 50;

                for (uint32_t i = start_index; i < end_index; i++)
                {
                    // seeded per cluster, not per work chunk, so the layout does not follow the thread count
                    mt19937 generator(tile_index * 1000003u + i * 31u + layer.seed * 7919u + 12345u);
                    Vector3 position;
                    uint32_t tri_idx;
                    uint32_t attempts = 0;

                    do
                    {
                        tri_idx           = acceptable_triangles[pick_weighted_local(generator)];
                        const TriangleData& tri = tile_triangle_data[tri_idx];

                        float r1      = dist(generator);
                        float r2      = dist(generator);
                        float sqrt_r1 = sqrtf(r1);
                        float u       = 1.0f - sqrt_r1;
                        float v       = r2 * sqrt_r1;
                        position      = tri.v0 + u * tri.v1_minus_v0 + v * tri.v2_minus_v0 + tri.normal * layer.surface_offset;
                        attempts++;

                        if (!has_safe_zone || clump_radius <= 0.0f)
                        {
                            break;
                        }

                    } while (attempts < max_attempts &&
                             (position.x < safe_min_x || position.x > safe_max_x ||
                              position.z < safe_min_z || position.z > safe_max_z));

                    clusters[i] = { position, tri_idx };
                }
            };
            ThreadPool::ParallelLoop(place_cluster, cluster_count);

            // build spatial grid for nearby triangle lookup
            vector<vector<uint32_t>> cluster_nearby_tris(cluster_count);
            const float max_effective_radius = clump_radius * 1.6f;
            const float cell_size            = max(max_effective_radius, 1.0f);

            int32_t grid_min_x  = static_cast<int32_t>(floorf(tile_min_x / cell_size));
            int32_t grid_min_z  = static_cast<int32_t>(floorf(tile_min_z / cell_size));
            int32_t grid_max_x  = static_cast<int32_t>(floorf(tile_max_x / cell_size));
            int32_t grid_width  = grid_max_x - grid_min_x + 1;

            unordered_map<int64_t, vector<uint32_t>> spatial_grid;
            if (clump_radius > 0.0f)
            {
                for (uint32_t t = 0; t < static_cast<uint32_t>(acceptable_triangles.size()); t++)
                {
                    uint32_t tri_idx  = acceptable_triangles[t];
                    const TriangleData& tri = tile_triangle_data[tri_idx];
                    int32_t cell_x    = static_cast<int32_t>(floorf(tri.centroid.x / cell_size)) - grid_min_x;
                    int32_t cell_z    = static_cast<int32_t>(floorf(tri.centroid.z / cell_size)) - grid_min_z;
                    int64_t cell_key  = static_cast<int64_t>(cell_z) * grid_width + cell_x;
                    spatial_grid[cell_key].push_back(t);
                }
            }

            // find triangles within cluster radius using organic noise shape
            auto compute_nearby = [&](uint32_t start_index, uint32_t end_index)
            {
                for (uint32_t c = start_index; c < end_index; c++)
                {
                    auto& nearby    = cluster_nearby_tris[c];
                    ClusterData& cluster = clusters[c];
                    Vector2 cluster_xz(cluster.center_position.x, cluster.center_position.z);

                    if (clump_radius <= 0.0f)
                    {
                        nearby.push_back(cluster.center_tri_idx);
                        continue;
                    }

                    // generate noise parameters from cluster position
                    float seed1 = (cluster.center_position.x * 12.9898f + cluster.center_position.z * 78.233f) * 43758.5453f;
                    float seed2 = (cluster.center_position.x * 39.346f + cluster.center_position.z * 11.135f) * 23421.631f;
                    float seed3 = (cluster.center_position.z * 47.134f + cluster.center_position.x * 93.271f) * 67823.183f;
                    seed1 -= floorf(seed1);
                    seed2 -= floorf(seed2);
                    seed3 -= floorf(seed3);

                    float freq1  = 2.3f + seed1 * 1.4f;
                    float freq2  = 3.7f + seed2 * 2.1f;
                    float freq3  = 5.1f + seed3 * 2.8f;
                    float freq4  = 1.7f + seed1 * 0.8f;
                    float freq5  = 7.3f + seed2 * 3.2f;
                    float phase1 = seed1 * pi_2;
                    float phase2 = seed2 * pi_2;
                    float phase3 = seed3 * pi_2;
                    float phase4 = (seed1 + seed2) * pi;
                    float phase5 = (seed2 + seed3) * pi;

                    // query nearby grid cells
                    const float ragged = saturate(layer.clump_raggedness);
                    const float max_radius = clump_radius * 1.6f;
                    const float min_radius = clump_radius * 0.4f;
                    int32_t cell_x     = static_cast<int32_t>(floorf(cluster_xz.x / cell_size)) - grid_min_x;
                    int32_t cell_z     = static_cast<int32_t>(floorf(cluster_xz.y / cell_size)) - grid_min_z;
                    int32_t cell_range = static_cast<int32_t>(ceilf(max_radius / cell_size));

                    for (int32_t dz = -cell_range; dz <= cell_range; dz++)
                    {
                        for (int32_t dx = -cell_range; dx <= cell_range; dx++)
                        {
                            int64_t cell_key = static_cast<int64_t>(cell_z + dz) * grid_width + (cell_x + dx);
                            auto grid_it     = spatial_grid.find(cell_key);
                            if (grid_it == spatial_grid.end())
                            {
                                continue;
                            }

                            for (uint32_t t : grid_it->second)
                            {
                                uint32_t tri_idx  = acceptable_triangles[t];
                                const TriangleData& tri = tile_triangle_data[tri_idx];
                                Vector2 tri_xz(tri.centroid.x, tri.centroid.z);
                                Vector2 offset  = tri_xz - cluster_xz;
                                float dist_sq   = offset.LengthSquared();
                                // Only the annulus between the two clamped radii
                                // depends on the angular noise. Keep the grid and
                                // candidate order unchanged for deterministic bakes.
                                if (dist_sq > max_radius * max_radius)
                                    continue;
                                if (ragged == 0.0f || dist_sq <= min_radius * min_radius)
                                {
                                    if (ragged != 0.0f || dist_sq <= clump_radius * clump_radius)
                                        nearby.push_back(tri_idx);
                                    continue;
                                }
                                float dist      = sqrtf(dist_sq);
                                float angle     = atan2f(offset.y, offset.x);
                                float norm_dist = dist / clump_radius;

                                // layered noise for organic blob shape
                                float noise1     = sinf(angle * freq1 + phase1) * 0.18f;
                                float noise2     = sinf(angle * freq2 + phase2) * 0.14f;
                                float noise3     = sinf(angle * freq3 + phase3) * 0.10f;
                                float noise4     = cosf(angle * freq4 + phase4) * 0.20f;
                                float noise5     = sinf(angle * freq5 + phase5) * 0.06f;
                                float dist_noise = sinf(norm_dist * 3.14159f + seed1 * 6.28f) * 0.12f * norm_dist;
                                float pos_noise  = sinf(offset.x * 0.3f + seed2 * 10.0f) * cosf(offset.y * 0.3f + seed3 * 10.0f) * 0.08f;

                                // raggedness of 0 leaves a clean circle, 1 is the full organic blob
                                float radius_variation = 1.0f + (noise1 + noise2 + noise3 + noise4 + noise5 + dist_noise + pos_noise) * ragged;
                                radius_variation       = fmaxf(0.4f, fminf(1.6f, radius_variation));

                                float effective_radius = clump_radius * radius_variation;
                                if (dist_sq <= effective_radius * effective_radius)
                                {
                                    nearby.push_back(tri_idx);
                                }
                            }
                        }
                    }

                    if (nearby.empty())
                    {
                        nearby.push_back(cluster.center_tri_idx);
                    }
                }
            };
            ThreadPool::ParallelLoop(compute_nearby, cluster_count);

            // One byte per slot, avoiding vector<bool>'s shared-word writes from parallel jobs.
            vector<uint8_t> placed(adjusted_count, 0);
            // place instances within clusters
            auto place_mesh = [&](uint32_t start_index, uint32_t end_index)
            {
                uniform_real_distribution<float> dist(0.0f, 1.0f);
                uniform_real_distribution<float> angle_dist(0.0f, 360.0f);
                uint32_t larger_cluster_size = base_instances_per_cluster + 1;

                for (uint32_t i = start_index; i < end_index; i++)
                {
                    mt19937 generator(tile_index * 2000003u + i * 37u + layer.seed * 104729u + 67890u);

                    // map instance to cluster
                    uint32_t cluster_idx;
                    if (i < remainder_instances * larger_cluster_size)
                    {
                        cluster_idx = i / larger_cluster_size;
                    }
                    else
                    {
                        cluster_idx = remainder_instances + (i - remainder_instances * larger_cluster_size) / base_instances_per_cluster;
                    }

                    auto& nearby = cluster_nearby_tris[cluster_idx];
                    if (nearby.empty())
                    {
                        continue;
                    }

                    uniform_int_distribution<int> nearby_dist(0, static_cast<int>(nearby.size()) - 1);
                    Vector3 position;
                    bool accepted = false;
                    uint32_t tri_idx = nearby[nearby_dist(generator)];
                    const uint32_t max_point_attempts = 8;
                    for (uint32_t attempt = 0; attempt < max_point_attempts; attempt++)
                    {
                        tri_idx = nearby[nearby_dist(generator)];
                        const TriangleData& candidate = tile_triangle_data[tri_idx];

                        float r1      = dist(generator);
                        float r2      = dist(generator);
                        float sqrt_r1 = sqrtf(r1);
                        float u       = 1.0f - sqrt_r1;
                        float v       = r2 * sqrt_r1;
                        // along the face normal, the same axis the sink uses, so a lift on a slope stays a lift
                        position = candidate.v0 + u * candidate.v1_minus_v0 + v * candidate.v2_minus_v0
                            + candidate.normal * layer.surface_offset;

                        // Test the actual unoffset point, including altitude and ground type.
                        const Vector3 ground = position - candidate.normal * layer.surface_offset;
                        const float weight = weigh_point(ground, candidate.slope_radians);
                        if (weight > 0.0f && dist(generator) < weight)
                        {
                            accepted = true;
                            break;
                        }
                    }
                    if (!accepted)
                        continue;
                    const TriangleData& tri = tile_triangle_data[tri_idx];

                    // rotation, align is a continuous lean into the slope so a rule can sit a prop
                    // anywhere between upright and flat on the face
                    const Quaternion yaw = Quaternion::FromEulerAngles(0.0f, angle_dist(generator), 0.0f);
                    Quaternion rotation;
                    if (layer.flags & TerrainScatterFlags_Tumble)
                    {
                        rotation = Quaternion::FromEulerAngles(
                            angle_dist(generator),
                            angle_dist(generator),
                            angle_dist(generator)
                        );
                    }
                    else if (layer.align_to_normal <= 0.001f)
                    {
                        rotation = yaw;
                    }
                    else if (layer.align_to_normal >= 0.999f)
                    {
                        rotation = tri.rotation_to_normal * yaw;
                    }
                    else
                    {
                        const Quaternion lean = Quaternion::Lerp(
                            Quaternion::Identity,
                            tri.rotation_to_normal,
                            layer.align_to_normal
                        );
                        rotation = lean * yaw;
                    }

                    // size, either a straight pick from the range or driven by where the ground sits
                    // in the slope and altitude bands
                    const float gradient_weight = layer.size_from_slope + layer.size_from_altitude;
                    float size                  = 0.0f;
                    if (gradient_weight > 0.0f)
                    {
                        const float relief = max(tri.centroid.y - ctx.sea_local, 16.0f);
                        const float alt_t  = sqrtf(saturate(relief / max(layer.altitude_span, 16.0f)));
                        const float slope_t = saturate((tri.slope_radians - slope_min_rad) / slope_range);
                        const float t = saturate(
                            (alt_t * layer.size_from_altitude + slope_t * layer.size_from_slope) / gradient_weight
                        );
                        size = lerp(layer.size_min, layer.size_max, t);
                        size *= lerp(0.85f, 1.2f, dist(generator));
                    }
                    else if (layer.flags & TerrainScatterFlags_LogSize)
                    {
                        const float log_min = logf(max(layer.size_min, 1e-4f));
                        const float log_max = logf(max(layer.size_max, 1e-4f));
                        size = expf(lerp(log_min, log_max, dist(generator)));
                    }
                    else
                    {
                        size = lerp(layer.size_min, layer.size_max, dist(generator));
                    }

                    if (layer.giant_chance > 0.0f && dist(generator) < layer.giant_chance)
                    {
                        const float giant = layer.giant_size > 0.0f ? layer.giant_size : layer.size_max;
                        size = lerp(giant * 0.55f, giant, dist(generator));
                    }

                    const float scale = max(size, 0.0f) * layer.mesh_scale;
                    if (layer.sink > 0.0f)
                    {
                        position -= tri.normal * (scale * layer.sink);
                    }

                    transforms_out[i] = Matrix::CreateScale(scale) * Matrix::CreateRotation(rotation) * Matrix::CreateTranslation(position);
                    placed[i] = 1;
                }
            };
            ThreadPool::ParallelLoop(place_mesh, adjusted_count);
            size_t kept = 0;
            for (size_t i = 0; i < transforms_out.size(); ++i)
                if (placed[i])
                    transforms_out[kept++] = transforms_out[i];
            transforms_out.resize(kept);
        }
    }

    namespace
    {
        filesystem::path terrain_tile_path(const string& resources, uint64_t key)
        {
            auto path = generated_cache::Path(resources, "terrain_tiles", key);
            if (!path.empty()) path.replace_extension(".mesh");
            return path;
        }

        shared_ptr<Mesh> load_terrain_tile(const string& resources, uint64_t key)
        {
            const auto path = terrain_tile_path(resources, key);
            error_code error;
            if (path.empty() || !filesystem::exists(path, error)) return {};
            auto tile = make_shared<Mesh>();
            if (!tile->LoadNativeCpu(path.string()) || tile->GetSubMeshCount() != 1 || tile->GetSubMesh(0).clusters.empty())
                return {};
            generated_cache::Touch(path);
            return tile;
        }
    }

    using RoadPair = array<uint32_t, 2>;
    static constexpr uint32_t road_grid_size = 1024;
    static bool valid_road_exclusions(const vector<Vector4>& cached);

    // Read the last load's tiles and exclusion grid while the rest of the
    // scene loads. No world or terrain pointers escape to the worker. Actual
    // use still requires matching final, road-graded geometry keys.
    struct Terrain::Preload
    {
        // A bulk digest lets unchanged data reuse its original byte-at-a-time
        // key. Older bakes and edited surfaces still use exactly the same keys.
        struct Digest
        {
            uint64_t input = 0;
            uint64_t key = 0;
            bool operator==(const Digest&) const = default;
        };
        struct Header
        {
            uint64_t shoreline = 0;
            Digest erosion, analysis, roads, exclusions;
            bool operator==(const Header&) const = default;
        };
        struct Reads
        {
            vector<uint64_t> keys;
            vector<shared_ptr<Mesh>> tiles;
            vector<Vector4> exclusions;
        };
        Header previous, current;
        uint64_t id;
        filesystem::path path;
        shared_ptr<Reads> reads = make_shared<Reads>();
        vector<uint64_t> keys;
        future<void> ready;

        Preload(const string& resources, uint64_t recipe, uint32_t tile_count)
        {
            generated_cache::Hash hash;
            hash.Add(uint32_t(1)); // preload and shoreline policy
            hash.Add(recipe);
            id = hash.value;
            path = generated_cache::Path(resources, "terrain_preload", id);
            vector<Header> headers;
            if (!generated_cache::Load(path, id, headers, reads->keys) || headers.size() != 1 || reads->keys.size() != tile_count)
            {
                reads->keys.clear();
                return;
            }
            previous = headers.front();
            ready = ThreadPool::AddTask([data = reads, resources, tile_count, exclusion = previous.exclusions.key]
            {
                data->tiles.resize(tile_count);
                atomic<uint32_t> next = 0;
                ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
                {
                    for (uint32_t i = next.fetch_add(1); i <= tile_count; i = next.fetch_add(1))
                    {
                        if (i == 0)
                        {
                            if (exclusion && generated_cache::Load(generated_cache::Path(resources, "road_exclusions", exclusion),
                                exclusion, data->exclusions))
                            {
                                if (!valid_road_exclusions(data->exclusions)) data->exclusions.clear();
                            }
                        }
                        else
                            data->tiles[i - 1] = load_terrain_tile(resources, data->keys[i - 1]);
                    }
                }, min(tile_count + 1, 8u)); // leave workers for required entity and road loads
            });
        }
    };

    void Terrain::FinishPreload()
    {
        if (!m_preload) return;
        auto load = move(m_preload);
        if (load->ready.valid()) load->ready.get();
        if (!load->keys.empty() && (load->keys != load->reads->keys || load->current != load->previous))
            generated_cache::Save(load->path, load->id, vector<Preload::Header>{load->current}, load->keys);
    }

    Terrain::Terrain(Entity* entity) : Component(entity)
    {
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_min_y, SetMinY, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_max_y, SetMaxY, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_level_sea, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_level_snow, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_smoothing, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_density, SetDensity, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_scale, SetScale, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_create_border, SetCreateBorder, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_width, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_height, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_area_km2, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_height_samples, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_vertex_count, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_index_count, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_triangle_count, uint32_t);

        m_layer_rules    = TerrainLayerDefaults::Get();
        m_scatter_layers = TerrainScatterDefaults::Get();

        m_material = make_shared<Material>();
        m_material->SetObjectName("terrain");
        ApplyDefaultMaterial();
    }

    Terrain::~Terrain()
    {
        FinishRoadWindow();

        // a regenerate on the thread pool holds a raw pointer to this, tearing the arrays down under
        // it is a crash, wait it out
        while (m_worker_busy.load(memory_order_acquire) > 0)
        {
            this_thread::sleep_for(chrono::milliseconds(1));
        }

        FinishGenerate();

        Renderer::ClearTerrain(m_material.get());

        m_height_map_seed = nullptr;
        m_height_map_final_retired.reset();
        m_height_map_final.reset();
        m_height_map_gpu_retired.reset();
        m_height_map_gpu.reset();
        m_detail_table_gpu_retired.reset();
        m_detail_atlas_gpu_retired.reset();
        m_detail_table_gpu.reset();
        m_detail_atlas_gpu.reset();
        m_map_a_retired.reset();
        m_map_b_retired.reset();
        m_prop_mask_retired.reset();
        m_map_a.reset();
        m_map_b.reset();
        m_prop_mask.reset();
    }

    void Terrain::ApplyDefaultMaterial()
    {
        if (!m_material)
        {
            m_material = make_shared<Material>();
            m_material->SetObjectName("terrain");
        }

        // the surface material carries no layer textures, it only marks the draw as terrain and
        // holds the uv scale, everything visible comes from the layer materials
        m_material->SetResourceName(string("terrain") + EXTENSION_MATERIAL);
        m_material->SetPersistent(false); // always built here, saving it only leaves a copy behind per save
        m_material->SetProperty(MaterialProperty::IsTerrain, 1.0f);
        // texture repeats per meter, the shader maps planar world xz, a 4k albedo over 7 meters still
        // leaves close to 600 texels per meter, so the density costs nothing and the repeat halves
        m_material->SetProperty(MaterialProperty::TextureTilingX, 0.15f);
        m_material->SetProperty(MaterialProperty::TextureTilingY, 0.15f);
        m_material->SetProperty(MaterialProperty::Tessellation, 0.0f);

        if (!m_material->GetResourceFilePath().empty())
        {
            m_material = ResourceCache::Cache(m_material);
        }

        RefreshLayers();
    }

    Material* Terrain::GetLayerMaterial(uint32_t index) const
    {
        return index < terrain_layer_max ? m_layer_materials[index].get() : nullptr;
    }

    bool Terrain::IsLayerEnabled(uint32_t index) const
    {
        return index < terrain_layer_max &&
               m_layer_materials[index] != nullptr &&
               m_layer_rules[index].weight_bias > 0.0f;
    }

    void Terrain::SetLayerQuality(uint32_t quality)
    {
        m_layer_quality = clamp(quality, 1u, 4u);
        PushToRenderer();
    }

    void Terrain::SetDebugView(TerrainDebugView view)
    {
        m_debug_view = view;
        PushToRenderer();
    }

    void Terrain::RefreshLayers()
    {
        // a layer is only built when its folder holds an albedo, anything else it is missing just
        // falls back to a material property, so a partial folder still produces a usable layer
        // Texture decoding and packing are independent between folders. Keep
        // duplicate folder rules together so shared texture bytes have one writer.
        vector<vector<uint32_t>> groups;
        unordered_map<string, size_t> group_by_folder;
        for (uint32_t i = 0; i < terrain_layer_max; ++i)
        {
            string folder = filesystem::path("surfaces/" + m_layer_rules[i].name).lexically_normal().generic_string();
            transform(folder.begin(), folder.end(), folder.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
            auto [it, inserted] = group_by_folder.emplace(folder, groups.size());
            if (inserted)
            {
                groups.emplace_back();
            }
            groups[it->second].push_back(i);
        }
        ThreadPool::ParallelLoop([this, &groups](uint32_t start, uint32_t end)
        {
            for (uint32_t group = start; group < end; ++group)
            {
                for (uint32_t i : groups[group])
                {
                    const TerrainLayerRule& rule = m_layer_rules[i];
                    const string folder          = "surfaces/" + rule.name + "/";
                    const string albedo          = folder + "albedo.png";

                    if (rule.name.empty() || !FileSystem::Exists(albedo))
                    {
                        m_layer_materials[i] = nullptr;
                        continue;
                    }

                    if (m_layer_materials[i] &&
                        m_layer_materials[i]->GetObjectName() == "terrain_layer_" + rule.name &&
                        m_layer_materials[i]->GetResourceState() == ResourceState::PreparedForGpu)
                    {
                        BindLayerPaint(i);
                        continue;
                    }

                    if (!m_layer_materials[i])
                    {
                        m_layer_materials[i] = make_shared<Material>();
                    }

                    shared_ptr<Material>& layer = m_layer_materials[i];
                    layer->SetPersistent(false);
                    layer->SetObjectName("terrain_layer_" + rule.name);
                    layer->SetResourceName("terrain_layer_" + rule.name + EXTENSION_MATERIAL);
                    layer->SetProperty(MaterialProperty::IsTerrain, 1.0f);
                    // a fresh material defaults both of these to zero, which would flatten every layer
                    // normal, the renderer replaces them with the rule's normal strength and parallax depth
                    // when it uploads the layer, these only cover a path that reads the material directly
                    layer->SetProperty(MaterialProperty::Normal, 1.0f);
                    layer->SetProperty(MaterialProperty::Height, 1.0f);

                    layer->SetTexture(MaterialTextureType::Color, albedo, 0);

                    auto optional_path = [&folder](const char* file) -> string
                    {
                        const string path = folder + file;
                        return FileSystem::Exists(path) ? path : string{};
                    };

                    if (const string normal_path = optional_path("normal.png"); !normal_path.empty())
                    {
                        layer->SetTexture(MaterialTextureType::Normal, normal_path, 0);
                    }
                    layer->SetPackedSources(
                        0,
                        optional_path("occlusion.png"),
                        optional_path("roughness.png"),
                        string{},
                        optional_path("height.png")
                    );

                    // no render component owns a layer, so nothing else would ever pack its orm, compress
                    // it or upload it, the call guards itself against a second pass
                    layer->PrepareForGpu();
                    BindLayerPaint(i);
                }
            }

        }, static_cast<uint32_t>(groups.size()));

        PushToRenderer();
    }

    void Terrain::PushToRenderer() const
    {
        if (!m_material)
        {
            return;
        }

        Renderer::TerrainParams params;
        params.surface       = m_material.get();
        params.map_a         = m_map_a.get();
        params.map_b         = m_map_b.get();
        params.height_map    = m_height_map_gpu.get();
        params.detail_table  = m_detail_table_gpu.get();
        params.detail_atlas  = m_detail_atlas_gpu.get();
        params.detail_subdivisions = m_detail_table_gpu ? m_detail_gpu_subdivisions : 0;
        params.world_mapping = m_world_mapping;
        // the shader compares world y, so this is the world sea, the same one the cpu bakes with
        params.sea_level     = ResolveSeaLevelWorld();
        params.snow_level    = m_level_snow;
        params.snow_amount   = m_snow_amount;
        params.wetness       = m_wetness;
        params.blend_height  = m_blend_height;
        params.quality       = m_layer_quality;
        params.debug_view    = static_cast<uint32_t>(m_debug_view);

        for (uint32_t i = 0; i < terrain_layer_max; i++)
        {
            params.layer_materials[i] = m_layer_materials[i].get();
            params.layer_rules[i]     = m_layer_rules[i];
            if (m_paint_textures[i])
                params.layer_rules[i].flags |= TerrainLayerFlags_Painted;
        }

        Renderer::SetTerrain(params);
    }

    void Terrain::SaveLayerRule(pugi::xml_node& rule_node, const TerrainLayerRule& rule)
    {
        rule_node.append_attribute("name")            = rule.name.c_str();
        rule_node.append_attribute("slope_min")       = rule.slope_min;
        rule_node.append_attribute("slope_max")       = rule.slope_max;
        rule_node.append_attribute("height_min")      = rule.height_min;
        rule_node.append_attribute("height_max")      = rule.height_max;
        rule_node.append_attribute("curvature")       = rule.curvature_influence;
        rule_node.append_attribute("flow")            = rule.flow_influence;
        rule_node.append_attribute("occlusion")       = rule.occlusion_influence;
        rule_node.append_attribute("insolation")      = rule.insolation_influence;
        rule_node.append_attribute("wear")            = rule.wear_influence;
        rule_node.append_attribute("deposition")      = rule.deposition_influence;
        rule_node.append_attribute("talus")           = rule.talus_influence;
        rule_node.append_attribute("tiling_scale")    = rule.tiling_scale;
        rule_node.append_attribute("blend_contrast")  = rule.blend_contrast;
        rule_node.append_attribute("porosity")        = rule.porosity;
        rule_node.append_attribute("macro_strength")  = rule.macro_strength;
        rule_node.append_attribute("weight_bias")     = rule.weight_bias;
        rule_node.append_attribute("flags")           = rule.flags;
        rule_node.append_attribute("surface_cover")   = rule.surface_cover;
        rule_node.append_attribute("sand")            = rule.sand;
        rule_node.append_attribute("clearing")        = rule.clearing;
        rule_node.append_attribute("parallax")        = rule.parallax;
        rule_node.append_attribute("normal_strength") = rule.normal_strength;
        if (rule.particle_tint[0] >= 0.0f)
        {
            rule_node.append_attribute("particle_tint_r") = rule.particle_tint[0];
            rule_node.append_attribute("particle_tint_g") = rule.particle_tint[1];
            rule_node.append_attribute("particle_tint_b") = rule.particle_tint[2];
        }
    }

    void Terrain::LoadLayerRule(const pugi::xml_node& rule_node, TerrainLayerRule& rule)
    {
        const string name_before = rule.name;

        rule.name                 = rule_node.attribute("name").as_string(rule.name.c_str());
        rule.slope_min            = rule_node.attribute("slope_min").as_float(rule.slope_min);
        rule.slope_max            = rule_node.attribute("slope_max").as_float(rule.slope_max);
        rule.height_min           = rule_node.attribute("height_min").as_float(rule.height_min);
        rule.height_max           = rule_node.attribute("height_max").as_float(rule.height_max);
        rule.curvature_influence  = rule_node.attribute("curvature").as_float(rule.curvature_influence);
        rule.flow_influence       = rule_node.attribute("flow").as_float(rule.flow_influence);
        rule.occlusion_influence  = rule_node.attribute("occlusion").as_float(rule.occlusion_influence);
        rule.insolation_influence = rule_node.attribute("insolation").as_float(rule.insolation_influence);
        rule.wear_influence       = rule_node.attribute("wear").as_float(rule.wear_influence);
        rule.deposition_influence = rule_node.attribute("deposition").as_float(rule.deposition_influence);
        rule.talus_influence      = rule_node.attribute("talus").as_float(rule.talus_influence);
        rule.tiling_scale         = rule_node.attribute("tiling_scale").as_float(rule.tiling_scale);
        rule.blend_contrast       = rule_node.attribute("blend_contrast").as_float(rule.blend_contrast);
        rule.porosity             = rule_node.attribute("porosity").as_float(rule.porosity);
        rule.macro_strength       = rule_node.attribute("macro_strength").as_float(rule.macro_strength);
        rule.weight_bias          = rule_node.attribute("weight_bias").as_float(rule.weight_bias);
        rule.flags                = rule_node.attribute("flags").as_uint(rule.flags) & ~static_cast<uint32_t>(TerrainLayerFlags_Pom);

        // the look of a material belongs to the material, not to the slot it happens to sit in, so a world
        // saved before one of these existed picks it up from the default rule of the same name
        // a rule that kept its name keeps what it already holds, that is the path a live edit takes
        bool cover_default      = rule.surface_cover;
        bool sand_default       = rule.sand;
        bool clearing_default   = rule.clearing;
        float parallax_default  = rule.parallax;
        float normal_default    = rule.normal_strength;
        if (rule.name != name_before)
        {
            cover_default    = false;
            sand_default     = false;
            clearing_default = false;
            parallax_default = 0.0f;
            normal_default   = 1.0f;
            for (const TerrainLayerRule& defaults : TerrainLayerDefaults::Get())
            {
                if (defaults.name == rule.name)
                {
                    cover_default    = defaults.surface_cover;
                    sand_default     = defaults.sand;
                    clearing_default = defaults.clearing;
                    parallax_default = defaults.parallax;
                    normal_default   = defaults.normal_strength;
                }
            }
        }
        rule.surface_cover   = rule_node.attribute("surface_cover").as_bool(cover_default);
        rule.sand            = rule_node.attribute("sand").as_bool(sand_default);
        rule.clearing        = rule_node.attribute("clearing").as_bool(clearing_default);
        rule.parallax        = clamp(rule_node.attribute("parallax").as_float(parallax_default), 0.0f, 0.5f);
        rule.normal_strength = clamp(rule_node.attribute("normal_strength").as_float(normal_default), 0.0f, 4.0f);
        rule.particle_tint = {
            rule_node.attribute("particle_tint_r").as_float(-1.0f),
            rule_node.attribute("particle_tint_g").as_float(-1.0f),
            rule_node.attribute("particle_tint_b").as_float(-1.0f)
        };
    }

    void Terrain::SaveScatterLayer(pugi::xml_node& layer_node, const TerrainScatterLayer& layer)
    {
        layer_node.append_attribute("name")                = layer.name.c_str();
        layer_node.append_attribute("mesh_path")            = layer.mesh_path.c_str();
        layer_node.append_attribute("mesh_variants")        = layer.mesh_variants.c_str();
        layer_node.append_attribute("habitat")              = layer.habitat;
        layer_node.append_attribute("material_folder")      = layer.material_folder.c_str();
        layer_node.append_attribute("enabled")              = layer.enabled;
        layer_node.append_attribute("kind")                 = static_cast<uint32_t>(layer.kind);
        layer_node.append_attribute("mountain_rocks")       = layer.mountain_rocks;
        layer_node.append_attribute("formation_spacing")    = layer.formation_spacing;
        layer_node.append_attribute("formation_length")     = layer.formation_length;
        layer_node.append_attribute("formation_width")      = layer.formation_width;
        layer_node.append_attribute("formation_height")     = layer.formation_height;
        layer_node.append_attribute("formation_jitter")     = layer.formation_jitter;
        layer_node.append_attribute("embed_fraction")       = layer.embed_fraction;
        layer_node.append_attribute("coating")              = layer.coating;
        layer_node.append_attribute("coating_scale")        = layer.coating_scale;
        layer_node.append_attribute("density")              = layer.density;
        layer_node.append_attribute("max_per_tile")         = layer.max_per_tile;
        layer_node.append_attribute("seed")                 = layer.seed;
        layer_node.append_attribute("slope_min")            = layer.slope_min;
        layer_node.append_attribute("slope_max")            = layer.slope_max;
        layer_node.append_attribute("slope_bias")           = layer.slope_bias;
        layer_node.append_attribute("height_min")           = layer.height_min;
        layer_node.append_attribute("height_max")           = layer.height_max;
        layer_node.append_attribute("height_fade")          = layer.height_fade;
        layer_node.append_attribute("curvature")            = layer.curvature_influence;
        layer_node.append_attribute("flow")                 = layer.flow_influence;
        layer_node.append_attribute("occlusion")            = layer.occlusion_influence;
        layer_node.append_attribute("insolation")           = layer.insolation_influence;
        layer_node.append_attribute("wear")                 = layer.wear_influence;
        layer_node.append_attribute("deposition")           = layer.deposition_influence;
        layer_node.append_attribute("talus")                = layer.talus_influence;
        layer_node.append_attribute("ground_mask")          = layer.ground_mask;
        layer_node.append_attribute("mask_channel")         = layer.mask_channel;
        layer_node.append_attribute("mask_min")             = layer.mask_min;
        layer_node.append_attribute("clump_radius")         = layer.clump_radius;
        layer_node.append_attribute("clump_count")          = layer.clump_count;
        layer_node.append_attribute("clump_raggedness")     = layer.clump_raggedness;
        layer_node.append_attribute("clump_coverage")       = layer.clump_coverage;
        layer_node.append_attribute("clump_invert")         = layer.clump_invert;
        layer_node.append_attribute("mesh_scale")           = layer.mesh_scale;
        layer_node.append_attribute("size_min")             = layer.size_min;
        layer_node.append_attribute("size_max")             = layer.size_max;
        layer_node.append_attribute("size_from_slope")      = layer.size_from_slope;
        layer_node.append_attribute("size_from_altitude")   = layer.size_from_altitude;
        layer_node.append_attribute("altitude_span")        = layer.altitude_span;
        layer_node.append_attribute("giant_chance")         = layer.giant_chance;
        layer_node.append_attribute("giant_size")           = layer.giant_size;
        layer_node.append_attribute("align_to_normal")      = layer.align_to_normal;
        layer_node.append_attribute("surface_offset")       = layer.surface_offset;
        layer_node.append_attribute("sink")                 = layer.sink;
        layer_node.append_attribute("blend_height")         = layer.blend_height;
        layer_node.append_attribute("blend_sharpness")      = layer.blend_sharpness;
        layer_node.append_attribute("render_distance")      = layer.render_distance;
        layer_node.append_attribute("shadow_distance")      = layer.shadow_distance;
        layer_node.append_attribute("foliage_tint_r")       = layer.foliage_tint[0];
        layer_node.append_attribute("foliage_tint_g")       = layer.foliage_tint[1];
        layer_node.append_attribute("foliage_tint_b")       = layer.foliage_tint[2];
        layer_node.append_attribute("foliage_scattering")   = layer.foliage_scattering;
        layer_node.append_attribute("grass_ring_0")         = layer.grass_ring_radius[0];
        layer_node.append_attribute("grass_ring_1")         = layer.grass_ring_radius[1];
        layer_node.append_attribute("grass_ring_2")         = layer.grass_ring_radius[2];
        layer_node.append_attribute("grass_cell_0")         = layer.grass_cell_size[0];
        layer_node.append_attribute("grass_cell_1")         = layer.grass_cell_size[1];
        layer_node.append_attribute("grass_cell_2")         = layer.grass_cell_size[2];
        layer_node.append_attribute("flags")                = layer.flags;
    }

    void Terrain::LoadScatterLayer(const pugi::xml_node& layer_node, TerrainScatterLayer& layer, uint32_t index)
    {
        layer.name                 = layer_node.attribute("name").as_string("");
        layer.mesh_path            = layer_node.attribute("mesh_path").as_string("");
        layer.mesh_variants        = layer_node.attribute("mesh_variants").as_string("");
        layer.habitat              = layer_node.attribute("habitat").as_uint(0);
        layer.material_folder      = layer_node.attribute("material_folder").as_string("");
        layer.enabled              = layer_node.attribute("enabled").as_bool(false);
        layer.mountain_rocks       = layer_node.attribute("mountain_rocks").as_bool(false);
        layer.formation_spacing    = layer_node.attribute("formation_spacing").as_float(300.0f);
        layer.formation_length     = layer_node.attribute("formation_length").as_float(300.0f);
        layer.formation_width      = layer_node.attribute("formation_width").as_float(130.0f);
        layer.formation_height     = layer_node.attribute("formation_height").as_float(90.0f);
        layer.formation_jitter     = layer_node.attribute("formation_jitter").as_float(15.0f);
        layer.embed_fraction       = layer_node.attribute("embed_fraction").as_float(0.45f);
        layer.coating              = layer_node.attribute("coating").as_float(layer.mountain_rocks ? 0.65f : 0.0f);
        layer.coating_scale        = layer_node.attribute("coating_scale").as_float(3.0f);
        layer.kind                 = static_cast<TerrainScatterKind>(
            min(layer_node.attribute("kind").as_uint(0), static_cast<uint32_t>(TerrainScatterKind::Max) - 1u));
        layer.density              = layer_node.attribute("density").as_float(8.0f);
        layer.max_per_tile         = layer_node.attribute("max_per_tile").as_uint(0);
        layer.seed                 = layer_node.attribute("seed").as_uint(0);
        layer.slope_min            = layer_node.attribute("slope_min").as_float(0.0f);
        layer.slope_max            = layer_node.attribute("slope_max").as_float(35.0f);
        layer.slope_bias           = layer_node.attribute("slope_bias").as_float(0.0f);
        layer.height_min           = layer_node.attribute("height_min").as_float(1.0f);
        layer.height_max           = layer_node.attribute("height_max").as_float(100000.0f);
        layer.height_fade          = layer_node.attribute("height_fade").as_float(0.0f);
        layer.curvature_influence  = layer_node.attribute("curvature").as_float(0.0f);
        layer.flow_influence       = layer_node.attribute("flow").as_float(0.0f);
        layer.occlusion_influence  = layer_node.attribute("occlusion").as_float(0.0f);
        layer.insolation_influence = layer_node.attribute("insolation").as_float(0.0f);
        layer.wear_influence       = layer_node.attribute("wear").as_float(0.0f);
        layer.deposition_influence = layer_node.attribute("deposition").as_float(0.0f);
        layer.talus_influence      = layer_node.attribute("talus").as_float(0.0f);
        layer.ground_mask          = layer_node.attribute("ground_mask").as_uint(0);
        layer.mask_channel         = layer_node.attribute("mask_channel").as_int(-1);
        layer.mask_min             = layer_node.attribute("mask_min").as_float(0.0f);
        layer.clump_radius         = layer_node.attribute("clump_radius").as_float(0.0f);
        layer.clump_count          = max(layer_node.attribute("clump_count").as_uint(1), 1u);
        layer.clump_raggedness     = layer_node.attribute("clump_raggedness").as_float(1.0f);

        // a world saved before ground cover grew in pockets has no coverage attribute, and it
        // wrote a zero radius because the gpu kinds ignored that field back then. reading it
        // back would load the new look switched off, so those slots take the whole patch set
        // from the engine default instead. only the patch fields, the ring tuning in the file
        // is authored and stays
        if (layer_node.attribute("clump_coverage"))
        {
            layer.clump_coverage = layer_node.attribute("clump_coverage").as_float(0.0f);
            layer.clump_invert   = layer_node.attribute("clump_invert").as_bool(false);
        }
        else if (layer.kind != TerrainScatterKind::Mesh)
        {
            const TerrainScatterLayer& defaults = TerrainScatterDefaults::Get()[index];
            layer.clump_radius     = defaults.clump_radius;
            layer.clump_raggedness = defaults.clump_raggedness;
            layer.clump_coverage   = defaults.clump_coverage;
            layer.clump_invert     = defaults.clump_invert;
        }

        layer.mesh_scale           = layer_node.attribute("mesh_scale").as_float(1.0f);
        layer.size_min             = layer_node.attribute("size_min").as_float(0.8f);
        layer.size_max             = layer_node.attribute("size_max").as_float(1.2f);
        layer.size_from_slope      = layer_node.attribute("size_from_slope").as_float(0.0f);
        layer.size_from_altitude   = layer_node.attribute("size_from_altitude").as_float(0.0f);
        layer.altitude_span        = layer_node.attribute("altitude_span").as_float(180.0f);
        layer.giant_chance         = layer_node.attribute("giant_chance").as_float(0.0f);
        layer.giant_size           = layer_node.attribute("giant_size").as_float(0.0f);
        layer.align_to_normal      = layer_node.attribute("align_to_normal").as_float(1.0f);
        layer.surface_offset       = layer_node.attribute("surface_offset").as_float(0.05f);
        layer.sink                 = layer_node.attribute("sink").as_float(0.0f);
        layer.blend_height         = layer_node.attribute("blend_height").as_float(1.0f);
        layer.blend_sharpness      = layer_node.attribute("blend_sharpness").as_float(0.5f);
        layer.render_distance      = layer_node.attribute("render_distance").as_float(0.0f);
        layer.shadow_distance      = layer_node.attribute("shadow_distance").as_float(150.0f);
        layer.foliage_tint[0]       = layer_node.attribute("foliage_tint_r").as_float(-1.0f);
        layer.foliage_tint[1]       = layer_node.attribute("foliage_tint_g").as_float(-1.0f);
        layer.foliage_tint[2]       = layer_node.attribute("foliage_tint_b").as_float(-1.0f);
        layer.foliage_scattering    = clamp(layer_node.attribute("foliage_scattering").as_float(0.35f), 0.0f, 1.0f);
        layer.grass_ring_radius[0] = layer_node.attribute("grass_ring_0").as_float(55.0f);
        layer.grass_ring_radius[1] = layer_node.attribute("grass_ring_1").as_float(180.0f);
        layer.grass_ring_radius[2] = layer_node.attribute("grass_ring_2").as_float(500.0f);
        layer.grass_cell_size[0]   = layer_node.attribute("grass_cell_0").as_float(0.36f);
        layer.grass_cell_size[1]   = layer_node.attribute("grass_cell_1").as_float(0.82f);
        layer.grass_cell_size[2]   = layer_node.attribute("grass_cell_2").as_float(2.1f);
        layer.flags                = layer_node.attribute("flags").as_uint(TerrainScatterFlags_CastShadows);
    }

    void Terrain::Save(pugi::xml_node& node)
    {
        // height map seed texture path
        if (m_height_map_seed)
        {
            node.append_attribute("height_map_path") = m_height_map_seed->GetResourceFilePath().c_str();
        }

        // configurable parameters
        node.append_attribute("min_y")         = m_min_y;
        node.append_attribute("max_y")         = m_max_y;
        node.append_attribute("level_sea")     = m_level_sea;
        node.append_attribute("level_snow")    = m_level_snow;
        node.append_attribute("shore_width")   = m_shore_width;
        node.append_attribute("smoothing")     = m_smoothing;
        node.append_attribute("density")       = m_density;
        node.append_attribute("scale")         = m_scale;
        node.append_attribute("tile_count")    = m_tile_count;
        node.append_attribute("create_border") = m_create_border;
        node.append_attribute("spawn_biome_props")   = m_spawn_biome_props;
        node.append_attribute("layer_quality") = m_layer_quality;
        node.append_attribute("snow_amount")   = m_snow_amount;
        node.append_attribute("wetness")       = m_wetness;
        node.append_attribute("blend_height")  = m_blend_height;

        // surface layer rules, these are authored per world exactly like the scatter rules are
        pugi::xml_node layers_node = node.append_child("layers");
        for (uint32_t i = 0; i < terrain_layer_max; ++i)
        {
            pugi::xml_node rule_node = layers_node.append_child("layer");

            SaveLayerRule(rule_node, m_layer_rules[i]);
            if (!m_paint_pixels[i].empty())
            {
                if (m_paint_encoded[i].empty())
                    m_paint_encoded[i] = encode_paint(m_paint_pixels[i]);
                rule_node.append_attribute("paint_512_lz4") = m_paint_encoded[i].c_str();
            }
        }

        // scatter layers, the whole prop rule set travels with the world
        pugi::xml_node scatter_node = node.append_child("scatter");
        for (const TerrainScatterLayer& layer : m_scatter_layers)
        {
            pugi::xml_node layer_node = scatter_node.append_child("layer");

            SaveScatterLayer(layer_node, layer);
        }

        // pads cut for snapped floors, regenerate rebuilds them from this list
        pugi::xml_node platforms_node = node.append_child("platforms");
        for (const TerrainPlatform& platform : m_platforms)
        {
            pugi::xml_node pad = platforms_node.append_child("platform");
            pad.append_attribute("entity_id") = platform.entity_id;
            pad.append_attribute("min_x")     = platform.min_x;
            pad.append_attribute("min_z")     = platform.min_z;
            pad.append_attribute("max_x")     = platform.max_x;
            pad.append_attribute("max_z")     = platform.max_z;
            pad.append_attribute("center_x")  = platform.center_x;
            pad.append_attribute("center_z")  = platform.center_z;
            pad.append_attribute("half_x")    = platform.half_x;
            pad.append_attribute("half_z")    = platform.half_z;
            pad.append_attribute("yaw")       = platform.yaw;
            pad.append_attribute("height")    = platform.height;
            pad.append_attribute("margin")    = platform.base_margin >= 0.0f ? platform.base_margin : platform.margin;
            if (platform.anchored)
            {
                pad.append_attribute("anchor_x")  = platform.anchor_position.x;
                pad.append_attribute("anchor_y")  = platform.anchor_position.y;
                pad.append_attribute("anchor_z")  = platform.anchor_position.z;
                pad.append_attribute("anchor_qx") = platform.anchor_rotation.x;
                pad.append_attribute("anchor_qy") = platform.anchor_rotation.y;
                pad.append_attribute("anchor_qz") = platform.anchor_rotation.z;
                pad.append_attribute("anchor_qw") = platform.anchor_rotation.w;
            }
        }

        // flat terrain dims, used when there is no height map seed
        if (!m_height_map_seed && m_width > 1 && m_height > 1)
        {
            node.append_attribute("flat_width")  = m_width;
            node.append_attribute("flat_height") = m_height;
            if (m_flat_y)
            {
                node.append_attribute("flat_y") = *m_flat_y;
            }
        }
    }

    void Terrain::Load(pugi::xml_node& node)
    {
        LoadState(node, true);
    }

    void Terrain::LoadEditorState(pugi::xml_node& node, const TerrainSculptLayer* sculpt)
    {
        if (sculpt) { m_sculpt = *sculpt; m_sculpt_snapshot.reset(); }
        LoadState(node, false);
    }

    void Terrain::LoadState(pugi::xml_node& node, bool load_sculpt)
    {
        m_height_map_seed = nullptr;
        // height map seed texture
        string height_map_path = node.attribute("height_map_path").as_string("");
        if (!height_map_path.empty())
        {
            if (shared_ptr<RHI_Texture> texture = ResourceCache::Load<RHI_Texture>(height_map_path))
            {
                m_height_map_seed = texture.get();
            }
        }

        // configurable parameters
        m_min_y         = node.attribute("min_y").as_float(0.0f);
        m_max_y         = node.attribute("max_y").as_float(755.0f);
        m_level_sea     = node.attribute("level_sea").as_float(0.0f);
        m_level_snow    = node.attribute("level_snow").as_float(400.0f);
        m_shore_width   = node.attribute("shore_width").as_float(2000.0f);
        m_smoothing     = node.attribute("smoothing").as_uint(0);
        m_density       = max(node.attribute("density").as_uint(1), 1u);
        m_scale         = max(node.attribute("scale").as_uint(25), 1u);
        m_tile_count    = max(node.attribute("tile_count").as_uint(16), 1u);
        m_create_border = node.attribute("create_border").as_bool(false);
        m_spawn_biome_props = node.attribute("spawn_biome_props").as_bool(true);
        m_layer_quality = clamp(node.attribute("layer_quality").as_uint(3), 1u, 4u);
        m_snow_amount   = node.attribute("snow_amount").as_float(1.0f);
        m_wetness       = node.attribute("wetness").as_float(0.0f);
        m_blend_height  = node.attribute("blend_height").as_float(0.35f);

        // hand sculpting, applied on top of whatever generate produces
        if (load_sculpt) { m_sculpt.Clear(); m_sculpt_snapshot.reset(); }
        if (load_sculpt && m_sculpt.LoadFromFile(get_terrain_sculpt_path()))
        {
            SP_LOG_INFO("loaded sculpt layer: %zu tiles", m_sculpt.GetTileCount());
        }

        // surface layer rules, a world saved before they travelled with it keeps the defaults
        m_layer_rules = TerrainLayerDefaults::Get();
        m_paint_textures = {};
        m_paint_pixels = {};
        m_paint_encoded = {};
        if (pugi::xml_node layers_node = node.child("layers"))
        {
            uint32_t rule_index = 0;
            for (pugi::xml_node rule_node = layers_node.child("layer");
                 rule_node && rule_index < terrain_layer_max;
                 rule_node = rule_node.next_sibling("layer"), rule_index++)
            {
                LoadLayerRule(rule_node, m_layer_rules[rule_index]);
                if (auto paint = rule_node.attribute("paint_512_lz4"))
                {
                    m_paint_encoded[rule_index] = paint.as_string();
                    m_paint_pixels[rule_index] = decode_paint(m_paint_encoded[rule_index]);
                    if (m_paint_pixels[rule_index].empty())
                        SP_LOG_WARNING("Invalid paint mask on terrain layer %u", rule_index);
                }
            }
        }

        // scatter layers, a world saved before they existed carries the old per prop multipliers
        // instead, fold those into the matching default layer so it still looks the way it did
        m_scatter_layers = TerrainScatterDefaults::Get();
        if (pugi::xml_node scatter_node = node.child("scatter"))
        {
            uint32_t index = 0;
            for (pugi::xml_node layer_node = scatter_node.child("layer");
                 layer_node && index < terrain_scatter_max;
                 layer_node = layer_node.next_sibling("layer"), index++)
            {
                TerrainScatterLayer& layer = m_scatter_layers[index];

                // a slot that was empty when the world was saved carries no authoring, so the engine
                // default wins, that is how a new default layer reaches a world saved before it existed
                const bool saved_empty = string(layer_node.attribute("mesh_path").as_string("")).empty() &&
                                         !layer_node.attribute("enabled").as_bool(false);
                if (saved_empty)
                {
                    continue;
                }

                LoadScatterLayer(layer_node, layer, index);
            }
        }
        else
        {
            const float legacy_tree   = node.attribute("prop_density_tree").as_float(1.0f);
            const float legacy_rock   = node.attribute("prop_density_rock").as_float(1.0f);
            const float legacy_flower = node.attribute("prop_density_flower").as_float(1.0f);
            const float legacy_grass  = node.attribute("prop_density_grass").as_float(1.0f);

            for (TerrainScatterLayer& layer : m_scatter_layers)
            {
                if (layer.name == "trees")
                {
                    layer.density *= legacy_tree;
                }
                else if (layer.name == "boulders" || layer.name == "rock_debris")
                {
                    layer.density *= legacy_rock;
                }
                else if (layer.name == "flowers")
                {
                    layer.density *= legacy_flower;
                }
                else if (layer.name == "grass")
                {
                    layer.density *= legacy_grass;
                }
            }
        }

        // forest grass/rock/sand slope material
        ApplyDefaultMaterial();

        vector<TerrainPlatform> loaded_platforms;
        if (pugi::xml_node platforms_node = node.child("platforms"))
        {
            for (pugi::xml_node pad = platforms_node.child("platform"); pad; pad = pad.next_sibling("platform"))
            {
                TerrainPlatform platform;
                platform.entity_id = pad.attribute("entity_id").as_ullong(0);
                platform.min_x     = pad.attribute("min_x").as_float(0.0f);
                platform.min_z     = pad.attribute("min_z").as_float(0.0f);
                platform.max_x     = pad.attribute("max_x").as_float(0.0f);
                platform.max_z     = pad.attribute("max_z").as_float(0.0f);
                platform.center_x  = pad.attribute("center_x").as_float(0.0f);
                platform.center_z  = pad.attribute("center_z").as_float(0.0f);
                platform.half_x    = pad.attribute("half_x").as_float(0.0f);
                platform.half_z    = pad.attribute("half_z").as_float(0.0f);
                platform.yaw       = pad.attribute("yaw").as_float(0.0f);
                platform.height    = pad.attribute("height").as_float(0.0f);
                platform.margin    = min(pad.attribute("margin").as_float(0.0f), 6.0f);
                platform.base_margin = platform.margin;
                if (pad.attribute("anchor_qw"))
                {
                    platform.anchored        = true;
                    platform.anchor_position = Vector3(pad.attribute("anchor_x").as_float(), pad.attribute("anchor_y").as_float(), pad.attribute("anchor_z").as_float());
                    platform.anchor_rotation = Quaternion(pad.attribute("anchor_qx").as_float(), pad.attribute("anchor_qy").as_float(), pad.attribute("anchor_qz").as_float(), pad.attribute("anchor_qw").as_float(1.0f));
                    platform.seen_position   = platform.anchor_position;
                    platform.seen_rotation   = platform.anchor_rotation;
                }
                if (platform.half_x <= 0.05f || platform.half_z <= 0.05f)
                {
                    platform.center_x = (platform.min_x + platform.max_x) * 0.5f;
                    platform.center_z = (platform.min_z + platform.max_z) * 0.5f;
                    platform.half_x   = (platform.max_x - platform.min_x) * 0.5f;
                    platform.half_z   = (platform.max_z - platform.min_z) * 0.5f;
                    platform.yaw      = 0.0f;
                }
                else if (platform.max_x <= platform.min_x || platform.max_z <= platform.min_z)
                {
                    obb_write_aabb(
                        platform.center_x,
                        platform.center_z,
                        platform.half_x,
                        platform.half_z,
                        platform.yaw,
                        platform.min_x,
                        platform.min_z,
                        platform.max_x,
                        platform.max_z
                    );
                }

                if (platform.half_x > 0.05f && platform.half_z > 0.05f)
                {
                    loaded_platforms.push_back(platform);
                }
            }
        }

        {
            unique_lock lock(m_platform_mutex);
            m_platforms = move(loaded_platforms);
            m_platform_owner_revision = 0;
            m_platform_index_dirty = true;
        }

        // regenerate terrain if we have a height map
        if (m_height_map_seed)
        {
            Generate();
        }
        else
        {
            // flat terrain authored without a height map
            const uint32_t flat_width  = node.attribute("flat_width").as_uint(0);
            const uint32_t flat_height = node.attribute("flat_height").as_uint(0);
            if (flat_width > 1 && flat_height > 1)
            {
                // worlds saved before the ground had its own height sit at sea level
                const pugi::xml_attribute flat_y = node.attribute("flat_y");
                CreateFlat(flat_width, flat_height, flat_y ? optional<float>(flat_y.as_float()) : nullopt);
            }
        }
    }

    uint64_t Terrain::ComputeCacheHash() const
    {
        // hash inputs to detect when cache is stale
        uint64_t hash = 14695981039346656037ull; // fnv-1a offset basis
        auto hash_combine = [&hash](uint64_t value) {
            hash ^= value;
            hash *= 1099511628211ull; // fnv-1a prime
        };

        // the exact bits, a cast to integer folds every value in a whole unit onto the same hash
        // and negative levels wrap, so a sea moved by half a metre would still hit the old cache
        auto hash_float = [&hash_combine](float value)
        {
            uint32_t bits = 0;
            memcpy(&bits, &value, sizeof(bits));
            hash_combine(bits);
        };
        auto hash_string = [&hash_combine](const string& text)
        {
            for (char c : text)
            {
                hash_combine(static_cast<uint64_t>(static_cast<uint8_t>(c)));
            }
            hash_combine(0xffu);
        };

        // bump when cache format or the generation algorithms change so old caches get invalidated
        const uint64_t cache_format_version = 16;
        hash_combine(cache_format_version);

        hash_float(m_min_y);
        hash_float(m_max_y);
        hash_float(m_level_snow);
        hash_float(m_shore_width);
        hash_combine(m_smoothing);
        hash_combine(m_density);
        hash_combine(m_scale);
        hash_combine(m_tile_count);
        hash_combine(m_create_border ? 1 : 0);

        // the sea the pipeline actually ran with, the water component wins over the terrain level,
        // and the entity height since the positions are local and the sea is world
        hash_float(GetSeaLevelLocal());

        if (m_height_map_seed)
        {
            hash_combine(m_height_map_seed->GetWidth());
            hash_combine(m_height_map_seed->GetHeight());
            hash_combine(m_height_map_seed->GetBitsPerChannel());
            hash_combine(m_height_map_seed->GetChannelCount());

            // the path is stable across runs, the write time catches a repainted map at the same path
            const string& file_path = m_height_map_seed->GetResourceFilePath();
            hash_string(file_path);
            if (FileSystem::Exists(file_path))
            {
                hash_string(FileSystem::GetLastWriteTime(file_path));
            }
        }

        return hash;
    }

    bool Terrain::IsScatterSoloed() const
    {
        for (const TerrainScatterLayer& layer : m_scatter_layers)
        {
            if (layer.solo)
            {
                return true;
            }
        }

        return false;
    }

    bool Terrain::IsScatterActive(const TerrainScatterLayer& layer) const
    {
        if (!layer.enabled || layer.mesh_path.empty())
        {
            return false;
        }

        // soloing one layer is the fastest way to see what a rule is actually doing
        return layer.solo || !IsScatterSoloed();
    }

    float Terrain::GetTriangleArea() const
    {
        const float spacing = static_cast<float>(m_scale) / static_cast<float>(max(m_density, 1u));
        return max(spacing * spacing * 0.5f, 1e-3f);
    }

    bool Terrain::IsHeightfieldUnsafe() const
    {
        return m_worker_busy.load(memory_order_acquire) > 0 && this_thread::get_id() != m_worker_thread;
    }

    float Terrain::GetEntityY() const
    {
        const Entity* entity = GetEntity();
        return entity ? entity->GetMatrix().GetTranslation().y : 0.0f;
    }

    float Terrain::ResolveSeaLevelWorld() const
    {
        // the water component is the sea the player sees, the terrain level is the fallback when
        // there is none, both sides of the pipeline have to agree on which one is in charge
        for (Entity* entity : World::GetEntities())
        {
            if (!entity)
            {
                continue;
            }

            if (Water* water = entity->GetComponent<Water>())
            {
                return water->GetSeaLevel();
            }
        }

        return m_level_sea;
    }

    float Terrain::GetSeaLevelLocal() const
    {
        // triangle heights are entity local, the levels are world
        return ResolveSeaLevelWorld() - GetEntityY();
    }

    float Terrain::GetSnowLevelLocal() const
    {
        return m_level_snow - GetEntityY();
    }

    Vector4 Terrain::GetMappingWorld() const
    {
        // the mapping is authored over the local positions, callers holding world xz shift it by
        // the entity translation, the same thing the renderer does for the height and grass paths
        Vector4 mapping = m_world_mapping;
        if (Entity* entity = GetEntity())
        {
            const Vector3 translation = entity->GetMatrix().GetTranslation();
            mapping.x += translation.x;
            mapping.y += translation.z;
        }

        return mapping;
    }

    // A scatter job samples a tile thousands of times. Resolve the water entity
    // and invert the terrain transform once for the entire job.
    Terrain::SurfaceSampling::SurfaceSampling(const Terrain& terrain)
        : mapping(terrain.GetMappingWorld()), grid(terrain.GetGridMapping()),
          inverse(terrain.GetEntity() ? terrain.GetEntity()->GetMatrix().Inverted() : Matrix()),
          sea(terrain.GetSeaLevelLocal())
    {
    }

    bool Terrain::SampleSurface(float world_x, float world_z, TerrainSurfaceSample& sample_out) const
    {
        if (IsHeightfieldUnsafe() || m_positions.empty() || !GetEntity())
        {
            return false;
        }

        return SampleSurfaceUnguarded(world_x, world_z, sample_out, SurfaceSampling(*this), true);
    }

    bool Terrain::SampleSurfaceUnguarded(float world_x, float world_z, TerrainSurfaceSample& sample_out, const SurfaceSampling& sampling, bool habitat) const
    {
        if (m_positions.empty() || !GetEntity() || m_map_a_pixels.empty() || m_map_b_pixels.empty() || m_map_width == 0 || m_map_height == 0)
        {
            return false;
        }

        const Vector4& mapping = sampling.mapping;
        float u = (world_x - mapping.x) * mapping.z;
        float v = (world_z - mapping.y) * mapping.w;
        if (!std::isfinite(u) || !std::isfinite(v) || u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)
            return false;
        u = clamp(u, 0.0f, 1.0f);
        v = clamp(v, 0.0f, 1.0f);

        // nearest is enough, every channel here is a macro signal over tens of meters
        const uint32_t x    = min(static_cast<uint32_t>(u * static_cast<float>(m_map_width - 1) + 0.5f), m_map_width - 1u);
        const uint32_t z    = min(static_cast<uint32_t>(v * static_cast<float>(m_map_height - 1) + 0.5f), m_map_height - 1u);
        const size_t offset = (static_cast<size_t>(z) * m_map_width + x) * 4;
        const float inv     = 1.0f / 255.0f;

        sample_out.curvature  = m_map_a_pixels[offset + 0] * inv;
        sample_out.flow       = m_map_a_pixels[offset + 1] * inv;
        sample_out.occlusion  = m_map_a_pixels[offset + 2] * inv;
        sample_out.deposition = m_map_a_pixels[offset + 3] * inv;
        sample_out.wear       = m_map_b_pixels[offset + 0] * inv;
        sample_out.insolation = m_map_b_pixels[offset + 1] * inv;
        sample_out.talus      = m_map_b_pixels[offset + 3] * inv;

        if (habitat)
        {
            const Vector3 local = sampling.inverse * Vector3(world_x, 0.0f, world_z);
            const float height = TerrainSystem::SampleHeight(m_positions, m_dense_width, m_dense_height, local.x, local.z, sampling.grid);
            const Vector3 normal = TerrainSystem::SampleNormal(m_positions, m_dense_width, m_dense_height, local.x, local.z, sampling.grid);
            const float slope = acosf(clamp(normal.y, -1.0f, 1.0f)) * math::rad_to_deg;
            sample_out.woodland = terrain_habitat_shared::habitat_woodland(world_x, world_z,
                height - sampling.sea, slope, sample_out.insolation, sample_out.deposition);
            sample_out.grove = terrain_habitat_shared::habitat_grove(world_x, world_z,
                height - sampling.sea, slope, sample_out.woodland);
            sample_out.scrub = (0.25f + 0.75f * (1.0f - sample_out.woodland))
                * (1.0f - sample_out.grove * 0.65f)
                * terrain_habitat::smooth((terrain_habitat::noise(world_x / 70.0f, world_z / 70.0f, 521u) - 0.25f) / 0.4f);
        }

        if (m_prop_mask_pixels.size() > offset + 3)
        {
            sample_out.mask_grass = m_prop_mask_pixels[offset + 0] * inv;
            sample_out.mask_trees = m_prop_mask_pixels[offset + 1] * inv;
            sample_out.mask_rocks = m_prop_mask_pixels[offset + 2] * inv;
        }

        const size_t cell = static_cast<size_t>(z) * m_map_width + x;
        if (cell < m_layer_dominant.size())
        {
            sample_out.dominant_layer = min(
                static_cast<uint32_t>(m_layer_dominant[cell]),
                terrain_layer_max - 1u
            );
        }

        return true;
    }

    template<typename Hasher> void Terrain::AddScatterInputs(Hasher& hash, uint32_t tile_index, const TerrainScatterLayer& layer, const BoundingBox* bounds) const
    {
        hash.Add(uint32_t(3)); // placement and habitat algorithms
        hash.Add(tile_index); hash.Add(m_tile_count); hash.Add(m_dense_width); hash.Add(m_dense_height);
        hash.Add(m_density); hash.Add(m_scale); hash.Add(GetSeaLevelLocal());
        hash.Add(GetEntity()->GetMatrix()); hash.Add(m_world_mapping);
        hash.Add(m_map_width); hash.Add(m_map_height);
        if (bounds) { hash.Add(bounds->GetMin()); hash.Add(bounds->GetMax()); }
        hash.Add(layer.name);
        hash.Add(layer.mesh_path);
        hash.Add(layer.mesh_variants);
        hash.Add(layer.habitat);
        hash.Add(layer.material_folder);
        hash.Add(layer.enabled);
        hash.Add(layer.kind);
        hash.Add(layer.mountain_rocks);
        hash.Add(layer.formation_spacing);
        hash.Add(layer.formation_length);
        hash.Add(layer.formation_width);
        hash.Add(layer.formation_height);
        hash.Add(layer.formation_jitter);
        hash.Add(layer.embed_fraction);
        hash.Add(layer.coating);
        hash.Add(layer.coating_scale);
        hash.Add(layer.density);
        hash.Add(layer.max_per_tile);
        hash.Add(layer.seed);
        hash.Add(layer.slope_min);
        hash.Add(layer.slope_max);
        hash.Add(layer.slope_bias);
        hash.Add(layer.height_min);
        hash.Add(layer.height_max);
        hash.Add(layer.height_fade);
        hash.Add(layer.curvature_influence);
        hash.Add(layer.flow_influence);
        hash.Add(layer.occlusion_influence);
        hash.Add(layer.insolation_influence);
        hash.Add(layer.wear_influence);
        hash.Add(layer.deposition_influence);
        hash.Add(layer.talus_influence);
        hash.Add(layer.ground_mask);
        hash.Add(layer.mask_channel);
        hash.Add(layer.mask_min);
        hash.Add(layer.clump_radius);
        hash.Add(layer.clump_count);
        hash.Add(layer.clump_raggedness);
        hash.Add(layer.clump_coverage);
        hash.Add(layer.clump_invert);
        hash.Add(layer.mesh_scale);
        hash.Add(layer.size_min);
        hash.Add(layer.size_max);
        hash.Add(layer.size_from_slope);
        hash.Add(layer.size_from_altitude);
        hash.Add(layer.altitude_span);
        hash.Add(layer.giant_chance);
        hash.Add(layer.giant_size);
        hash.Add(layer.align_to_normal);
        hash.Add(layer.surface_offset);
        hash.Add(layer.sink);
        hash.Add(layer.blend_height);
        hash.Add(layer.blend_sharpness);
        hash.Add(layer.render_distance);
        hash.Add(layer.shadow_distance);
        hash.Add(layer.grass_ring_radius);
        hash.Add(layer.grass_cell_size);
        hash.Add(layer.flags);
        // Canopies reserve their footprint around buildings, including pads outside the tile.
        if (layer.flags & TerrainScatterFlags_Canopy)
        {
            hash.Add(uint32_t(1)); // canopy clearance algorithm
            for (const TerrainPlatform& pad : m_platforms)
            {
                hash.Add(pad.center_x); hash.Add(pad.center_z);
                hash.Add(pad.half_x); hash.Add(pad.half_z); hash.Add(pad.yaw);
            }
        }
        const uint32_t axis = max(m_tile_count, 1u);
        const TerrainGridMapping mapping = GetGridMapping();
        // Formations can sample support beyond their owner tile. Include their full reach.
        const float reach = layer.mountain_rocks ? 8.0f * (clamp(layer.formation_spacing, 8.0f, 1000.0f) +
            clamp(layer.formation_length, 1.0f, 1500.0f) + clamp(layer.formation_width, 1.0f, 1000.0f)) : 0.0f;
        const uint32_t halo_x = 2 + static_cast<uint32_t>(ceilf(reach / max(mapping.scale_x, 0.001f)));
        const uint32_t halo_z = 2 + static_cast<uint32_t>(ceilf(reach / max(mapping.scale_z, 0.001f)));
        uint32_t x0 = (tile_index % axis) * (m_dense_width - 1) / axis;
        uint32_t x1 = (tile_index % axis + 1) * (m_dense_width - 1) / axis;
        uint32_t z0 = (tile_index / axis) * (m_dense_height - 1) / axis;
        uint32_t z1 = (tile_index / axis + 1) * (m_dense_height - 1) / axis;
        x0 = x0 > halo_x ? x0 - halo_x : 0; x1 = min(x1 + halo_x, m_dense_width - 1);
        z0 = z0 > halo_z ? z0 - halo_z : 0; z1 = min(z1 + halo_z, m_dense_height - 1);
        for (uint32_t z = z0; z <= z1; ++z)
            hash.Bytes(m_positions.data() + size_t(z) * m_dense_width + x0, size_t(x1 - x0 + 1) * sizeof(Vector3));
        if (m_map_width && m_map_height)
        {
            const uint32_t mx0 = static_cast<uint32_t>(uint64_t(x0) * (m_map_width - 1) / (m_dense_width - 1));
            const uint32_t mx1 = min(m_map_width - 1, 1 + static_cast<uint32_t>(uint64_t(x1) * (m_map_width - 1) / (m_dense_width - 1)));
            const uint32_t mz0 = static_cast<uint32_t>(uint64_t(z0) * (m_map_height - 1) / (m_dense_height - 1));
            const uint32_t mz1 = min(m_map_height - 1, 1 + static_cast<uint32_t>(uint64_t(z1) * (m_map_height - 1) / (m_dense_height - 1)));
            for (const auto* pixels : {&m_map_a_pixels, &m_map_b_pixels, &m_prop_mask_pixels, &m_layer_dominant})
            {
                hash.Add(uint64_t(pixels->size()));
                const size_t channels = pixels == &m_layer_dominant ? 1 : 4;
                if (pixels->size() < size_t(m_map_width) * m_map_height * channels) continue;
                for (uint32_t z = mz0; z <= mz1; ++z)
                    hash.Bytes(pixels->data() + (size_t(z) * m_map_width + mx0) * channels, size_t(mx1 - mx0 + 1) * channels);
            }
        }
    }

    uint64_t Terrain::GetScatterCacheKey(uint32_t tile_index, const TerrainScatterLayer& layer, const BoundingBox* bounds) const
    {
        generated_cache::Hash hash;
        AddScatterInputs(hash, tile_index, layer, bounds);
        return hash.value;
    }

    uint64_t Terrain::GetScatterPlacedKey(uint32_t tile_index, const TerrainScatterLayer& layer, const BoundingBox* bounds, uint64_t ground) const
    {
        generated_cache::BulkHash hash;
        hash.Add(uint32_t(2)); // rules of PlatformGrid::KeepInstance and the layout of the saved lists
        hash.Add(ground);
        AddScatterInputs(hash, tile_index, layer, bounds);
        return hash.Value();
    }

    uint64_t Terrain::GetScatterGroundKey(uint32_t tile_index, Entity* tile) const
    {
        generated_cache::BulkHash hash;
        hash.Add(tile->GetMatrix());
        hash.Add(tile->GetPositionLocal());
        hash.Add(m_river_network ? m_river_network->GetHash() : uint64_t(0));

        // a prop may hang over the border of its tile, and it looks at the ground around it
        constexpr float margin = 64.0f;
        const TerrainGridMapping mapping = GetGridMapping();
        const uint32_t axis = max(m_tile_count, 1u);
        const uint32_t x0 = (tile_index % axis) * (m_dense_width - 1) / axis, x1 = (tile_index % axis + 1) * (m_dense_width - 1) / axis;
        const uint32_t z0 = (tile_index / axis) * (m_dense_height - 1) / axis, z1 = (tile_index / axis + 1) * (m_dense_height - 1) / axis;
        const uint32_t halo_x = 2 + static_cast<uint32_t>(ceilf(margin / max(mapping.scale_x, 0.001f)));
        const uint32_t halo_z = 2 + static_cast<uint32_t>(ceilf(margin / max(mapping.scale_z, 0.001f)));
        const uint32_t gx0 = x0 > halo_x ? x0 - halo_x : 0, gx1 = min(x1 + halo_x, m_dense_width - 1);
        const uint32_t gz0 = z0 > halo_z ? z0 - halo_z : 0, gz1 = min(z1 + halo_z, m_dense_height - 1);
        const bool seeded = m_positions_seed.size() == m_positions.size(); // the ground before the roads, rivers are measured on it
        hash.Add(seeded);
        for (uint32_t z = gz0; z <= gz1; ++z)
        {
            const size_t first = size_t(z) * m_dense_width + gx0;
            hash.Bytes(m_positions.data() + first, size_t(gx1 - gx0 + 1) * sizeof(Vector3));
            if (seeded) hash.Bytes(m_positions_seed.data() + first, size_t(gx1 - gx0 + 1) * sizeof(Vector3));
        }
        {
            shared_lock lock(m_detail_mutex);
            for (uint32_t z = gz0; !m_detail_pages.empty() && z < gz1; ++z)
            {
                for (uint32_t x = gx0; x < gx1; ++x)
                {
                    const uint32_t cell = z * (m_dense_width - 1) + x;
                    if (const auto page = m_detail_pages.find(cell); page != m_detail_pages.end())
                    {
                        hash.Add(cell);
                        hash.Bytes(page->second.data(), page->second.size() * sizeof(float));
                    }
                }
            }
        }

        const Matrix& world = m_entity_ptr->GetMatrix();
        const Vector3 a = world * m_positions[size_t(gz0) * m_dense_width + gx0];
        const Vector3 b = world * m_positions[size_t(gz1) * m_dense_width + gx1];
        const float min_x = min(a.x, b.x), max_x = max(a.x, b.x);
        const float min_z = min(a.z, b.z), max_z = max(a.z, b.z);
        for (const TerrainPlatform& pad : m_platforms)
        {
            const float reach = pad.half_x + pad.half_z + max(pad.margin, 0.0f) + max({mapping.scale_x, mapping.scale_z, 1.0f});
            if (pad.center_x + reach < min_x || pad.center_x - reach > max_x || pad.center_z + reach < min_z || pad.center_z - reach > max_z)
            {
                continue;
            }
            for (const float value : {pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, pad.height, pad.margin})
            {
                hash.Add(value);
            }
        }

        // the paved triangles of every cell in reach, where a cell keeps them in the big list is of no interest
        if (m_road_exclusions.size() > 2)
        {
            const Vector4& area = m_road_exclusions[0];
            const int width  = static_cast<int>(m_road_exclusions[1].x);
            const int height = static_cast<int>(m_road_exclusions[1].y);
            hash.Add(area);
            const int cx0 = clamp(static_cast<int>((min_x - area.x) * area.z * width), 0, width - 1),  cx1 = clamp(static_cast<int>((max_x - area.x) * area.z * width), 0, width - 1);
            const int cz0 = clamp(static_cast<int>((min_z - area.y) * area.w * height), 0, height - 1), cz1 = clamp(static_cast<int>((max_z - area.y) * area.w * height), 0, height - 1);
            for (int z = cz0; z <= cz1; ++z)
            {
                for (int x = cx0; x <= cx1; ++x)
                {
                    const Vector4& range = m_road_exclusions[2 + size_t(z) * width + x];
                    if (range.y > 0.0f)
                    {
                        hash.Add(static_cast<uint32_t>(z * width + x));
                        hash.Bytes(m_road_exclusions.data() + static_cast<uint32_t>(range.x), size_t(range.y) * 2 * sizeof(Vector4));
                    }
                }
            }
        }
        return hash.Value();
    }

    void Terrain::FindTransforms(
        const uint32_t tile_index,
        const TerrainScatterLayer& layer,
        vector<Matrix>& transforms_out,
        float* coverage_out,
        const BoundingBox* mesh_bounds
    )
    {
        placement::ScatterContext context;
        const SurfaceSampling sampling(*this);
        context.sea_local     = sampling.sea;
        context.triangle_area = GetTriangleArea();
        context.tile_offset   = (tile_index < m_tile_offsets.size()) ? m_tile_offsets[tile_index] : Vector3::Zero;
        context.mesh_bounds   = mesh_bounds;
        context.sample_ground = [this, &sampling](float x, float z, terrain_placement::Surface& out) -> bool
        {
            if (m_positions.empty())
                return false;
            const TerrainGridMapping& mapping = sampling.grid;
            if (x < m_positions.front().x || z < m_positions.front().z ||
                x > m_positions.back().x || z > m_positions.back().z)
                return false;
            out.height = TerrainSystem::SampleHeight(m_positions, m_dense_width, m_dense_height, x, z, mapping);
            out.normal = TerrainSystem::SampleNormal(m_positions, m_dense_width, m_dense_height, x, z, mapping);
            return true;
        };
        // triangle centroids plus the tile offset are terrain local, the sampler wants world xz
        Vector3 translation = Vector3::Zero;
        if (Entity* entity = GetEntity())
        {
            translation = entity->GetMatrix().GetTranslation();
        }
        // the load worker blocks on this pool while it places, so the guard would reject every sample
        // and bake an empty scatter into the cache, like sample_ground above it reads unguarded
        context.sample_surface = [this, translation, &sampling](float x, float z, TerrainSurfaceSample& out, bool habitat) -> bool
        {
            return SampleSurfaceUnguarded(x + translation.x, z + translation.z, out, sampling, habitat);
        };

        placement::find_transforms(layer, context, tile_index, transforms_out, m_triangle_data, coverage_out);

        // A valid trunk position can still put a wide crown through a building. Keep the whole
        // canopy clear of authored pads, without enlarging or deforming the terrain platforms.
        if ((layer.flags & TerrainScatterFlags_Canopy) && mesh_bounds && !transforms_out.empty())
        {
            const Vector3 lo = mesh_bounds->GetMin();
            const Vector3 hi = mesh_bounds->GetMax();
            const float rx = max(abs(lo.x), abs(hi.x));
            const float rz = max(abs(lo.z), abs(hi.z));
            const float radius = sqrtf(rx * rx + rz * rz);
            const Matrix tile_world = Matrix::CreateTranslation(context.tile_offset) * GetEntity()->GetMatrix();
            float min_x = numeric_limits<float>::max(), min_z = min_x;
            float max_x = -min_x, max_z = -min_x;
            for (const Matrix& local : transforms_out)
            {
                const Matrix world = local * tile_world;
                const Vector3 p = world.GetTranslation();
                const Vector3 scale = world.GetScale();
                const float reach = radius * max(scale.x, max(scale.y, scale.z));
                min_x = min(min_x, p.x - reach); max_x = max(max_x, p.x + reach);
                min_z = min(min_z, p.z - reach); max_z = max(max_z, p.z + reach);
            }
            struct Footprint { float x, z, hx, hz, c, s; };
            vector<Footprint> nearby;
            for (const TerrainPlatform& pad : m_platforms)
            {
                if (pad.max_x < min_x || pad.min_x > max_x || pad.max_z < min_z || pad.min_z > max_z)
                    continue;
                nearby.push_back({pad.center_x, pad.center_z, pad.half_x, pad.half_z, cosf(pad.yaw), sinf(pad.yaw)});
            }
            if (!nearby.empty())
            {
                size_t kept = 0;
                for (const Matrix& local : transforms_out)
                {
                    const Matrix world = local * tile_world;
                    const Vector3 p = world.GetTranslation();
                    const Vector3 scale = world.GetScale();
                    const float reach = radius * max(scale.x, max(scale.y, scale.z));
                    bool blocked = false;
                    for (const Footprint& pad : nearby)
                    {
                        const float dx = p.x - pad.x, dz = p.z - pad.z;
                        const float ox = max(abs(dx * pad.c + dz * pad.s) - pad.hx, 0.0f);
                        const float oz = max(abs(-dx * pad.s + dz * pad.c) - pad.hz, 0.0f);
                        if (ox * ox + oz * oz <= reach * reach) { blocked = true; break; }
                    }
                    if (!blocked) transforms_out[kept++] = local;
                }
                transforms_out.resize(kept);
            }
        }
    }

    void Terrain::SaveToFile(const char* file_path)
    {
        ofstream file(file_path, ios::binary);
        if (!file.is_open())
        {
            SP_LOG_ERROR("failed to open file for writing: %s", file_path);
            return;
        }

        // edits still waiting on a flush have not reached the flat height mirror yet
        if (!m_height_dirty.IsEmpty() && m_height_data.size() == m_positions.size())
        {
            TerrainSystem::SyncHeightDataFromPositions(m_height_data, m_positions);
        }

        // This file stores the eroded heightfield. Prepared tiles and placement have
        // separate content-addressed caches so authored edits invalidate only their dependents.
        uint32_t width            = GetWidth();
        uint32_t height           = GetHeight();
        uint32_t height_data_size = static_cast<uint32_t>(m_height_data.size());
        uint32_t position_count   = static_cast<uint32_t>(m_positions.size());
        uint64_t cache_hash       = ComputeCacheHash();

        // header
        file.write(reinterpret_cast<const char*>(&cache_hash), sizeof(uint64_t));
        file.write(reinterpret_cast<const char*>(&width), sizeof(uint32_t));
        file.write(reinterpret_cast<const char*>(&height), sizeof(uint32_t));
        file.write(reinterpret_cast<const char*>(&height_data_size), sizeof(uint32_t));
        file.write(reinterpret_cast<const char*>(&position_count), sizeof(uint32_t));
        file.write(reinterpret_cast<const char*>(&m_dense_width), sizeof(uint32_t));
        file.write(reinterpret_cast<const char*>(&m_dense_height), sizeof(uint32_t));
        file.write(reinterpret_cast<const char*>(&m_area_km2), sizeof(float));

        // main data
        file.write(reinterpret_cast<const char*>(m_height_data.data()), height_data_size * sizeof(float));
        file.write(reinterpret_cast<const char*>(m_positions.data()), position_count * sizeof(Vector3));

        file.close();
        SP_LOG_INFO("saved terrain cache: hash=%llu", cache_hash);
    }

    void Terrain::LoadFromFile(const char* file_path)
    {
        ifstream file(file_path, ios::binary);
        if (!file.is_open())
        {
            return;
        }

        // verify cache hash matches current parameters
        uint64_t stored_hash = 0;
        file.read(reinterpret_cast<char*>(&stored_hash), sizeof(uint64_t));

        uint64_t current_hash = ComputeCacheHash();
        if (stored_hash != current_hash)
        {
            SP_LOG_INFO("terrain cache invalidated (hash mismatch: %llu vs %llu)", stored_hash, current_hash);
            file.close();
            return;
        }

        uint32_t height_data_size = 0;
        uint32_t position_count   = 0;
        uint32_t dense_width      = 0;
        uint32_t dense_height     = 0;
        float area_km2            = 0.0f;

        file.read(reinterpret_cast<char*>(&m_width), sizeof(uint32_t));
        file.read(reinterpret_cast<char*>(&m_height), sizeof(uint32_t));
        file.read(reinterpret_cast<char*>(&height_data_size), sizeof(uint32_t));
        file.read(reinterpret_cast<char*>(&position_count), sizeof(uint32_t));
        file.read(reinterpret_cast<char*>(&dense_width), sizeof(uint32_t));
        file.read(reinterpret_cast<char*>(&dense_height), sizeof(uint32_t));
        file.read(reinterpret_cast<char*>(&area_km2), sizeof(float));

        // a truncated or hand edited cache must not leave half loaded arrays behind, every count has
        // to agree with the grid the header describes before a single byte of payload is trusted
        auto reject = [&](const char* reason)
        {
            SP_LOG_ERROR("terrain cache rejected, %s, regenerating", reason);
            file.close();
            m_height_data.clear();
            m_positions.clear();
        };

        if (!file.good())
        {
            reject("header truncated");
            return;
        }

        const uint64_t grid_count = static_cast<uint64_t>(dense_width) * dense_height;
        if (dense_width < 2 || dense_height < 2 || grid_count > (1ull << 28))
        {
            reject("dense grid out of range");
            return;
        }

        if (position_count != grid_count || height_data_size != grid_count)
        {
            reject("array sizes do not match the grid");
            return;
        }

        m_dense_width  = dense_width;
        m_dense_height = dense_height;
        m_area_km2     = area_km2;

        m_height_data.resize(height_data_size);
        m_positions.resize(position_count);

        file.read(reinterpret_cast<char*>(m_height_data.data()), height_data_size * sizeof(float));
        file.read(reinterpret_cast<char*>(m_positions.data()), position_count * sizeof(Vector3));
        if (!file.good())
        {
            reject("payload truncated");
            return;
        }

        file.close();
        SP_LOG_INFO("loaded terrain from cache: hash=%llu", stored_hash);
    }

    void Terrain::Generate()
    {
        const Stopwatch generation_timer;
        bool expected = false;
        if (!m_is_generating.compare_exchange_strong(expected, true))
        {
            SP_LOG_WARNING("terrain generation already in progress");
            return;
        }

        if (!m_height_map_seed)
        {
            SP_LOG_WARNING("assign a height map before generating terrain");
            m_is_generating.store(false);
            return;
        }

        worker_scope worker(m_worker_busy, m_worker_thread);

        // min == max collapses every pixel to one height, looks like a flat plane
        if (abs(m_max_y - m_min_y) < epsilon)
        {
            SP_LOG_WARNING(
                "terrain min height (%.1f) equals max height, using the default height range of 0 to 755 meters",
                m_min_y
            );
            m_min_y = 0.0f;
            m_max_y = 755.0f;
        }

        // the heightfield is about to be rebuilt from scratch, the old road grading no longer applies
        ClearRoadCarve();

        m_progress = ProgressTracker::Begin(ProgressType::Terrain, GetEntity()->GetObjectName(), "Generating terrain");
        try
        {

            // try loading from cache in the world resource directory
            const string cache_file = get_terrain_cache_bin_path();
            bool loaded_from_cache  = false;

            LoadFromFile(cache_file.c_str());
            // Start speculative reads only once the required dense grid is resident.
            if (World::IsLoadingFromFile())
            {
                const bool gpu_scatter = !Engine::IsHeadless() && m_spawn_biome_props &&
                    any_of(m_scatter_layers.begin(), m_scatter_layers.end(), [this](const TerrainScatterLayer& layer)
                    {
                        return IsScatterActive(layer) && (layer.kind == TerrainScatterKind::Grass || layer.kind == TerrainScatterKind::Detail);
                    });
                m_preload = make_unique<Preload>(World::GetResourceDirectory(), ComputeCacheHash(), m_tile_count * m_tile_count);
            }

            if (!m_positions.empty())
            {
                loaded_from_cache = true;
                m_progress.SetStep("Loaded from cache");

                // A shoreline pass floods the entire island. Skip it only after
                // verifying this exact input was unchanged by the previous pass.
                auto surface_digest = [&]
                {
                    generated_cache::Hash digest;
                    digest.Add(m_dense_width); digest.Add(m_dense_height);
                    digest.Add(generated_cache::HashBytes(m_positions.data(), m_positions.size() * sizeof(Vector3)));
                    digest.Add(generated_cache::HashBytes(m_height_data.data(), m_height_data.size() * sizeof(float)));
                    return digest.value;
                };
                const uint64_t surface = m_preload ? surface_digest() : 0;
                if (!m_preload || !surface || surface != m_preload->previous.shoreline)
                {
                    if (ApplyShorelineLock())
                    {
                        m_progress.SetStep("Locking shoreline");
                        SaveToFile(cache_file.c_str());
                    }
                    else if (m_preload && surface == surface_digest())
                        m_preload->current.shoreline = surface;
                }
                else
                    m_preload->current.shoreline = surface;
            }

            if (!loaded_from_cache)
            {
                SP_LOG_INFO("generating terrain from scratch...");

                // 1. process height map
                m_progress.SetStep("Processing height map");
                TerrainSystem::GetValuesFromHeightMap(m_height_data, m_height_map_seed, m_min_y, m_max_y, m_smoothing, m_create_border);
                m_width  = m_height_map_seed->GetWidth();
                m_height = m_height_map_seed->GetHeight();
                TerrainSystem::DensifyHeightMap(m_height_data, m_width, m_height, m_density);
                m_dense_width  = m_density * (m_width - 1) + 1;
                m_dense_height = m_density * (m_height - 1) + 1;

                // 2. generate positions
                m_progress.SetStep("Generating positions");
                m_positions.resize(m_dense_width * m_dense_height);
                TerrainSystem::GeneratePositions(m_positions, m_height_data, m_dense_width, m_dense_height, m_density, m_scale);

                // positions are entity local, so every step below gets the sea in the same frame the
                // shoreline lock and the channel carve use, one sea for the whole pipeline
                const float sea_local = GetSeaLevelLocal();

                // 3. apply perlin noise
                m_progress.SetStep("Applying perlin noise");
                TerrainSystem::ApplyPerlinNoise(m_positions, m_dense_width, m_dense_height, sea_local);

                // 4. apply erosion, keeping what it moved so the texturing can key off it
                m_progress.SetStep("Applying erosion");
                TerrainSystem::ApplyErosion(m_positions, m_dense_width, m_dense_height, sea_local, 1.0f, &m_erosion_maps);

                // lift the real coastline above the waves and cut a beach
                m_progress.SetStep("Locking shoreline");
                ApplyShorelineLock();

                m_progress.SetStep("Carving channels");
                ApplyFlowChannelCarve();

                // 5. generate vertices and indices
                m_progress.SetStep("Generating mesh");
                m_vertices.resize(m_dense_width * m_dense_height);
                m_indices.resize((m_dense_width - 1) * (m_dense_height - 1) * 6);
                TerrainSystem::GenerateVerticesAndIndices(m_vertices, m_indices, m_positions, m_dense_width, m_dense_height);

                // Normals, tiles and placement are derived after sculpt/platform edits.
                // Building them here would immediately discard and repeat the same work.

                // surface area is expensive, computed once here so the cache carries it and a hit skips it
                m_area_km2 = TerrainSystem::ComputeSurfaceAreaKm2(m_vertices, m_indices);

                SaveToFile(cache_file.c_str());
            }

            // Erosion analysis affects placement and materials, even though the heights are already
            // baked. Preserve it too, so the first load and subsequent loads use identical inputs.
            generated_cache::Hash erosion_key;
            const uint64_t erosion_input = m_preload ? generated_cache::HashBytes(m_positions.data(), m_positions.size() * sizeof(Vector3)) : 0;
            if (erosion_input && erosion_input == m_preload->previous.erosion.input)
                erosion_key.value = m_preload->previous.erosion.key;
            else
            {
                erosion_key.Add(uint32_t(1)); erosion_key.Add(ComputeCacheHash()); erosion_key.Add(m_positions);
            }
            if (m_preload) m_preload->current.erosion = {erosion_input, erosion_key.value};
            const auto erosion_path = generated_cache::Path(World::GetResourceDirectory(), "erosion", erosion_key.value);
            if (loaded_from_cache)
            {
                m_erosion_maps = TerrainErosionMaps{};
                if (!generated_cache::Load(erosion_path, erosion_key.value, m_erosion_maps.wear, m_erosion_maps.deposition) ||
                    !m_erosion_maps.IsValid(m_positions.size())) m_erosion_maps = TerrainErosionMaps{};
            }
            else if (m_erosion_maps.IsValid(m_positions.size()))
            {
                generated_cache::Save(erosion_path, erosion_key.value, m_erosion_maps.wear, m_erosion_maps.deposition);
            }

            // Cut the exact water paths once on both cache hits and fresh builds.
            // Sculpting, roads, physics and tile caches then see the same bed.
            PrepareFlowRivers();

            // the cache above is pure procedural ground, hand sculpting goes on top of it and the seed
            // the pads paint from has to include it
            m_progress.SetStep("Applying sculpt layer");
            ApplySculptLayer();

            SnapshotSeed();
            SetLivePlatform(nullptr);
            m_live_pad_dirty  = false;
            m_live_pad_props_dirty = false;

            if (!ProgressTracker::IsLoading(ProgressType::World))
            {
                PruneOrphanPlatforms();
            }

            ApplyPlatformsToHeightfield();

            // Prepared tiles include the final sculpt/platform surface. A warm load never needs
            // the full-grid vertices, normals, placement triangles or individual LOD caches.
            m_triangle_data.clear();
            const float surface_ms = generation_timer.GetElapsedTimeMs();
            BakeTerrainMaps(true);
            // FinalizeSurfaceCommit bakes the texture after road grading. Tiny
            // grids skip BakeTerrainMaps, so they still need their mapping here.
            if (m_dense_width < 16 || m_dense_height < 16 || m_height_data.size() != m_positions.size())
                BakeHeightMapPixels();
            ReapplyPropMaskHoles();

            // the dense erosion grid is only needed for the analysis bake above, it is tens of
            // megabytes and nothing reads it afterwards
            m_erosion_maps = TerrainErosionMaps();

            // compute stats
            m_height_samples = m_dense_width * m_dense_height;
            m_vertex_count   = m_dense_width * m_dense_height;
            m_index_count    = (m_dense_width - 1) * (m_dense_height - 1) * 6;
            m_triangle_count = m_index_count / 3;

            m_progress.SetStep("Building mesh");

            m_mesh_pending.reset();
            const float maps_ms = generation_timer.GetElapsedTimeMs();
            const bool defer_mesh = World::IsLoadingFromFile();
            m_defer_surface_commit = defer_mesh;
            if (!defer_mesh)
            {
                BuildCpuMesh();
            }
            SP_LOG_INFO("Terrain load: surface %.2f ms, maps %.2f ms, mesh %.2f ms",
                surface_ms, maps_ms - surface_ms, generation_timer.GetElapsedTimeMs() - maps_ms);

            m_progress.SetStep("Waiting for scene preparation");
            m_gpu_commit_pending.store(true, memory_order_release);
        }
        catch (...)
        {
            FinishGenerate();
            throw;
        }
    }

    void Terrain::FinishGenerate()
    {
        if (!m_is_generating.load(memory_order_acquire) &&
            !m_gpu_commit_pending.load(memory_order_acquire) &&
            !m_surface_commit_pending.load(memory_order_acquire) &&
            !m_props_commit_pending.load(memory_order_acquire))
        {
            return;
        }

        m_gpu_commit_pending.store(false, memory_order_release);
        m_surface_commit_pending.store(false, memory_order_release);
        m_props_commit_pending.store(false, memory_order_release);
        m_defer_surface_commit = false;
        m_props_population_step = {};
        m_preload.reset();
        m_mesh_pending.reset();
        m_progress.Finish();
        m_is_generating.store(false, memory_order_release);
    }

    void Terrain::BuildCpuMesh()
    {
        const Stopwatch timer;
        const uint32_t axis = max(m_tile_count, 1u);
        const uint32_t count = axis * axis;
        vector<shared_ptr<Mesh>> tiles(count);
        vector<uint64_t> keys(count);
        m_tile_offsets.resize(count);
        atomic<uint32_t> hits = 0;
        const string resources = World::GetResourceDirectory();
        if (m_preload && m_preload->ready.valid()) m_preload->ready.get();
        const double wait_ms = timer.GetElapsedTimeMs();
        ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
        {
            for (uint32_t i = begin; i < end; ++i)
            {
                const uint32_t x0 = (i % axis) * (m_dense_width - 1) / axis;
                const uint32_t x1 = (i % axis + 1) * (m_dense_width - 1) / axis;
                const uint32_t z0 = (i / axis) * (m_dense_height - 1) / axis;
                const uint32_t z1 = (i / axis + 1) * (m_dense_height - 1) / axis;
                const Vector3& lo = m_positions[size_t(z0) * m_dense_width + x0];
                const Vector3& hi = m_positions[size_t(z1) * m_dense_width + x1];
                m_tile_offsets[i] = Vector3((lo.x + hi.x) * 0.5f, 0, (lo.z + hi.z) * 0.5f);
                generated_cache::Hash hash;
                hash.Add(uint32_t(2)); // native cluster pages with locked tile borders
                hash.Add(sizeof(RHI_Vertex_PosTexNorTan)); hash.Add(sizeof(Sb_MeshletBounds));
                hash.Add(GeometryPage::max_triangles);
                hash.Add(m_dense_width); hash.Add(m_dense_height); hash.Add(axis); hash.Add(i);
                // One cell of neighbours affects edge normals, even when its own tile is unchanged.
                const uint32_t left = x0 ? x0 - 1 : 0;
                const uint32_t right = min(x1 + 1, m_dense_width - 1);
                for (uint32_t z = z0 ? z0 - 1 : 0; z <= min(z1 + 1, m_dense_height - 1); ++z)
                    hash.Bytes(m_positions.data() + size_t(z) * m_dense_width + left,
                        size_t(right - left + 1) * sizeof(Vector3));
                keys[i] = hash.value;
                if (m_preload && i < m_preload->reads->tiles.size() && m_preload->reads->keys[i] == keys[i])
                    tiles[i] = move(m_preload->reads->tiles[i]);
                if (!tiles[i]) tiles[i] = load_terrain_tile(resources, keys[i]);
                if (tiles[i]) hits.fetch_add(1, memory_order_relaxed);
            }
        }, count);
        if (hits.load() != count)
        {
            RebuildMeshData(false);
            ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
            {
                for (uint32_t i = begin; i < end; ++i)
                {
                    if (tiles[i]) continue;
                    auto tile = make_shared<Mesh>();
                    tile->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
                    tile->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessPreserveTerrainEdges), true);
                    tile->ReserveSubMeshes(1);
                    if (!tile->AddVirtualGeometry(m_tile_vertices[i], m_tile_indices[i], 0))
                        tile->AddResidentGeometry(m_tile_vertices[i], m_tile_indices[i], 0);
                    const auto path = terrain_tile_path(resources, keys[i]);
                    if (!path.empty())
                    {
                        filesystem::create_directories(path.parent_path());
                        tile->SaveToFile(path.string());
                        generated_cache::Touch(path);
                    }
                    tiles[i] = move(tile);
                }
            }, count);
        }
        const double load_ms = timer.GetElapsedTimeMs();
        m_mesh_pending = make_shared<Mesh>();
        m_mesh_pending->SetObjectName("terrain_mesh");
        m_mesh_pending->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
        m_mesh_pending->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessPreserveTerrainEdges), true);
        m_mesh_pending->ReserveSubMeshes(count);
        // Stable append order keeps the prepared mesh identical across worker scheduling.
        m_mesh_pending->AppendPreparedBatch(tiles);
        if (m_preload)
        {
            m_preload->reads->tiles.clear();
            m_preload->keys = move(keys);
        }
        SP_LOG_INFO("Terrain tile bake: %u hits, %u misses (missing/stale/invalid), %.2f ms (wait %.2f, load %.2f, append %.2f)",
            hits.load(), count - hits.load(), timer.GetElapsedTimeMs(), wait_ms, load_ms - wait_ms, timer.GetElapsedTimeMs() - load_ms);
    }

    void Terrain::BuildTileMesh(Mesh& mesh, const bool stream_geometry)
    {
        const uint32_t tile_count = static_cast<uint32_t>(m_tile_vertices.size());
        if (tile_count == 0)
        {
            return;
        }

        // lod simplification and meshlet building dominate terrain generation, every tile is
        // independent so they run across the pool, the slot is reserved so tile i stays sub mesh i
        mesh.ReserveSubMeshes(tile_count);
        ThreadPool::ParallelLoop([this, &mesh, stream_geometry](const uint32_t start, const uint32_t end)
        {
            for (uint32_t tile_index = start; tile_index < end; tile_index++)
            {
                if (!stream_geometry || !mesh.AddVirtualGeometry(m_tile_vertices[tile_index], m_tile_indices[tile_index], tile_index))
                    mesh.AddResidentGeometry(m_tile_vertices[tile_index], m_tile_indices[tile_index], tile_index);
            }
        }, tile_count);
    }

    void Terrain::Tick()
    {
        SP_PROFILE_CPU();
        if (m_gpu_commit_pending.exchange(false, memory_order_acq_rel))
        {
            CommitGpu();
            return;
        }

        if (m_surface_commit_pending.load(memory_order_acquire))
        {
            if (Spline::HasPendingRoadWork())
            {
                return;
            }

            // Carve the dense grid first so the terrain mesh, heightmap, collision and
            // pad refines are built once against the final road-graded surface.
            if (m_road_carve_dirty)
            {
                RefreshSplineHeightCarves();
            }

            m_surface_commit_pending.store(false, memory_order_release);
            m_defer_surface_commit = false;
            FinalizeSurfaceCommit();
            if (m_props_commit_pending.load(memory_order_acquire))
            {
                // Flush pending terrain children before committing props.
                return;
            }
        }

        if (m_props_commit_pending.exchange(false, memory_order_acq_rel))
        {
            CommitProps();
        }

        const bool carves_can_run = !m_is_generating.load(memory_order_acquire) && (!ProgressTracker::IsLoading() || World::IsPreparing()) &&
            !Spline::HasPendingRoadWork();

        // grade the ground before the props are re-evaluated, they key off the new surface
        if (m_road_carve_dirty && carves_can_run)
        {
            RefreshSplineHeightCarves();
        }

        if (m_spline_carve_dirty && carves_can_run)
        {
            m_spline_carve_dirty = false;
            RefreshSplinePropCarves();
        }

        if (!Engine::IsFlagSet(EngineMode::Playing) && !m_is_generating.load(memory_order_acquire))
        {
            UpdateLivePads();
        }
        else if (Engine::IsFlagSet(EngineMode::Playing) && (m_live_pad_dirty || m_live_pad_active))
        {
            CommitLivePad(true);
            DestroyPadOverlays();
            SetLivePlatform(nullptr);
            m_live_track_entity = 0;
        }

        // the pads painted above queue their cells, the pages follow in the same frame
        UpdateDetailWindow();
        FlushDetail();
    }

    void Terrain::CommitGpu()
    {
        const Stopwatch commit_timer;

        auto queue_terrain_roads = [this]() -> uint32_t
        {
            uint32_t queued = 0;
            generated_cache::Hash road_surface_hash;
            road_surface_hash.Add(uint32_t(2));
            road_surface_hash.Add(m_dense_width);
            road_surface_hash.Add(m_dense_height);
            road_surface_hash.Add(m_density);
            road_surface_hash.Add(m_scale);
            road_surface_hash.Add(GetEntity()->GetMatrix());
            if (m_river_network)
            {
                road_surface_hash.Add(m_river_network->GetHash());
            }
            // Roads use the sculpted seed, independently of movable building pads.
            // The same base must identify their bakes or saving a house invalidates every road.
            const auto& road_base = m_positions_seed.size() == m_positions.size() ? m_positions_seed : m_positions;
            generated_cache::Hash road_input = road_surface_hash;
            if (m_preload)
                road_input.Add(generated_cache::HashBytes(road_base.data(), road_base.size() * sizeof(Vector3)));
            if (m_preload && road_input.value == m_preload->previous.roads.input && road_input.value)
                road_surface_hash.value = m_preload->previous.roads.key;
            else
                road_surface_hash.Bytes(road_base.data(), road_base.size() * sizeof(Vector3));
            if (m_preload) m_preload->current.roads = {road_input.value, road_surface_hash.value};
            for (Entity* entity : World::GetEntities())
            {
                if (!entity)
                {
                    continue;
                }

                if (Spline* spline = entity->GetComponent<Spline>())
                {
                    // A new heightfield also needs the fixed roads' cut and fill.
                    const bool conform = spline->GetConformToTerrain();
                    if (conform || spline->CarvesTerrain())
                    {
                        spline->QueueRoadRegeneration(conform ? road_surface_hash.value : 0);
                        ++queued;
                    }
                }
            }
            return queued;
        };

        if (m_defer_surface_commit)
        {
            m_progress.SetStep("Preparing terrain-conforming roads");
            const uint32_t queued_roads = queue_terrain_roads();
            if (queued_roads > 0)
            {
                SP_LOG_INFO("Terrain commit deferred for %u roads: queue roads %.2f ms", queued_roads, commit_timer.GetElapsedTimeMs());
                m_surface_commit_pending.store(true, memory_order_release);
                if (m_spawn_biome_props)
                {
                    m_props_commit_pending.store(true, memory_order_release);
                }
                return;
            }
            m_defer_surface_commit = false;
        }

        FinalizeSurfaceCommit();

        const float terrain_ms = commit_timer.GetElapsedTimeMs();
        m_progress.SetStep("Preparing terrain-conforming roads");
        queue_terrain_roads();
        SP_LOG_INFO("Terrain commit: terrain %.2f ms, queue roads %.2f ms", terrain_ms, commit_timer.GetElapsedTimeMs() - terrain_ms);

        if (m_spawn_biome_props)
        {
            m_progress.SetStep("Populating vegetation and props");
            m_props_commit_pending.store(true, memory_order_release);
            return;
        }

        m_progress.Finish();
        m_is_generating.store(false, memory_order_release);
    }

    void Terrain::FinalizeSurfaceCommit()
    {
        const Stopwatch commit_timer;
        m_progress.SetStep("Uploading gpu mesh");

        DetachTileMeshes();
        ClearTileEntities();
        CutRiverGround(0, 0, static_cast<int32_t>(m_dense_width) - 1, static_cast<int32_t>(m_dense_height) - 1);

        if (!m_prop_mask_bake_dirty.IsEmpty())
        {
            FlushPendingPropMask();
        }
        if (m_height_data.size() == m_positions.size() && !m_positions.empty())
        {
            BakeHeightMapPixels();
        }

        if (!m_mesh_pending && !m_positions.empty())
        {
            BuildCpuMesh();
        }

        if (m_mesh_pending)
        {
            ResourceCache::Remove(m_mesh);
            m_mesh = m_mesh_pending;
            m_mesh_pending.reset();
            m_mesh->CreateGpuBuffers();
        }

        if ((!m_mesh || m_mesh->GetVertexCount() == 0) && !m_tile_vertices.empty())
        {
            BuildCpuMesh();
            if (m_mesh_pending)
            {
                ResourceCache::Remove(m_mesh);
                m_mesh = m_mesh_pending;
                m_mesh_pending.reset();
                m_mesh->CreateGpuBuffers();
            }
        }

        const float mesh_ms = commit_timer.GetElapsedTimeMs();
        UploadHeightMapTextures();
        UploadTerrainMaps();

        // everything below is a from scratch upload, pending region repairs are moot
        m_height_dirty.Clear();
        m_physics_dirty.Clear();
        m_detail_collision_dirty.Clear();
        m_prop_mask_bake_dirty.Clear();
        m_props_dirty.Clear();

        CreateTileEntities();
        m_progress.SetStep("Preparing terrain collision");
        RefreshPhysics();
        const float collision_end_ms = commit_timer.GetElapsedTimeMs();
        RefreshLayers();
        PushToRenderer();
        const float layers_end_ms = commit_timer.GetElapsedTimeMs();
        SpawnFlowRivers();
        SpawnRiverBridges();
        DestroyPadOverlays();
        DestroyAllPadRefines();
        RebuildCommittedRefines();
        const float terrain_ms = commit_timer.GetElapsedTimeMs();
        SP_LOG_INFO("Terrain commit breakdown: mesh %.2f ms, textures/tiles/collision %.2f ms, layers %.2f ms, rivers/refines %.2f ms",
            mesh_ms, collision_end_ms - mesh_ms, layers_end_ms - collision_end_ms, terrain_ms - layers_end_ms);

        m_vertices.clear();
        m_indices.clear();
        m_tile_vertices.clear();
        m_tile_indices.clear();

        if (!m_spawn_biome_props && !m_props_commit_pending.load(memory_order_acquire))
        {
            FinishPreload();
            m_progress.Finish();
            m_is_generating.store(false, memory_order_release);
        }
    }

    void Terrain::CommitProps()
    {
        // Populate once against the completed road network, rather than invalidating props per road.
        if (Spline::HasPendingRoadWork())
        {
            m_props_commit_pending.store(true, memory_order_release);
            return;
        }
        if (!m_props_population_step)
        {
            // Plants stay off the paving, so it has to lie there before they are placed. Laid afterwards,
            // the whole exclusion mask was baked a second time with every load.
            if (World::IsPreparing())
            {
                street_fit::UpdatePaving();
                World::ProcessPendingAdditions();
            }
            // Placement must see the finished ground and road exclusions, including on the first load.
            if (m_road_carve_dirty) RefreshSplineHeightCarves();
            if (m_spline_carve_dirty)
            {
                m_spline_carve_dirty = false;
                RefreshSplinePropCarves();
            }
            m_props_population_step = WorldHelpers::BeginTerrainBiomeProps(this);
        }
        // Cache reads run on workers. Poll once per frame so input and the
        // loading view keep ticking between camera-first batches.
        if (!m_props_population_step())
        {
            m_props_commit_pending.store(true, memory_order_release);
            return;
        }
        m_props_population_step = {};
        WorldHelpers::PopulateRivers(this);
        FinishPreload();
        m_progress.Finish();
        m_is_generating.store(false, memory_order_release);
    }

    TerrainGridMapping Terrain::GetGridMapping() const
    {
        return TerrainSystem::ComputeGridMapping(m_dense_width, m_dense_height, m_density, m_scale);
    }

    bool Terrain::Raycast(const Ray& ray, Vector3& hit_out) const
    {
        if (!HasHeightfield())
        {
            return false;
        }

        Ray local_ray = ray;
        if (Entity* entity = GetEntity())
        {
            // the direction is a vector, running it through the full matrix would add the translation
            Matrix inv = entity->GetMatrix().Inverted();
            Vector3 origin_local = inv * ray.GetStart();
            Vector3 far_local    = (inv * (ray.GetStart() + ray.GetDirection())) - origin_local;
            local_ray.m_origin    = origin_local;
            local_ray.m_direction = far_local.Normalized();
        }

        Vector3 local_hit;
        if (!TerrainSystem::RaycastHeightfield(
            local_ray,
            m_positions,
            m_dense_width,
            m_dense_height,
            GetGridMapping(),
            local_hit
        ))
        {
            return false;
        }

        // near detail pages the coarse hit is only a guess, march the real surface around it
        bool has_pages = false;
        {
            shared_lock lock(m_detail_mutex);
            has_pages = !m_detail_pages.empty();
        }
        if (has_pages)
        {
            const float search = 64.0f;
            const float step   = 0.25f;
            const Vector3 origin    = local_ray.m_origin;
            const Vector3 direction = local_ray.m_direction;
            const float t_coarse    = (local_hit - origin).Length();
            const float t_begin     = max(t_coarse - search, 0.0f);
            const float t_end       = t_coarse + search;

            bool near_pages = false;
            for (float t = t_begin; t <= t_end && !near_pages; t += 4.0f)
            {
                const Vector3 p = origin + direction * t;
                float h = 0.0f;
                near_pages = SampleDetailLocal(p.x, p.z, h);
            }

            if (near_pages)
            {
                auto above = [&](float t)
                {
                    const Vector3 p = origin + direction * t;
                    return p.y >= SampleSurfaceLocal(p.x, p.z);
                };

                float previous = t_begin;
                bool was_above = above(previous);
                for (float t = t_begin + step; t <= t_end; t += step)
                {
                    const bool is_above = above(t);
                    if (was_above && !is_above)
                    {
                        float lo = previous;
                        float hi = t;
                        for (uint32_t i = 0; i < 16; i++)
                        {
                            const float mid = (lo + hi) * 0.5f;
                            (above(mid) ? lo : hi) = mid;
                        }

                        local_hit = origin + direction * hi;
                        local_hit.y = SampleSurfaceLocal(local_hit.x, local_hit.z);
                        break;
                    }

                    was_above = is_above;
                    previous  = t;
                }
            }
        }

        if (Entity* entity = GetEntity())
        {
            hit_out = entity->GetMatrix() * local_hit;
        }
        else
        {
            hit_out = local_hit;
        }

        return true;
    }

    namespace
    {
        constexpr size_t platform_index_threshold = 32;

        float platform_reach(const TerrainPlatform& pad)
        {
            return (fabsf(pad.half_x) + fabsf(pad.half_z)) * 1.000001f + 0.01f;
        }

        int32_t platform_cell(double position)
        {
            // Clamp extreme coordinates before narrowing, leaving room for inclusive iteration.
            return static_cast<int32_t>(clamp(floor(position / 64.0), -1.0e9, 1.0e9));
        }

        uint64_t platform_key(int32_t x, int32_t z)
        {
            return (static_cast<uint64_t>(static_cast<uint32_t>(z)) << 32) | static_cast<uint32_t>(x);
        }
    }

    shared_lock<shared_mutex> Terrain::LockPlatformIndex() const
    {
        for (;;)
        {
            shared_lock read(m_platform_mutex);
            if (!m_platform_index_dirty) return read;
            read.unlock();

            unique_lock write(m_platform_mutex);
            if (!m_platform_index_dirty) continue;
            m_platform_cells.clear();
            m_large_platforms.clear();
            if (m_platforms.size() >= platform_index_threshold)
            {
                for (uint32_t i = 0; i < m_platforms.size(); ++i)
                {
                    const TerrainPlatform& pad = m_platforms[i];
                    // Round outwards to include points accepted by the float subtraction in try_pad.
                    const double reach = platform_reach(pad) * 1.000001;
                    if (!std::isfinite(pad.center_x) || !std::isfinite(pad.center_z) || !(reach <= 256.0))
                    {
                        m_large_platforms.push_back(i);
                        continue;
                    }
                    const int32_t x0 = platform_cell(pad.center_x - reach);
                    const int32_t x1 = platform_cell(pad.center_x + reach);
                    const int32_t z0 = platform_cell(pad.center_z - reach);
                    const int32_t z1 = platform_cell(pad.center_z + reach);
                    for (int32_t z = z0; z <= z1; ++z)
                        for (int32_t x = x0; x <= x1; ++x)
                            m_platform_cells[platform_key(x, z)].push_back(i);
                }
            }
            m_platform_index_dirty = false;
        }
    }

    void Terrain::SetLivePlatform(const TerrainPlatform* pad)
    {
        unique_lock lock(m_platform_mutex);
        m_live_pad_active = pad != nullptr;
        if (pad) m_live_pad = *pad;
    }

    bool Terrain::SampleHeight(float world_x, float world_z, float& height_out, bool include_detail) const
    {
        if (!HasHeightfield())
        {
            return false;
        }

        return SampleHeightAt(world_x, world_z, height_out, include_detail, false);
    }

    // Share both read locks across the row and use the same pad priority as a point probe.
    bool Terrain::SampleHeightRow(float first_x, float world_z, float spacing, span<float> heights) const
    {
        if (!HasHeightfield() || heights.empty()) return false;
        auto platforms = LockPlatformIndex();
        shared_lock lock(m_detail_mutex);
        for (size_t i = 0; i < heights.size(); ++i)
            SampleHeightAt(first_x + static_cast<float>(i) * spacing, world_z, heights[i], true, true);
        return true;
    }

    bool Terrain::SampleHeightAt(float world_x, float world_z, float& height_out, bool include_detail, bool row_locked) const
    {
        auto try_pad = [&](const TerrainPlatform& pad) -> bool
        {
            // Any rotated rectangle fits inside this conservative square.
            // Most ground probes are nowhere near a building; reject those
            // before evaluating trigonometry for every platform in the world.
            const float reach = platform_reach(pad);
            if (fabsf(world_x - pad.center_x) > reach || fabsf(world_z - pad.center_z) > reach) return false;
            if (obb_outside_distance(
                world_x,
                world_z,
                pad.center_x,
                pad.center_z,
                pad.half_x,
                pad.half_z,
                pad.yaw) <= 0.0f)
            {
                height_out = pad.height;
                return true;
            }

            return false;
        };

        {
            shared_lock<shared_mutex> lock;
            if (!row_locked) lock = LockPlatformIndex();
            if (m_live_pad_active && try_pad(m_live_pad)) return true;

            if (m_platforms.size() < platform_index_threshold || !std::isfinite(world_x) || !std::isfinite(world_z))
            {
                for (const TerrainPlatform& pad : m_platforms)
                    if (try_pad(pad)) return true;
            }
            else
            {
                // The first bucket hit wins unless an earlier oversized pad covers the same point.
                uint32_t hit = UINT32_MAX;
                const auto cell = m_platform_cells.find(platform_key(platform_cell(world_x), platform_cell(world_z)));
                if (cell != m_platform_cells.end())
                {
                    for (uint32_t i : cell->second)
                    {
                        if (try_pad(m_platforms[i]))
                        {
                            hit = i;
                            break;
                        }
                    }
                }
                for (uint32_t i : m_large_platforms)
                {
                    if (i >= hit) break;
                    if (try_pad(m_platforms[i])) return true;
                }
                if (hit != UINT32_MAX) return true;
            }
        }

        float local_x = world_x;
        float local_z = world_z;
        if (Entity* entity = GetEntity())
        {
            // Cache only the inverse transform, never sampled terrain data.
            // Matrix comparison keeps this valid across terrain edits/reloads,
            // and each worker owns its cache.
            static thread_local Matrix previous = Matrix::Identity;
            static thread_local Matrix inverse = Matrix::Identity;
            const Matrix& matrix = entity->GetMatrix();
            if (matrix != previous)
            {
                previous = matrix;
                inverse = matrix.Inverted();
            }
            Vector3 local = inverse * Vector3(world_x, 0.0f, world_z);
            local_x = local.x;
            local_z = local.z;
        }

        float local_height = 0.0f;
        if (!include_detail || !(row_locked ? SampleDetailLocalLocked(local_x, local_z, local_height) : SampleDetailLocal(local_x, local_z, local_height)))
        {
            local_height = TerrainSystem::SampleHeight(
                m_positions,
                m_dense_width,
                m_dense_height,
                local_x,
                local_z,
                GetGridMapping()
            );
        }

        if (Entity* entity = GetEntity())
        {
            height_out = (entity->GetMatrix() * Vector3(local_x, local_height, local_z)).y;
        }
        else
        {
            height_out = local_height;
        }

        return true;
    }

    bool Terrain::SampleNormal(float world_x, float world_z, Vector3& normal_out) const
    {
        if (!HasHeightfield())
        {
            return false;
        }

        float local_x = world_x;
        float local_z = world_z;
        Quaternion terrain_rotation = Quaternion::Identity;
        if (Entity* entity = GetEntity())
        {
            Vector3 local = entity->GetMatrix().Inverted() * Vector3(world_x, 0.0f, world_z);
            local_x = local.x;
            local_z = local.z;
            terrain_rotation = entity->GetRotation();
        }

        Vector3 local_normal = Vector3::Up;
        float detail_height  = 0.0f;
        if (SampleDetailLocal(local_x, local_z, detail_height))
        {
            // the pages are about a metre apart, a coarse cell wide gradient would smear a pad edge away
            const TerrainGridMapping mapping = GetGridMapping();
            const float step_x = mapping.scale_x / static_cast<float>(GetDetailSubdivisions());
            const float step_z = mapping.scale_z / static_cast<float>(GetDetailSubdivisions());
            const float dh_dx  = (SampleSurfaceLocal(local_x + step_x, local_z) - SampleSurfaceLocal(local_x - step_x, local_z)) / (2.0f * step_x);
            const float dh_dz  = (SampleSurfaceLocal(local_x, local_z + step_z) - SampleSurfaceLocal(local_x, local_z - step_z)) / (2.0f * step_z);
            local_normal = Vector3(-dh_dx, 1.0f, -dh_dz).Normalized();
        }
        else
        {
            local_normal = TerrainSystem::SampleNormal(
                m_positions,
                m_dense_width,
                m_dense_height,
                local_x,
                local_z,
                GetGridMapping()
            );
        }

        normal_out = (terrain_rotation * local_normal).Normalized();
        if (normal_out.LengthSquared() < math::epsilon)
        {
            normal_out = Vector3::Up;
        }

        return true;
    }

    Terrain* Terrain::FindActive()
    {
        for (Entity* entity : World::GetTerrainCandidates())
        {
            if (!entity)
            {
                continue;
            }

            if (Terrain* terrain = entity->GetComponent<Terrain>())
            {
                // not the guarded check, the renderer keeps pointing at the terrain while it regenerates
                if (!terrain->m_positions.empty() && terrain->m_dense_width > 1 && terrain->m_dense_height > 1)
                {
                    return terrain;
                }
            }
        }

        return nullptr;
    }

    void Terrain::BindLayerPaint(uint32_t layer)
    {
        if (!m_layer_materials[layer]) return;
        auto& texture = m_paint_textures[layer];
        if (!texture && !m_paint_pixels[layer].empty())
        {
            texture = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, paint_resolution, paint_resolution, 1, 1,
                RHI_Format::R8_Unorm, RHI_Texture_Srv, "terrain_layer_paint", to_single_mip_slice(m_paint_pixels[layer]));
            texture->PrepareForGpu();
        }
        m_layer_materials[layer]->SetTexture(MaterialTextureType::Packed, texture.get(), 1, false);
    }

    void Terrain::MarkPaintDirty(const TerrainDirtyRect& rect)
    {
        if (rect.IsEmpty() || m_dense_width < 2 || m_dense_height < 2) return;
        const float sx = float(m_dense_width - 1) / (paint_resolution - 1);
        const float sz = float(m_dense_height - 1) / (paint_resolution - 1);
        const int x0 = max(0, int(floorf((rect.x0 - 1) * sx)));
        const int z0 = max(0, int(floorf((rect.z0 - 1) * sz)));
        const int x1 = min(int(m_dense_width - 1), int(ceilf((rect.x1 + 1) * sx)));
        const int z1 = min(int(m_dense_height - 1), int(ceilf((rect.z1 + 1) * sz)));
        m_prop_mask_bake_dirty.Merge(x0, z0, x1, z1);
        m_props_dirty.Merge(x0, z0, x1, z1);
    }

    void Terrain::FinishLayerPaint(uint32_t layer)
    {
        if (layer >= terrain_layer_max) return;
        auto& pixels = m_paint_pixels[layer];
        if (!pixels.empty() && none_of(pixels.begin(), pixels.end(), [](uint8_t v) { return v != 0; }))
        {
            pixels.clear();
            m_paint_encoded[layer].clear();
            m_paint_textures[layer].reset();
            BindLayerPaint(layer);
            PushToRenderer();
        }
        if (FlushPendingPropMask()) WorldHelpers::RefreshTerrainGpuScatter(this);
        FlushPendingProps();
    }

    void Terrain::RestoreLayerPaint(uint32_t layer, const vector<uint8_t>& pixels)
    {
        if (layer >= terrain_layer_max || (!pixels.empty() && pixels.size() != paint_resolution * paint_resolution)) return;
        TerrainDirtyRect dirty;
        const auto& old = m_paint_pixels[layer];
        for (int i = 0; i < paint_resolution * paint_resolution; ++i)
        {
            if ((old.empty() ? 0 : old[i]) != (pixels.empty() ? 0 : pixels[i]))
                dirty.Merge(i % paint_resolution, i / paint_resolution, i % paint_resolution, i / paint_resolution);
        }
        m_paint_pixels[layer] = pixels;
        m_paint_encoded[layer].clear();
        m_paint_textures[layer].reset();
        BindLayerPaint(layer);
        PushToRenderer();
        MarkPaintDirty(dirty);
        FinishLayerPaint(layer);
    }

    void Terrain::PaintLayer(uint32_t layer, const Vector3& center, const TerrainBrush& brush, float opacity, bool erase)
    {
        if (!IsLayerEnabled(layer) || brush.radius <= 0 || m_world_mapping.z <= 0 || m_world_mapping.w <= 0) return;
        const auto local = center - GetEntity()->GetMatrix().GetTranslation();
        constexpr int last = paint_resolution - 1;
        const float sx = last * m_world_mapping.z, sz = last * m_world_mapping.w;
        const float cx = (local.x - m_world_mapping.x) * sx, cz = (local.z - m_world_mapping.y) * sz;
        const int x0 = max(0, static_cast<int>(floorf(cx - brush.radius * sx)));
        const int z0 = max(0, static_cast<int>(floorf(cz - brush.radius * sz)));
        const int x1 = min(last, static_cast<int>(ceilf(cx + brush.radius * sx)));
        const int z1 = min(last, static_cast<int>(ceilf(cz + brush.radius * sz)));
        auto& pixels = m_paint_pixels[layer];
        if (erase && pixels.empty()) return;
        TerrainDirtyRect dirty;
        for (int z = z0; z <= z1; ++z)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const uint8_t alpha = static_cast<uint8_t>(roundf(255 * clamp(opacity, 0.0f, 1.0f) * brush.Weight((x - cx) / sx, (z - cz) / sz)));
                if (!alpha) continue;
                if (pixels.empty()) pixels.resize(paint_resolution * paint_resolution);
                auto& pixel = pixels[z * paint_resolution + x];
                const uint8_t next = erase ? min(pixel, static_cast<uint8_t>(255 - alpha)) : max(pixel, alpha);
                if (pixel == next) continue;
                pixel = next;
                dirty.Merge(x, z, x, z);
            }
        }
        if (dirty.IsEmpty()) return;
        MarkPaintDirty(dirty);
        m_paint_encoded[layer].clear();
        if (!m_paint_textures[layer])
        {
            BindLayerPaint(layer);
            PushToRenderer();
            return;
        }
        const int width = dirty.x1 - dirty.x0 + 1, height = dirty.z1 - dirty.z0 + 1;
        vector<uint8_t> patch(width * height);
        for (int row = 0; row < height; ++row)
            memcpy(patch.data() + row * width, pixels.data() + (dirty.z0 + row) * paint_resolution + dirty.x0, width);
        Renderer::QueueTextureRegionUpload(m_paint_textures[layer], dirty.x0, dirty.z0, width, height, patch.data());
    }

    void Terrain::ApplyBrush(const Vector3& world_center, const TerrainBrush& brush)
    {
        m_sculpt_snapshot.reset();
        if (!HasHeightfield())
        {
            return;
        }

        // transform brush center into terrain local space
        Vector3 local_center = world_center;
        if (Entity* entity = GetEntity())
        {
            local_center = entity->GetMatrix().Inverted() * world_center;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const float step_x = max(mapping.scale_x, 0.001f);
        const float step_z = max(mapping.scale_z, 0.001f);
        const int32_t cx   = static_cast<int32_t>(floorf((local_center.x + mapping.offset_x) / step_x));
        const int32_t cz   = static_cast<int32_t>(floorf((local_center.z + mapping.offset_z) / step_z));
        const int32_t rx   = static_cast<int32_t>(ceilf(brush.radius / step_x)) + 1;
        const int32_t rz   = static_cast<int32_t>(ceilf(brush.radius / step_z)) + 1;
        const int32_t x0   = max(cx - rx, 0);
        const int32_t z0   = max(cz - rz, 0);
        const int32_t x1   = min(cx + rx, static_cast<int32_t>(m_dense_width) - 1);
        const int32_t z1   = min(cz + rz, static_cast<int32_t>(m_dense_height) - 1);
        if (x1 < x0 || z1 < z0)
        {
            return;
        }

        // the heights before the stroke, what the brush moved is what the sculpt layer records
        const size_t span_x = static_cast<size_t>(x1 - x0 + 1);
        vector<float> before(span_x * static_cast<size_t>(z1 - z0 + 1));
        for (int32_t z = z0; z <= z1; z++)
        {
            const size_t row = static_cast<size_t>(z) * m_dense_width;
            float* dst       = before.data() + static_cast<size_t>(z - z0) * span_x;
            for (int32_t x = x0; x <= x1; x++)
            {
                dst[x - x0] = m_positions[row + static_cast<size_t>(x)].y;
            }
        }

        EnsureSculptGrid();
        TerrainSystem::ApplyBrush(
            m_positions,
            &m_height_data,
            m_dense_width,
            m_dense_height,
            mapping,
            local_center,
            brush,
            &m_sculpt
        );

        // the layer is what survives a regenerate, the seed is what the pads paint from, both
        // have to carry the stroke or a pad passing over it later would wipe it
        const bool seed_ok = m_positions_seed.size() == m_positions.size();
        for (int32_t z = z0; z <= z1; z++)
        {
            const size_t row = static_cast<size_t>(z) * m_dense_width;
            const float* src = before.data() + static_cast<size_t>(z - z0) * span_x;
            for (int32_t x = x0; x <= x1; x++)
            {
                const size_t index = row + static_cast<size_t>(x);
                const float moved  = m_positions[index].y - src[x - x0];
                if (fabsf(moved) < 1e-6f)
                {
                    continue;
                }

                m_sculpt.AddCell(x, z, moved);
                if (seed_ok)
                {
                    m_positions_seed[index].y += moved;
                }
            }
        }

        // the stroke lands on the mesh through the region flush, the editor decides when to flush,
        // the props under it are re-placed by FlushPendingProps once the stroke is over
        MarkHeightsDirty(x0, z0, x1, z1);
        m_props_dirty.Merge(x0, z0, x1, z1);
    }

    bool Terrain::FlattenRegion(
        float center_x,
        float center_z,
        float half_x,
        float half_z,
        float yaw,
        float world_height,
        float blend_margin
    )
    {
        if (!HasHeightfield())
        {
            return false;
        }

        ApplyFlattenToPositions(
            center_x,
            center_z,
            half_x,
            half_z,
            yaw,
            world_height,
            blend_margin
        );

        // region repair instead of a full remesh, the biome analysis maps keep their last bake
        FlushHeightEdits(true);
        PunchPropMaskFootprint(center_x, center_z, half_x + blend_margin, half_z + blend_margin, yaw);
        ClearFootprintProps(center_x, center_z, half_x + blend_margin, half_z + blend_margin, yaw);
        if (UploadPropMask())
        {
            PushToRenderer();
            WorldHelpers::RefreshTerrainGpuScatter(this);
        }
        return true;
    }

    void Terrain::ApplyFlattenToPositions(
        float center_x,
        float center_z,
        float half_x,
        float half_z,
        float yaw,
        float world_height,
        float blend_margin
    )
    {
        if (!HasHeightfield())
        {
            return;
        }

        float local_cx     = center_x;
        float local_cz     = center_z;
        float local_hx     = half_x;
        float local_hz     = half_z;
        float local_yaw    = yaw;
        float local_height = world_height;

        if (Entity* entity = GetEntity())
        {
            const Matrix inverse = entity->GetMatrix().Inverted();
            const Vector3 local_center = inverse * Vector3(center_x, world_height, center_z);
            local_cx     = local_center.x;
            local_cz     = local_center.z;
            local_height = local_center.y;

            const Vector3 world_axis(center_x + cosf(yaw), world_height, center_z + sinf(yaw));
            const Vector3 local_axis = inverse * world_axis - local_center;
            local_yaw = atan2f(local_axis.z, local_axis.x);

            const Vector3 world_x(center_x + cosf(yaw) * half_x, world_height, center_z + sinf(yaw) * half_x);
            const Vector3 world_z(center_x - sinf(yaw) * half_z, world_height, center_z + cosf(yaw) * half_z);
            local_hx = (inverse * world_x - local_center).Length();
            local_hz = (inverse * world_z - local_center).Length();
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const float step_x = max(mapping.scale_x, 0.001f);
        const float step_z = max(mapping.scale_z, 0.001f);
        const float step   = max(step_x, step_z);
        const float margin = max(max(blend_margin, 0.0f), step);
        const float inner  = min(step * 0.51f, margin);

        // only the cells under the obb plus its ramp, a pad is a speck on the grid
        float min_x = 0.0f;
        float min_z = 0.0f;
        float max_x = 0.0f;
        float max_z = 0.0f;
        obb_write_aabb(local_cx, local_cz, local_hx, local_hz, local_yaw, min_x, min_z, max_x, max_z);
        const int32_t x0 = max(static_cast<int32_t>(floorf((min_x - margin + mapping.offset_x) / step_x)), 0);
        const int32_t z0 = max(static_cast<int32_t>(floorf((min_z - margin + mapping.offset_z) / step_z)), 0);
        const int32_t x1 = min(static_cast<int32_t>(ceilf((max_x + margin + mapping.offset_x) / step_x)), static_cast<int32_t>(m_dense_width) - 1);
        const int32_t z1 = min(static_cast<int32_t>(ceilf((max_z + margin + mapping.offset_z) / step_z)), static_cast<int32_t>(m_dense_height) - 1);

        for (int32_t z = z0; z <= z1; z++)
        {
            const size_t row = static_cast<size_t>(z) * m_dense_width;
            for (int32_t x = x0; x <= x1; x++)
            {
                Vector3& position    = m_positions[row + x];
                const float distance = obb_outside_distance(
                    position.x,
                    position.z,
                    local_cx,
                    local_cz,
                    local_hx,
                    local_hz,
                    local_yaw
                );

                if (distance > margin)
                {
                    continue;
                }

                float weight = 1.0f;
                if (distance > inner && margin > inner)
                {
                    const float t = (distance - inner) / (margin - inner);
                    weight        = 1.0f - (t * t * (3.0f - 2.0f * t));
                }

                position.y += (local_height - position.y) * weight;
            }
        }

        MarkHeightsDirty(x0, z0, x1, z1);
    }

    void Terrain::MarkSplinePropCarvesDirty(uint64_t /*spline_id*/)
    {
        m_spline_carve_dirty = true;
    }

    void Terrain::MarkSplineHeightCarvesDirty(uint64_t spline_id)
    {
        m_road_carve_dirty = true;
        if (spline_id == 0)
        {
            m_road_carve_dirty_all = true;
            return;
        }

        m_road_carve_dirty_ids.insert(spline_id);
    }

    // drop the carve record without restoring, the caller is rebuilding the heightfield from scratch
    void Terrain::ClearRoadCarve()
    {
        m_road_carve_delta.clear();
        m_road_carve_bounds.clear();
        m_road_carve_jobs.clear();
        m_road_carve_dirty_ids.clear();
        m_road_carve_dirty     = false;
        m_road_carve_dirty_all = false;
    }

    uint64_t Terrain::GetGroundSignature(bool base) const
    {
        generated_cache::Hash hash;
        hash.Add(m_dense_width);
        hash.Add(m_dense_height);
        hash.Add(GetGridMapping());
        if (const Entity* entity = GetEntity())
        {
            hash.Add(entity->GetMatrix());
        }
        hash.Add(m_river_network ? m_river_network->GetHash() : uint64_t(0));
        const auto& positions = base && m_positions_seed.size() == m_positions.size() ? m_positions_seed : m_positions;
        hash.Add(generated_cache::HashBytes(positions.data(), positions.size() * sizeof(Vector3)));
        if (!base)
        {
            vector<float> pads;
            pads.reserve(m_platforms.size() * 6);
            for (const TerrainPlatform& pad : m_platforms)
            {
                pads.insert(pads.end(), {pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, pad.height});
            }
            hash.Add(generated_cache::HashBytes(pads.data(), pads.size() * sizeof(float)));
        }
        return hash.value;
    }

    bool Terrain::SampleHeightBase(float world_x, float world_z, float& height_out) const
    {
        if (!HasHeightfield()) return false;

        Entity* entity = GetEntity();
        const Matrix matrix = entity ? entity->GetMatrix() : Matrix::Identity;
        const Vector3 local = entity ? matrix.Inverted() * Vector3(world_x, 0.0f, world_z) : Vector3(world_x, 0.0f, world_z);
        // The seed includes sculpting, but excludes both building pads and road
        // carves. Moving a building must not move a road on the next world load.
        const auto& base = m_positions_seed.size() == m_positions.size() ? m_positions_seed : m_positions;
        const float height = TerrainSystem::SampleHeight(base, m_dense_width, m_dense_height, local.x, local.z, GetGridMapping());
        height_out = (matrix * Vector3(local.x, height, local.z)).y;
        return true;
    }

    void Terrain::RefreshSplineHeightCarves()
    {
        const Stopwatch bake_timer;
        uint32_t bake_hits = 0, bake_misses = 0;
        m_road_carve_dirty = false;

        if (!HasHeightfield())
        {
            m_road_carve_dirty_ids.clear();
            m_road_carve_dirty_all = false;
            return;
        }

        const size_t cell_count = m_positions.size();
        if (m_road_carve_delta.size() != cell_count)
        {
            m_road_carve_delta.assign(cell_count, 0.0f);
            m_road_carve_bounds.clear();
            m_road_carve_jobs.clear();
            m_road_carve_dirty_all = true;
        }

        const TerrainGridMapping mapping = GetGridMapping();

        // the flat bench the carve holds either side of the deck, it must span at least one grid cell
        // or bilinear interpolation between vertices can climb straight over the road surface
        const float plateau = 0.75f * max(mapping.scale_x, mapping.scale_z);

        Matrix world_to_local = Matrix::Identity;
        float world_to_local_scale = 1.0f;
        if (Entity* entity = GetEntity())
        {
            world_to_local = entity->GetMatrix().Inverted();
            const Vector3 origin = world_to_local * Vector3::Zero;
            world_to_local_scale = ((world_to_local * Vector3::Right) - origin).Length();
            if (world_to_local_scale < 1e-4f)
            {
                world_to_local_scale = 1.0f;
            }
        }

        const int32_t grid_max_x = static_cast<int32_t>(m_dense_width) - 1;
        const int32_t grid_max_z = static_cast<int32_t>(m_dense_height) - 1;

        auto to_grid_bounds = [&](float min_x, float min_z, float max_x, float max_z)
        {
            std::array<int32_t, 4> bounds;
            bounds[0] = clamp(static_cast<int32_t>(floorf((min_x + mapping.offset_x) / mapping.scale_x)), 0, grid_max_x);
            bounds[1] = clamp(static_cast<int32_t>(ceilf ((max_x + mapping.offset_x) / mapping.scale_x)), 0, grid_max_x);
            bounds[2] = clamp(static_cast<int32_t>(floorf((min_z + mapping.offset_z) / mapping.scale_z)), 0, grid_max_z);
            bounds[3] = clamp(static_cast<int32_t>(ceilf ((max_z + mapping.offset_z) / mapping.scale_z)), 0, grid_max_z);
            return bounds;
        };

        // collect every road that grades the ground and convert its deck into terrain local space
        std::vector<RoadCarveJob> jobs;
        for (Entity* entity : World::GetEntities())
        {
            if (!entity)
            {
                continue;
            }

            Spline* spline = entity->GetComponent<Spline>();
            if (!spline || !spline->CarvesTerrain())
            {
                continue;
            }

            const std::vector<SplineCarveSample>& samples = spline->GetCarveSamples();
            if (samples.size() < 2)
            {
                continue;
            }

            RoadCarveJob job;
            job.id          = entity->GetObjectId();
            job.bed_drop    = spline->GetCarveBedDrop();
            job.fill_margin = spline->GetCarveFillMargin() * world_to_local_scale;
            job.fill_slope  = tanf(clamp(spline->GetCarveFillSlopeDegrees(), 5.0f, 85.0f) * deg_to_rad);
            job.cut_slope   = tanf(clamp(spline->GetCarveCutSlopeDegrees(),  5.0f, 85.0f) * deg_to_rad);
            job.shoulder    = max(spline->GetCarveMaxShoulder(), plateau);

            job.points.reserve(samples.size());
            job.half_widths.reserve(samples.size());

            float min_x = numeric_limits<float>::max();
            float min_z = numeric_limits<float>::max();
            float max_x = -numeric_limits<float>::max();
            float max_z = -numeric_limits<float>::max();

            for (const SplineCarveSample& sample : samples)
            {
                const Vector3 local = world_to_local * sample.position;
                const float half    = sample.half_width * world_to_local_scale;
                job.points.push_back(local);
                job.half_widths.push_back(half);

                const float reach = half + job.shoulder;
                min_x = min(min_x, local.x - reach);
                max_x = max(max_x, local.x + reach);
                min_z = min(min_z, local.z - reach);
                max_z = max(max_z, local.z + reach);
            }

            job.bounds = to_grid_bounds(min_x, min_z, max_x, max_z);
            // A single road can cross the entire island. Bound consecutive
            // segments once so streaming only visits blocks near the new cells.
            // Include both endpoints and the larger half-width at either end.
            const float padding = max(mapping.scale_x, mapping.scale_z);
            for (size_t first = 0; first + 1 < job.points.size(); first += RoadCarveJob::segments_per_block)
            {
                const size_t last = min(first + RoadCarveJob::segments_per_block, job.points.size() - 1);
                Vector3 low = job.points[first], high = low;
                float half = job.half_widths[first];
                for (size_t i = first + 1; i <= last; ++i)
                {
                    low.x = min(low.x, job.points[i].x);
                    low.z = min(low.z, job.points[i].z);
                    high.x = max(high.x, job.points[i].x);
                    high.z = max(high.z, job.points[i].z);
                    half = max(half, job.half_widths[i]);
                }
                // One cell covers the half-diagonal used by the detail test.
                const float reach = half + job.shoulder + padding;
                job.segment_bounds.push_back(to_grid_bounds(low.x - reach, low.z - reach, high.x + reach, high.z + reach));
            }
            if (m_river_network)
            {
                const vector<Vector2> bridges = m_river_network->FindBridges(job.points);
                job.on_bridge.assign(job.points.size(), 0);
                float along = 0.0f;
                for (size_t i = 0; i + 1 < job.points.size() && !bridges.empty(); ++i)
                {
                    const float next = along + Vector2::Distance(Vector2(job.points[i].x, job.points[i].z), Vector2(job.points[i + 1].x, job.points[i + 1].z));
                    for (const Vector2& bridge : bridges)
                    {
                        if (next > bridge.x && along < bridge.y) job.on_bridge[i] = 1;
                    }
                    along = next;
                }
            }
            jobs.push_back(move(job));
        }

        // the dirty region is wherever a road used to be plus wherever it is now, roads that vanished
        // only contribute their old footprint so the ground there springs back
        std::vector<std::array<int32_t, 4>> dirty_regions;

        auto grow_rect = [&](const std::array<int32_t, 4>& bounds)
        {
            if (bounds[1] < bounds[0] || bounds[3] < bounds[2])
            {
                return;
            }

            auto merged = bounds;
            // Separate edits must not invalidate the untouched island between them.
            for (size_t i = 0; i < dirty_regions.size();)
            {
                const auto& region = dirty_regions[i];
                if (merged[1] < region[0] || merged[0] > region[1] ||
                    merged[3] < region[2] || merged[2] > region[3])
                {
                    ++i;
                    continue;
                }
                merged = {min(merged[0], region[0]), max(merged[1], region[1]),
                    min(merged[2], region[2]), max(merged[3], region[3])};
                dirty_regions.erase(dirty_regions.begin() + i);
                i = 0;
            }
            dirty_regions.push_back(merged);
        };

        std::unordered_map<uint64_t, std::array<int32_t, 4>> new_bounds;
        auto grow_segment = [&](const RoadCarveJob& job, size_t i)
        {
            const Vector3& a = job.points[i];
            const Vector3& b = job.points[i + 1];
            const float reach = max(job.half_widths[i], job.half_widths[i + 1]) + job.shoulder;
            grow_rect(to_grid_bounds(min(a.x, b.x) - reach, min(a.z, b.z) - reach,
                max(a.x, b.x) + reach, max(a.z, b.z) + reach));
        };
        for (const RoadCarveJob& job : jobs)
        {
            new_bounds[job.id] = job.bounds;

            if (m_road_carve_dirty_all || m_road_carve_dirty_ids.count(job.id) != 0)
            {
                const auto previous = m_road_carve_jobs.find(job.id);
                if (m_road_carve_dirty_all || previous == m_road_carve_jobs.end())
                {
                    grow_rect(job.bounds);
                    const auto old_bounds = m_road_carve_bounds.find(job.id);
                    if (old_bounds != m_road_carve_bounds.end()) grow_rect(old_bounds->second);
                    continue;
                }
                const RoadCarveJob& old = previous->second;
                const bool settings_changed = old.bed_drop != job.bed_drop || old.fill_margin != job.fill_margin ||
                    old.fill_slope != job.fill_slope || old.cut_slope != job.cut_slope || old.shoulder != job.shoulder;
                road_edit::changed_segments(old.points, job.points,
                    [&](size_t a, size_t b) { return old.points[a] == job.points[b] && old.half_widths[a] == job.half_widths[b]; },
                    [&](size_t i) { grow_segment(old, i); }, [&](size_t i) { grow_segment(job, i); }, settings_changed);
            }
        }

        for (const auto& previous : m_road_carve_bounds)
        {
            const bool vanished = new_bounds.find(previous.first) == new_bounds.end();
            if (vanished || m_road_carve_dirty_all)
            {
                grow_rect(previous.second);
            }
        }

        m_road_carve_bounds    = move(new_bounds);
        m_road_carve_jobs.clear();
        for (const RoadCarveJob& job : jobs) m_road_carve_jobs.emplace(job.id, job);
        m_road_carve_dirty_ids.clear();
        m_road_carve_dirty_all = false;

        if (dirty_regions.empty())
        {
            return;
        }

        for (const auto& region : dirty_regions)
        {
            const int32_t rect_x0 = region[0];
            const int32_t rect_x1 = region[1];
            const int32_t rect_z0 = region[2];
            const int32_t rect_z1 = region[3];
            const uint32_t rect_width  = static_cast<uint32_t>(rect_x1 - rect_x0 + 1);
            const uint32_t rect_height = static_cast<uint32_t>(rect_z1 - rect_z0 + 1);

            // put the ground back the way it was before any road touched this region
            CutRiverGround(rect_x0, rect_z0, rect_x1, rect_z1, true);
            for (int32_t z = rect_z0; z <= rect_z1; z++)
            {
                const size_t row = static_cast<size_t>(z) * m_dense_width;
                for (int32_t x = rect_x0; x <= rect_x1; x++)
                {
                    const size_t index = row + static_cast<size_t>(x);
                    m_positions[index].y   -= m_road_carve_delta[index];
                    m_road_carve_delta[index] = 0.0f;
                }
            }

            generated_cache::Hash carve_hash;
            carve_hash.Add(uint32_t(2)); // envelope/carve policy and region layout
            carve_hash.Add(region); carve_hash.Add(m_dense_width); carve_hash.Add(m_dense_height);
            carve_hash.Add(plateau);
            for (int32_t z = rect_z0; z <= rect_z1; ++z)
                carve_hash.Bytes(m_positions.data() + size_t(z) * m_dense_width + rect_x0, size_t(rect_width) * sizeof(Vector3));
            for (const RoadCarveJob& job : jobs)
            {
                if (job.bounds[1] < rect_x0 || job.bounds[0] > rect_x1 || job.bounds[3] < rect_z0 || job.bounds[2] > rect_z1) continue;
                carve_hash.Add(job.points); carve_hash.Add(job.half_widths);
                carve_hash.Add(job.bed_drop); carve_hash.Add(job.fill_margin);
                carve_hash.Add(job.fill_slope); carve_hash.Add(job.cut_slope); carve_hash.Add(job.shoulder);
            }
            const auto carve_path = generated_cache::Path(World::GetResourceDirectory(), "road_carves", carve_hash.value);
            vector<float> baked_heights;
            const bool hit = generated_cache::Load(carve_path, carve_hash.value, baked_heights) &&
                baked_heights.size() == size_t(rect_width) * rect_height &&
                all_of(baked_heights.begin(), baked_heights.end(), [](float v) { return std::isfinite(v); });
            if (hit)
            {
                ++bake_hits;
                for (int32_t z = rect_z0; z <= rect_z1; ++z)
                for (int32_t x = rect_x0; x <= rect_x1; ++x)
                {
                    const size_t index = size_t(z) * m_dense_width + x;
                    const float height = baked_heights[size_t(z - rect_z0) * rect_width + x - rect_x0];
                    m_road_carve_delta[index] = height - m_positions[index].y;
                    m_positions[index].y = height;
                }
            }
            else
            {
                ++bake_misses;
                ApplyRoadHeightConstraints(m_positions, m_dense_width, mapping,
                    rect_x0, rect_z0, rect_x1, rect_z1, plateau, &m_road_carve_delta);

                baked_heights.reserve(size_t(rect_width) * rect_height);
                for (int32_t z = rect_z0; z <= rect_z1; ++z)
                for (int32_t x = rect_x0; x <= rect_x1; ++x)
                    baked_heights.push_back(m_positions[size_t(z) * m_dense_width + x].y);
                generated_cache::Save(carve_path, carve_hash.value, baked_heights);
            }
            CutRiverGround(rect_x0, rect_z0, rect_x1, rect_z1);

            if (m_defer_surface_commit)
            {
                if (m_height_data.size() == m_positions.size())
                {
                    for (int32_t z = rect_z0; z <= rect_z1; ++z)
                    {
                        const size_t row = static_cast<size_t>(z) * m_dense_width;
                        for (int32_t x = rect_x0; x <= rect_x1; ++x)
                        {
                            m_height_data[row + x] = m_positions[row + x].y;
                        }
                    }
                }
                m_prop_mask_bake_dirty.Merge(max(rect_x0 - 2, 0), max(rect_z0 - 2, 0),
                    min(rect_x1 + 2, static_cast<int32_t>(m_dense_width) - 1),
                    min(rect_z1 + 2, static_cast<int32_t>(m_dense_height) - 1));
            }
            else
            {
                // repair only what moved, the flush adds the seam ring and patches the height texture in place
                MarkHeightsDirty(rect_x0, rect_z0, rect_x1, rect_z1);
                FlushHeightEdits(true);
            }

            // the road edges and their cut and fill slopes are graded again on the pages, a metre apart
            MarkRoadDetailDirty(rect_x0 - 1, rect_z0 - 1, rect_x1, rect_z1);
        }
        // Existing fine patches must follow road edits and the first road bake too.
        // Otherwise their pre-carve triangles can cover an otherwise protected deck.
        if (!m_defer_surface_commit)
        {
            for (const TerrainPlatform& pad : m_platforms)
            {
                float cx, cz, hx, hz, yaw, height;
                platform_to_local(GetEntity(), pad, cx, cz, hx, hz, yaw, height);
                float min_x, min_z, max_x, max_z;
                obb_write_aabb(cx, cz, hx, hz, yaw, min_x, min_z, max_x, max_z);
                const float margin = pad_deform_margin(pad, max(mapping.scale_x, mapping.scale_z));
                const auto bounds = to_grid_bounds(min_x - margin, min_z - margin, max_x + margin, max_z + margin);
                for (const auto& region : dirty_regions)
                {
                    if (bounds[1] < region[0] || bounds[0] > region[1] ||
                        bounds[3] < region[2] || bounds[2] > region[3]) continue;
                    SyncPadRefine(pad, true);
                    break;
                }
            }
        }
        if (!m_defer_surface_commit)
        {
            SpawnRiverBridges();
        }
        SP_LOG_INFO("Road carve bake: %u hits, %u misses (missing/stale/invalid), %.2f ms",
            bake_hits, bake_misses, bake_timer.GetElapsedTimeMs());
    }

    void Terrain::CutRiverGround(int32_t x0, int32_t z0, int32_t x1, int32_t z1, bool restore)
    {
        if (!m_river_network || m_positions_seed.size() != m_positions.size())
        {
            return;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        if (m_river_ground.empty())
        {
            float min_x = 0.0f, min_z = 0.0f, max_x = 0.0f, max_z = 0.0f;
            if (!m_river_network->GetBounds(min_x, min_z, max_x, max_z))
            {
                return;
            }

            const int32_t vx0 = max(static_cast<int32_t>((min_x + mapping.offset_x) / mapping.scale_x), 0);
            const int32_t vz0 = max(static_cast<int32_t>((min_z + mapping.offset_z) / mapping.scale_z), 0);
            const int32_t vx1 = min(static_cast<int32_t>((max_x + mapping.offset_x) / mapping.scale_x) + 1, static_cast<int32_t>(m_dense_width) - 1);
            const int32_t vz1 = min(static_cast<int32_t>((max_z + mapping.offset_z) / mapping.scale_z) + 1, static_cast<int32_t>(m_dense_height) - 1);
            // a triangle that crosses the channel has to clear the water with all of its corners
            const float cover = max(mapping.scale_x, mapping.scale_z) * 1.1f;
            const float sea   = GetSeaLevelLocal();
            for (int32_t z = vz0; z <= vz1; ++z)
            {
                for (int32_t x = vx0; x <= vx1; ++x)
                {
                    const uint32_t index  = static_cast<uint32_t>(z) * m_dense_width + static_cast<uint32_t>(x);
                    const Vector3& ground = m_positions_seed[index];
                    if (!m_river_network->Reaches(ground.x, ground.z))
                    {
                        continue;
                    }

                    const RiverNetwork::Shape shape = m_river_network->Evaluate(ground.x, ground.z, ground.y);
                    float height = min(shape.height, ground.y);
                    if (shape.edge < cover)
                    {
                        height = min(height, shape.level - (shape.level < sea + 0.2f ? 0.6f : 0.2f));
                    }

                    if (height < ground.y - 0.02f)
                    {
                        m_river_ground.emplace(index, height);
                    }
                }
            }
        }

        const bool sync_heights = m_height_data.size() == m_positions.size();
        for (const auto& [index, height] : m_river_ground)
        {
            const int32_t x = static_cast<int32_t>(index % m_dense_width);
            const int32_t z = static_cast<int32_t>(index / m_dense_width);
            if (x < x0 || x > x1 || z < z0 || z > z1)
            {
                continue;
            }

            float& y          = m_positions[index].y;
            const float ground = m_positions_seed[index].y;
            if (restore)
            {
                if (m_river_cut.erase(index) == 0)
                {
                    continue;
                }
                y = ground;
            }
            else
            {
                // roads and pads keep what they built, the pages open the channel under them
                if (m_river_cut.contains(index) || fabsf(y - ground) > 1e-3f)
                {
                    continue;
                }
                m_river_cut.insert(index);
                y = height;
            }

            if (sync_heights)
            {
                m_height_data[index] = y;
            }
        }
    }

    void Terrain::ApplyRoadHeightConstraints(
        vector<Vector3>& positions, uint32_t stride, const TerrainGridMapping& mapping,
        int32_t rect_x0, int32_t rect_z0, int32_t rect_x1, int32_t rect_z1,
        float plateau, vector<float>* deltas) const
    {
        if (rect_x1 < rect_x0 || rect_z1 < rect_z0 || m_road_carve_jobs.empty()) return;
        const uint32_t rect_width = static_cast<uint32_t>(rect_x1 - rect_x0 + 1);
        const uint32_t rect_height = static_cast<uint32_t>(rect_z1 - rect_z0 + 1);
        // Cached job bounds use the dense grid, including when constraining a finer patch.
        const TerrainGridMapping dense = GetGridMapping();
        const float dense_x0 = (rect_x0 * mapping.scale_x - mapping.offset_x + dense.offset_x) / dense.scale_x;
        const float dense_x1 = (rect_x1 * mapping.scale_x - mapping.offset_x + dense.offset_x) / dense.scale_x;
        const float dense_z0 = (rect_z0 * mapping.scale_z - mapping.offset_z + dense.offset_z) / dense.scale_z;
        const float dense_z1 = (rect_z1 * mapping.scale_z - mapping.offset_z + dense.offset_z) / dense.scale_z;
        // two envelopes, the highest fill cone and the lowest cut cone
        // the cut cone holds a flat plateau one grid cell wide around every road point, which is what
        // guarantees the carved surface can never interpolate up through the deck between vertices
        const size_t scratch_count = static_cast<size_t>(rect_width) * rect_height;
        vector<float> raise_to(scratch_count, -numeric_limits<float>::max());
        vector<float> lower_to(scratch_count,  numeric_limits<float>::max());

        auto apply_segment = [&](const RoadCarveJob& job, size_t s)
        {
            {
                const Vector3& a = job.points[s];
                const Vector3& b = job.points[s + 1];
                const float half_a = job.half_widths[s];
                const float half_b = job.half_widths[s + 1];
                const float reach  = max(half_a, half_b) + job.shoulder;

                const int32_t sx0 = max(static_cast<int32_t>(floorf((min(a.x, b.x) - reach + mapping.offset_x) / mapping.scale_x)), rect_x0);
                const int32_t sx1 = min(static_cast<int32_t>(ceilf ((max(a.x, b.x) + reach + mapping.offset_x) / mapping.scale_x)), rect_x1);
                const int32_t sz0 = max(static_cast<int32_t>(floorf((min(a.z, b.z) - reach + mapping.offset_z) / mapping.scale_z)), rect_z0);
                const int32_t sz1 = min(static_cast<int32_t>(ceilf ((max(a.z, b.z) + reach + mapping.offset_z) / mapping.scale_z)), rect_z1);

                if (sx1 < sx0 || sz1 < sz0)
                {
                    return;
                }

                const float dx = b.x - a.x;
                const float dz = b.z - a.z;
                const float segment_length_sq = dx * dx + dz * dz;

                for (int32_t z = sz0; z <= sz1; z++)
                {
                    const size_t row        = static_cast<size_t>(z) * stride;
                    const size_t scratch_row = static_cast<size_t>(z - rect_z0) * rect_width;

                    for (int32_t x = sx0; x <= sx1; x++)
                    {
                        const size_t index = row + static_cast<size_t>(x);
                        const Vector3& cell = positions[index];

                        float t = 0.0f;
                        if (segment_length_sq > 1e-8f)
                        {
                            t = ((cell.x - a.x) * dx + (cell.z - a.z) * dz) / segment_length_sq;
                            t = clamp(t, 0.0f, 1.0f);
                        }

                        const float px = a.x + dx * t;
                        const float pz = a.z + dz * t;
                        const float ox = cell.x - px;
                        const float oz = cell.z - pz;
                        const float distance = sqrtf(ox * ox + oz * oz);

                        const float half = half_a + (half_b - half_a) * t;
                        if (distance > half + job.shoulder)
                        {
                            continue;
                        }

                        const size_t scratch = scratch_row + static_cast<size_t>(x - rect_x0);
                        const float bed      = (a.y + (b.y - a.y) * t) - job.bed_drop;

                        // Support the bank without widening the cut into a neighbouring road.
                        const float fill_over = road_fill_distance(distance - half, job.fill_margin);
                        raise_to[scratch] = max(raise_to[scratch], bed - fill_over * job.fill_slope);

                        // cut cone, lowest one wins, the plateau keeps it at bed level for a whole grid
                        // cell around the road so bilinear interpolation can never climb over the deck
                        const float cut_over = max(0.0f, distance - half - plateau);
                        lower_to[scratch] = min(lower_to[scratch], bed + cut_over * job.cut_slope);
                    }
                }
            }
        };

        for (const auto& [id, job] : m_road_carve_jobs)
        {
            if (job.bounds[1] < dense_x0 || job.bounds[0] > dense_x1 ||
                job.bounds[3] < dense_z0 || job.bounds[2] > dense_z1)
            {
                continue;
            }

            for (size_t s = 0; s + 1 < job.points.size(); s++)
            {
                apply_segment(job, s);
            }
        }

        // resolve both envelopes against the untouched ground
        for (int32_t z = rect_z0; z <= rect_z1; z++)
        {
            const size_t row         = static_cast<size_t>(z) * stride;
            const size_t scratch_row = static_cast<size_t>(z - rect_z0) * rect_width;

            for (int32_t x = rect_x0; x <= rect_x1; x++)
            {
                const size_t scratch = scratch_row + static_cast<size_t>(x - rect_x0);
                if (lower_to[scratch] == numeric_limits<float>::max())
                {
                    continue;
                }

                const size_t index = row + static_cast<size_t>(x);
                const float base   = positions[index].y;

                float target = max(base, raise_to[scratch]);
                target       = min(target, lower_to[scratch]);

                if (deltas) (*deltas)[index] = target - base;
                positions[index].y      = target;
            }
        }

    }

    void Terrain::CollectTilesInRegion(
        float local_min_x,
        float local_min_z,
        float local_max_x,
        float local_max_z,
        unordered_set<uint32_t>& tiles_out
    ) const
    {
        const TerrainGridMapping mapping = GetGridMapping();
        const uint32_t n   = max(m_tile_count, 1u);
        const float tile_w = max(mapping.extent_x / static_cast<float>(n), 0.001f);
        const float tile_d = max(mapping.extent_z / static_cast<float>(n), 0.001f);

        // tiles split on whole cells so their edges can sit up to a cell away from the even split, pad by one cell
        const float pad_x = max(mapping.scale_x, 0.0f);
        const float pad_z = max(mapping.scale_z, 0.0f);
        const int tx0 = max(static_cast<int>(floorf((local_min_x - pad_x + mapping.offset_x) / tile_w)), 0);
        const int tz0 = max(static_cast<int>(floorf((local_min_z - pad_z + mapping.offset_z) / tile_d)), 0);
        const int tx1 = min(static_cast<int>(floorf((local_max_x + pad_x + mapping.offset_x) / tile_w)), static_cast<int>(n) - 1);
        const int tz1 = min(static_cast<int>(floorf((local_max_z + pad_z + mapping.offset_z) / tile_d)), static_cast<int>(n) - 1);

        for (int tz = tz0; tz <= tz1; tz++)
        {
            for (int tx = tx0; tx <= tx1; tx++)
            {
                tiles_out.insert(static_cast<uint32_t>(tz) * n + static_cast<uint32_t>(tx));
            }
        }
    }

    void Terrain::CollectTilesInWorldRect(
        float world_min_x,
        float world_min_z,
        float world_max_x,
        float world_max_z,
        unordered_set<uint32_t>& tiles_out
    ) const
    {
        float local_min_x = world_min_x;
        float local_min_z = world_min_z;
        float local_max_x = world_max_x;
        float local_max_z = world_max_z;
        if (Entity* entity = GetEntity())
        {
            const Matrix inverse = entity->GetMatrix().Inverted();
            const Vector3 a = inverse * Vector3(world_min_x, 0.0f, world_min_z);
            const Vector3 b = inverse * Vector3(world_max_x, 0.0f, world_min_z);
            const Vector3 c = inverse * Vector3(world_min_x, 0.0f, world_max_z);
            const Vector3 d = inverse * Vector3(world_max_x, 0.0f, world_max_z);
            local_min_x = min(min(a.x, b.x), min(c.x, d.x));
            local_max_x = max(max(a.x, b.x), max(c.x, d.x));
            local_min_z = min(min(a.z, b.z), min(c.z, d.z));
            local_max_z = max(max(a.z, b.z), max(c.z, d.z));
        }

        CollectTilesInRegion(local_min_x, local_min_z, local_max_x, local_max_z, tiles_out);
    }

    void Terrain::PatchTilesInRegion(float local_min_x, float local_min_z, float local_max_x, float local_max_z)
    {
        if (!m_mesh || m_tile_offsets.empty() || !HasHeightfield())
        {
            return;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        unordered_set<uint32_t> tiles;
        CollectTilesInRegion(local_min_x, local_min_z, local_max_x, local_max_z, tiles);

        vector<RHI_Vertex_PosTexNorTan>& verts = m_mesh->GetVertices();
        unordered_set<uint32_t> touched;

        bool has_drops = false;
        {
            shared_lock lock(m_detail_mutex);
            has_drops = !m_detail_drop.empty();
        }

        // a vertex under the detail pages renders sunk below them, everything else reads it unchanged
        auto detail_drop = [&](float lx, float lz) -> float
        {
            if (!has_drops)
            {
                return 0.0f;
            }

            const float gx = (lx + mapping.offset_x) / max(mapping.scale_x, 1e-4f);
            const float gz = (lz + mapping.offset_z) / max(mapping.scale_z, 1e-4f);
            const float rx = roundf(gx);
            const float rz = roundf(gz);
            if (fabsf(gx - rx) > 1e-2f || fabsf(gz - rz) > 1e-2f || rx < 0.0f || rz < 0.0f ||
                rx >= static_cast<float>(m_dense_width) || rz >= static_cast<float>(m_dense_height))
            {
                return 0.0f;
            }

            return GetDetailDrop(static_cast<uint32_t>(rz) * m_dense_width + static_cast<uint32_t>(rx));
        };

        for (uint32_t tile_index : tiles)
        {
            if (tile_index >= m_mesh->GetSubMeshCount() || tile_index >= m_tile_offsets.size())
            {
                continue;
            }

            const Vector3& offset = m_tile_offsets[tile_index];
            const SubMesh& sub    = m_mesh->GetSubMesh(tile_index);
            const auto edit = [&](RHI_Vertex_PosTexNorTan& vertex)
            {
                const float lx = vertex.pos[0] + offset.x, lz = vertex.pos[2] + offset.z;
                if (lx < local_min_x || lx > local_max_x || lz < local_min_z || lz > local_max_z) return false;
                const float old_height = vertex.pos[1];
                const uint32_t old_normal = vertex.nor;
                vertex.pos[1] = TerrainSystem::SampleHeight(m_positions, m_dense_width, m_dense_height, lx, lz, mapping) - detail_drop(lx, lz);
                vertex.set_normal(TerrainSystem::SampleNormal(m_positions, m_dense_width, m_dense_height, lx, lz, mapping));
                return vertex.pos[1] != old_height || vertex.nor != old_normal;
            };
            const BoundingBox region(Vector3(local_min_x - offset.x, -FLT_MAX, local_min_z - offset.z),
                Vector3(local_max_x - offset.x, FLT_MAX, local_max_z - offset.z));
            bool tile_changed = m_mesh->EditClusterPages(tile_index, region, edit);
            if (sub.HasGeometry())
            {
                const auto& lod = sub.root;
                if (lod.vertex_count == 0)
                {
                    continue;
                }

                // only the span that actually moved goes to the gpu, a house sized pad on a big tile is a sliver of it
                uint32_t first = lod.vertex_count;
                uint32_t last  = 0;
                for (uint32_t i = 0; i < lod.vertex_count; i++)
                {
                    RHI_Vertex_PosTexNorTan& vertex = verts[lod.vertex_offset + i];
                    if (!edit(vertex)) continue;
                    first = min(first, i);
                    last  = max(last, i + 1);
                }

                if (last > first)
                {
                    m_mesh->UploadVertexRange(lod.vertex_offset + first, last - first);
                    tile_changed = true;
                }
            }

            if (tile_changed)
            {
                m_mesh->RefreshGeometryBounds(tile_index);
                touched.insert(tile_index);
            }
        }

        if (!m_entity_ptr)
        {
            return;
        }

        for (Entity* child : m_entity_ptr->GetChildren())
        {
            const int index = ParseTileIndex(child);
            if (index < 0 || touched.find(static_cast<uint32_t>(index)) == touched.end())
            {
                continue;
            }

            if (Render* render = child->GetComponent<Render>())
            {
                render->SetMesh(m_mesh.get(), static_cast<uint32_t>(index));

                // ray traced shadows trace the blas, not the vertex buffer, a stale one shades the old ground
                if (render->GetAllowBlasUpdate())
                {
                    render->SetNeedsBlasRefit(true);
                }
                else
                {
                    render->SetAllowBlasUpdate(true);
                    render->InvalidateAccelerationStructure();
                }
            }
        }
    }

    void Terrain::RebuildPhysicsInRegion(float local_min_x, float local_min_z, float local_max_x, float local_max_z, bool holes_only)
    {
        if (!m_entity_ptr)
        {
            return;
        }

        unordered_set<uint32_t> touched;
        CollectTilesInRegion(local_min_x, local_min_z, local_max_x, local_max_z, touched);

        for (Entity* child : m_entity_ptr->GetChildren())
        {
            const int index = ParseTileIndex(child);
            if (index < 0 || touched.find(static_cast<uint32_t>(index)) == touched.end())
            {
                continue;
            }

            if (Physics* physics = child->GetComponent<Physics>())
            {
                const TerrainGridMapping mapping = GetGridMapping();
                if (!holes_only || !physics->UpdateHeightfieldHoles(
                    static_cast<int32_t>(floorf((local_min_x + mapping.offset_x) / mapping.scale_x)),
                    static_cast<int32_t>(floorf((local_min_z + mapping.offset_z) / mapping.scale_z)),
                    static_cast<int32_t>(ceilf((local_max_x + mapping.offset_x) / mapping.scale_x)),
                    static_cast<int32_t>(ceilf((local_max_z + mapping.offset_z) / mapping.scale_z))))
                    physics->Rebuild();
            }
        }
    }

    void Terrain::MarkHeightsDirty(int32_t x0, int32_t z0, int32_t x1, int32_t z1)
    {
        if (!HasHeightfield())
        {
            return;
        }

        x0 = clamp(x0, 0, static_cast<int32_t>(m_dense_width) - 1);
        x1 = clamp(x1, 0, static_cast<int32_t>(m_dense_width) - 1);
        z0 = clamp(z0, 0, static_cast<int32_t>(m_dense_height) - 1);
        z1 = clamp(z1, 0, static_cast<int32_t>(m_dense_height) - 1);
        m_height_dirty.Merge(x0, z0, x1, z1);
    }

    void Terrain::MarkHeightsDirtyLocal(float local_min_x, float local_min_z, float local_max_x, float local_max_z)
    {
        if (!HasHeightfield())
        {
            return;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const float step_x = max(mapping.scale_x, 0.001f);
        const float step_z = max(mapping.scale_z, 0.001f);
        MarkHeightsDirty(
            static_cast<int32_t>(floorf((local_min_x + mapping.offset_x) / step_x)),
            static_cast<int32_t>(floorf((local_min_z + mapping.offset_z) / step_z)),
            static_cast<int32_t>(ceilf((local_max_x + mapping.offset_x) / step_x)),
            static_cast<int32_t>(ceilf((local_max_z + mapping.offset_z) / step_z))
        );
    }

    bool Terrain::FlushHeightEdits(bool commit)
    {
        SP_PROFILE_CPU();
        if (!HasHeightfield())
        {
            m_height_dirty.Clear();
            return false;
        }

        bool texture_recreated = false;
        if (!m_height_dirty.IsEmpty())
        {
            // one ring of cells around the edit so the normals on the seam are recomputed too
            TerrainDirtyRect rect = m_height_dirty;
            rect.x0 = max(rect.x0 - 2, 0);
            rect.z0 = max(rect.z0 - 2, 0);
            rect.x1 = min(rect.x1 + 2, static_cast<int32_t>(m_dense_width) - 1);
            rect.z1 = min(rect.z1 + 2, static_cast<int32_t>(m_dense_height) - 1);
            m_height_dirty.Clear();

            // keep the flat height mirror in step, rows only
            if (m_height_data.size() == m_positions.size())
            {
                for (int32_t z = rect.z0; z <= rect.z1; z++)
                {
                    const size_t row = static_cast<size_t>(z) * m_dense_width;
                    for (int32_t x = rect.x0; x <= rect.x1; x++)
                    {
                        m_height_data[row + x] = m_positions[row + x].y;
                    }
                }
            }

            const TerrainGridMapping mapping = GetGridMapping();
            const float min_x = static_cast<float>(rect.x0) * mapping.scale_x - mapping.offset_x;
            const float max_x = static_cast<float>(rect.x1) * mapping.scale_x - mapping.offset_x;
            const float min_z = static_cast<float>(rect.z0) * mapping.scale_z - mapping.offset_z;
            const float max_z = static_cast<float>(rect.z1) * mapping.scale_z - mapping.offset_z;

            SP_PROFILE_CPU_START("terrain_patch_tiles");
            PatchTilesInRegion(min_x, min_z, max_x, max_z);
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("terrain_upload_heights");
            texture_recreated = UploadHeightRegion(rect);
            SP_PROFILE_CPU_END();

            // collision and the biome mask wait for the commit flush
            m_physics_dirty.Merge(rect.x0, rect.z0, rect.x1, rect.z1);
            m_prop_mask_bake_dirty.Merge(rect.x0, rect.z0, rect.x1, rect.z1);
        }

        if (commit)
        {
            SP_PROFILE_CPU_START("terrain_flush_physics");
            FlushPendingPhysics();
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("terrain_flush_prop_mask");
            if (FlushPendingPropMask())
            {
                texture_recreated = true;
            }
            SP_PROFILE_CPU_END();
        }

        if (texture_recreated)
        {
            SP_PROFILE_CPU_START("terrain_refresh_scatter");
            PushToRenderer();
            WorldHelpers::RefreshTerrainGpuScatter(this);
            SP_PROFILE_CPU_END();
        }

        return texture_recreated;
    }

    void Terrain::FlushPendingPhysics()
    {
        if (!m_detail_collision_dirty.IsEmpty() && HasHeightfield())
        {
            const auto rect = m_detail_collision_dirty;
            m_detail_collision_dirty.Clear();
            const TerrainGridMapping mapping = GetGridMapping();
            RebuildPhysicsInRegion(rect.x0 * mapping.scale_x - mapping.offset_x,
                rect.z0 * mapping.scale_z - mapping.offset_z,
                rect.x1 * mapping.scale_x - mapping.offset_x,
                rect.z1 * mapping.scale_z - mapping.offset_z, true);
        }
        if (m_physics_dirty.IsEmpty() || !HasHeightfield())
        {
            m_physics_dirty.Clear();
            m_detail_collision_dirty.Clear();
            return;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const float min_x = static_cast<float>(m_physics_dirty.x0) * mapping.scale_x - mapping.offset_x;
        const float max_x = static_cast<float>(m_physics_dirty.x1) * mapping.scale_x - mapping.offset_x;
        const float min_z = static_cast<float>(m_physics_dirty.z0) * mapping.scale_z - mapping.offset_z;
        const float max_z = static_cast<float>(m_physics_dirty.z1) * mapping.scale_z - mapping.offset_z;
        m_physics_dirty.Clear();
        m_detail_collision_dirty.Clear();

        RebuildPhysicsInRegion(min_x, min_z, max_x, max_z);
    }

    void Terrain::FlushPendingProps()
    {
        if (m_props_dirty.IsEmpty() || !HasHeightfield())
        {
            m_props_dirty.Clear();
            return;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const float min_x = static_cast<float>(m_props_dirty.x0) * mapping.scale_x - mapping.offset_x;
        const float max_x = static_cast<float>(m_props_dirty.x1) * mapping.scale_x - mapping.offset_x;
        const float min_z = static_cast<float>(m_props_dirty.z0) * mapping.scale_z - mapping.offset_z;
        const float max_z = static_cast<float>(m_props_dirty.z1) * mapping.scale_z - mapping.offset_z;
        m_props_dirty.Clear();

        if (m_is_generating.load())
        {
            return;
        }

        unordered_set<uint32_t> touched;
        CollectTilesInRegion(min_x, min_z, max_x, max_z, touched);
        if (touched.empty())
        {
            return;
        }

        vector<uint32_t> tiles(touched.begin(), touched.end());
        sort(tiles.begin(), tiles.end());

        // no props on this terrain yet, a full populate is the editor's call, not the brush's, the
        // placement triangles still follow the edit so that populate lands on the sculpted ground
        if (!m_spawn_biome_props || (m_prop_instance_seed.empty() && m_prop_entity_seed.empty()))
        {
            RefreshPlacementData(tiles);
            return;
        }

        WorldHelpers::RepopulateTerrainProps(this, tiles);
    }

    void Terrain::RefreshPlacementData(const vector<uint32_t>& tile_indices)
    {
        if (!m_mesh)
        {
            return;
        }

        // lod 0 of a tile sub mesh is the tile's own triangles, tile local like the generate time
        // data, and PatchTilesInRegion has already written the new heights into it

        for (uint32_t tile_index : tile_indices)
        {
            if (tile_index >= m_mesh->GetSubMeshCount())
            {
                continue;
            }

            const SubMesh& sub = m_mesh->GetSubMesh(tile_index);
            if (sub.root.index_count == 0)
            {
                continue;
            }

            const GeometryRange& lod = sub.root;
            if (lod.index_count < 3 || lod.vertex_count == 0)
            {
                continue;
            }

            vector<vector<RHI_Vertex_PosTexNorTan>> tile_vertices(1);
            vector<vector<uint32_t>> tile_indices(1);
            if (!m_mesh->ReadGeometry(tile_index, &tile_indices[0], &tile_vertices[0])) continue;

            unordered_map<uint64_t, vector<TriangleData>> refreshed;
            placement::compute_triangle_data(tile_vertices, tile_indices, 0, refreshed);
            m_triangle_data[tile_index] = move(refreshed[0]);
        }
    }

    vector<uint32_t> Terrain::EnsurePlacementData(const vector<uint32_t>& tile_indices)
    {
        // serial, the scatter jobs read the map from many threads right after this
        vector<uint32_t> missing;
        for (uint32_t tile_index : tile_indices)
        {
            if (m_triangle_data.find(tile_index) == m_triangle_data.end())
            {
                missing.push_back(tile_index);
            }
        }

        if (!missing.empty())
        {
            RefreshPlacementData(missing);
        }
        return missing;
    }

    void Terrain::ReleasePlacementData(const vector<uint32_t>& tile_indices)
    {
        for (uint32_t tile : tile_indices)
            m_triangle_data.erase(tile);
    }

    void Terrain::EnsureSculptGrid()
    {
        if (!HasHeightfield())
        {
            return;
        }

        // lattice cell (x, z) is dense cell (x, z), see FlushHeightEdits for the position formula
        const TerrainGridMapping mapping = GetGridMapping();
        if (!m_sculpt.MatchesGrid(-mapping.offset_x, -mapping.offset_z, mapping.scale_x, mapping.scale_z)) m_sculpt_snapshot.reset();
        m_sculpt.SetGrid(-mapping.offset_x, -mapping.offset_z, mapping.scale_x, mapping.scale_z);
    }

    bool Terrain::ApplySculptLayer()
    {
        if (m_sculpt.IsEmpty() || !HasHeightfield())
        {
            return false;
        }

        EnsureSculptGrid();

        if (!m_sculpt.HasGrid()) return false;

        // Once the lattice matches, each sparse tile maps directly to its own
        // disjoint cells. Avoid a hash lookup per cell of the enclosing island.
        constexpr uint32_t side = TerrainSculptLayer::tile_cells;
        const bool sync_heights = m_height_data.size() == m_positions.size();
        bool changed = false;
        for (const auto& [key, tile] : m_sculpt.GetTiles())
        {
            if (tile.tx < 0 || tile.tz < 0 || tile.delta.size() != side * side) continue;
            const uint64_t x0 = uint64_t(tile.tx) * side;
            const uint64_t z0 = uint64_t(tile.tz) * side;
            if (x0 >= m_dense_width || z0 >= m_dense_height) continue;
            const uint32_t width = min(side, m_dense_width - static_cast<uint32_t>(x0));
            const uint32_t height = min(side, m_dense_height - static_cast<uint32_t>(z0));
            for (uint32_t z = 0; z < height; ++z)
            {
                const size_t row = static_cast<size_t>(z0 + z) * m_dense_width + static_cast<size_t>(x0);
                for (uint32_t x = 0; x < width; ++x)
                {
                    const float delta = tile.delta[z * side + x];
                    if (delta == 0.0f) continue;
                    m_positions[row + x].y += delta;
                    if (sync_heights) m_height_data[row + x] += delta;
                    changed = true;
                }
            }
        }

        if (changed)
        {
            SP_LOG_INFO("applied sculpt layer, %zu tiles", m_sculpt.GetTileCount());
        }
        return changed;
    }

    void Terrain::ClearSculptInRect(float min_x, float min_z, float max_x, float max_z)
    {
        if (!HasHeightfield() || m_sculpt.IsEmpty())
        {
            return;
        }

        EnsureSculptGrid();

        const TerrainGridMapping mapping = GetGridMapping();
        const int32_t x0 = clamp(static_cast<int32_t>(floorf((min_x + mapping.offset_x) / mapping.scale_x)), 0, static_cast<int32_t>(m_dense_width) - 1);
        const int32_t z0 = clamp(static_cast<int32_t>(floorf((min_z + mapping.offset_z) / mapping.scale_z)), 0, static_cast<int32_t>(m_dense_height) - 1);
        const int32_t x1 = clamp(static_cast<int32_t>(ceilf((max_x + mapping.offset_x) / mapping.scale_x)), 0, static_cast<int32_t>(m_dense_width) - 1);
        const int32_t z1 = clamp(static_cast<int32_t>(ceilf((max_z + mapping.offset_z) / mapping.scale_z)), 0, static_cast<int32_t>(m_dense_height) - 1);
        if (x1 < x0 || z1 < z0)
        {
            return;
        }

        // the seed is ground plus sculpt, take the sculpt back out of both
        const bool seed_ok = m_positions_seed.size() == m_positions.size();
        bool changed       = false;
        for (int32_t z = z0; z <= z1; z++)
        {
            const size_t row = static_cast<size_t>(z) * m_dense_width;
            for (int32_t x = x0; x <= x1; x++)
            {
                const float delta = m_sculpt.GetCell(x, z);
                if (delta == 0.0f)
                {
                    continue;
                }

                const size_t index = row + static_cast<size_t>(x);
                m_positions[index].y -= delta;
                if (seed_ok)
                {
                    m_positions_seed[index].y -= delta;
                }
                changed = true;
            }
        }

        const float rect_min_x = static_cast<float>(x0) * mapping.scale_x - mapping.offset_x;
        const float rect_min_z = static_cast<float>(z0) * mapping.scale_z - mapping.offset_z;
        const float rect_max_x = static_cast<float>(x1) * mapping.scale_x - mapping.offset_x;
        const float rect_max_z = static_cast<float>(z1) * mapping.scale_z - mapping.offset_z;
        m_sculpt_snapshot.reset();
        m_sculpt.ClearRect(rect_min_x, rect_min_z, rect_max_x, rect_max_z);
        if (!changed)
        {
            return;
        }

        // pads that overlap the rect were flattened over the sculpt, repaint them from the fresh seed
        // the rect is local, the pads are world, compare in world space
        float world_min_x = rect_min_x;
        float world_min_z = rect_min_z;
        float world_max_x = rect_max_x;
        float world_max_z = rect_max_z;
        if (Entity* entity = GetEntity())
        {
            const Matrix& matrix = entity->GetMatrix();
            const Vector3 corners[4] = {
                matrix * Vector3(rect_min_x, 0.0f, rect_min_z),
                matrix * Vector3(rect_max_x, 0.0f, rect_min_z),
                matrix * Vector3(rect_min_x, 0.0f, rect_max_z),
                matrix * Vector3(rect_max_x, 0.0f, rect_max_z)
            };
            world_min_x = world_max_x = corners[0].x;
            world_min_z = world_max_z = corners[0].z;
            for (const Vector3& corner : corners)
            {
                world_min_x = min(world_min_x, corner.x);
                world_max_x = max(world_max_x, corner.x);
                world_min_z = min(world_min_z, corner.z);
                world_max_z = max(world_max_z, corner.z);
            }
        }

        auto repaint = [&](const TerrainPlatform& pad)
        {
            float pad_min_x = 0.0f;
            float pad_min_z = 0.0f;
            float pad_max_x = 0.0f;
            float pad_max_z = 0.0f;
            obb_write_aabb(pad.center_x, pad.center_z, pad.half_x + pad.margin, pad.half_z + pad.margin, pad.yaw, pad_min_x, pad_min_z, pad_max_x, pad_max_z);
            if (pad_max_x < world_min_x || pad_min_x > world_max_x || pad_max_z < world_min_z || pad_min_z > world_max_z)
            {
                return;
            }

            PaintPadFromSeed(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, pad.height, pad.margin, false);
        };
        for (const TerrainPlatform& pad : m_platforms)
        {
            repaint(pad);
        }
        if (m_live_pad_active)
        {
            repaint(m_live_pad);
        }

        MarkHeightsDirty(x0, z0, x1, z1);
        FlushHeightEdits(true);
    }

    void Terrain::ClearSculptLayer()
    {
        m_sculpt_snapshot.reset();
        float min_x = 0.0f;
        float min_z = 0.0f;
        float max_x = 0.0f;
        float max_z = 0.0f;
        if (HasHeightfield() && m_sculpt.GetBounds(min_x, min_z, max_x, max_z))
        {
            ClearSculptInRect(min_x, min_z, max_x, max_z);
        }

        m_sculpt.Clear();
    }

    std::shared_ptr<const TerrainSculptLayer> Terrain::GetSculptSnapshot() const
    {
        if (!m_sculpt_snapshot) m_sculpt_snapshot = std::make_shared<TerrainSculptLayer>(m_sculpt);
        return m_sculpt_snapshot;
    }

    void Terrain::RestoreSculptLayer(const TerrainSculptLayer& layer)
    {
        m_sculpt_snapshot.reset();
        if (!HasHeightfield()) { m_sculpt = layer; return; }
        float min_x = 0, min_z = 0, max_x = 0, max_z = 0;
        float next_min_x = 0, next_min_z = 0, next_max_x = 0, next_max_z = 0;
        const bool previous = m_sculpt.GetBounds(min_x, min_z, max_x, max_z);
        const bool next = layer.GetBounds(next_min_x, next_min_z, next_max_x, next_max_z);
        if (!previous && !next) { m_sculpt = layer; return; }
        if (!previous) { min_x = next_min_x; min_z = next_min_z; max_x = next_max_x; max_z = next_max_z; }
        else if (next)
        {
            min_x = min(min_x, next_min_x); min_z = min(min_z, next_min_z);
            max_x = max(max_x, next_max_x); max_z = max(max_z, next_max_z);
        }
        const auto mapping = GetGridMapping();
        const int32_t x0 = clamp(static_cast<int32_t>(floorf((min_x + mapping.offset_x) / mapping.scale_x)), 0, static_cast<int32_t>(m_dense_width) - 1);
        const int32_t z0 = clamp(static_cast<int32_t>(floorf((min_z + mapping.offset_z) / mapping.scale_z)), 0, static_cast<int32_t>(m_dense_height) - 1);
        const int32_t x1 = clamp(static_cast<int32_t>(ceilf((max_x + mapping.offset_x) / mapping.scale_x)), 0, static_cast<int32_t>(m_dense_width) - 1);
        const int32_t z1 = clamp(static_cast<int32_t>(ceilf((max_z + mapping.offset_z) / mapping.scale_z)), 0, static_cast<int32_t>(m_dense_height) - 1);
        const bool seed_ok = m_positions_seed.size() == m_positions.size();
        for (int32_t z = z0; z <= z1; ++z)
            for (int32_t x = x0; x <= x1; ++x)
            {
                const float delta = layer.GetCell(x, z) - m_sculpt.GetCell(x, z);
                if (delta == 0.0f) continue;
                const size_t index = static_cast<size_t>(z) * m_dense_width + x;
                if (seed_ok) { m_positions_seed[index].y += delta; m_positions[index].y = m_positions_seed[index].y; }
                else m_positions[index].y += delta;
            }
        m_sculpt = layer;
        for (const auto& pad : m_platforms)
            PaintPadFromSeed(pad.center_x, pad.center_z, pad.half_x, pad.half_z, pad.yaw, pad.height, pad.margin, false);
        if (m_live_pad_active)
            PaintPadFromSeed(m_live_pad.center_x, m_live_pad.center_z, m_live_pad.half_x, m_live_pad.half_z, m_live_pad.yaw, m_live_pad.height, m_live_pad.margin, false);
        MarkHeightsDirty(x0, z0, x1, z1);
        MarkSplineHeightCarvesDirty();
        FlushHeightEdits(true);
        FlushPendingProps();
    }

    void Terrain::SaveSculptLayer(const string& directory) const
    {
        CreateSculptSaveTask(directory)();
    }

    function<void()> Terrain::CreateSculptSaveTask(const string& directory) const
    {
        string path = directory;
        replace(path.begin(), path.end(), '\\', '/');
        if (!path.empty() && path.back() != '/')
        {
            path += '/';
        }
        path += "terrain/";
        FileSystem::CreateDirectory_(path);
        path += terrain_sculpt_file_name;

        return [path, m_sculpt = m_sculpt]
        {
            // an empty layer removes the file so a cleared sculpt does not come back on the next load
            if (m_sculpt.IsEmpty())
            {
                if (FileSystem::Exists(path))
                {
                    if (!FileSystem::Delete(path)) throw runtime_error("Failed to clear sculpt: " + path);
                }
                return;
            }

            if (!m_sculpt.SaveToFile(path))
            {
                throw runtime_error("Failed to save sculpt: " + path);
            }

            SP_LOG_INFO("saved sculpt layer: %zu tiles, %.1f kb", m_sculpt.GetTileCount(), static_cast<float>(m_sculpt.GetByteCount()) / 1024.0f);
        };
    }

    // One bit per consecutive block of triangles. The CPU keeps its original ranges,
    // while scatter can skip entire blocks using a bitset per tile.
    static uint32_t road_mask_records(uint32_t count)
    {
        // Match on_road. Dense junctions need more than one word per tile,
        // otherwise unrelated triangles in the same block cover the whole cell.
        return count > 512 ? 64 * ((count + 127) / 128) : 16;
    }

    static float road_projection_guard(const Vector4& mapping)
    {
        return 32.0f * numeric_limits<float>::epsilon() *
            max({1.0f, abs(mapping.x), abs(mapping.y), 1.0f / mapping.z, 1.0f / mapping.w});
    }

    // Bound the shader's three signed edges over a tile, including its edge tolerance
    // and projection roundoff. Thin triangles can pass the test in either winding.
    static bool road_overlaps_tile(const Vector4& ab, const Vector4& c, float px, float pz, float half_x, float half_z)
    {
        bool positive = true, negative = true;
        auto edge = [&](float ax, float az, float bx, float bz)
        {
            const float ex = bx - ax, ez = bz - az;
            const float value = ex * (pz - az) - ez * (px - ax);
            const float bound = abs(ex) * half_z + abs(ez) * half_x + 1e-4f;
            positive &= value >= -bound;
            negative &= value <=  bound;
        };
        edge(ab.x, ab.y, ab.z, ab.w);
        edge(ab.z, ab.w, c.x, c.y);
        edge(c.x, c.y, ab.x, ab.y);
        return positive || negative;
    }

    static void build_road_masks(vector<Vector4>& data, const Vector4& mapping, uint32_t width)
    {
        struct Cell { uint32_t index, offset; };
        vector<Cell> occupied;
        size_t size = data.size();
        for (uint32_t i = 0; i < width * width; ++i)
        {
            const uint32_t count = static_cast<uint32_t>(data[2 + i].y);
            if (count <= 8) continue;
            const size_t offset = size;
            size += road_mask_records(count);
            // Header offsets are floats. Every one is even, so they stay exact up to 2^25.
            // Past that only the linear test is left, which makes scatter crawl everywhere.
            if (size > (1u << 25))
            {
                SP_LOG_WARNING("Road exclusions outgrew their tile masks, grass placement will be very slow");
                return;
            }
            occupied.push_back({ i, static_cast<uint32_t>(offset) });
        }
        if (occupied.empty()) return;
        data.resize(size);
        const float guard = road_projection_guard(mapping);
        ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
        {
            vector<uint32_t> masks;
            for (uint32_t k = first; k < last; ++k)
            {
                const auto [cell, offset] = occupied[k];
                Vector4& range = data[2 + cell];
                const uint32_t count = static_cast<uint32_t>(range.y);
                const uint32_t side = count > 512 ? 16 : 8;
                const uint32_t block = count > 512 ? 4 : (count + 31) / 32;
                const uint32_t words = (count + block * 32 - 1) / (block * 32);
                const float dx = 1.0f / (mapping.z * width * side);
                const float dz = 1.0f / (mapping.w * width * side);
                const float x0 = mapping.x + (cell % width) * side * dx;
                const float z0 = mapping.y + (cell / width) * side * dz;
                masks.assign(words * side * side, 0);
                for (uint32_t i = 0; i < count; ++i)
                {
                    const Vector4& ab = data[static_cast<uint32_t>(range.x) + i * 2];
                    const Vector4& c  = data[static_cast<uint32_t>(range.x) + i * 2 + 1];
                    const uint32_t bit = 1u << ((i / block) % 32);
                    for (uint32_t z = 0; z < side; ++z)
                    for (uint32_t x = 0; x < side; ++x)
                    {
                        uint32_t& mask = masks[(z * side + x) * words + (i / block) / 32];
                        if (mask & bit) continue;
                        const float px = x0 + (x + 0.5f) * dx;
                        const float pz = z0 + (z + 0.5f) * dz;
                        if (road_overlaps_tile(ab, c, px, pz, 0.5f * dx + guard, 0.5f * dz + guard))
                            mask |= bit;
                    }
                }
                range.z = static_cast<float>(offset);
                range.w = static_cast<float>(block);
                memcpy(data.data() + offset, masks.data(), masks.size() * sizeof(uint32_t));
            }
        }, static_cast<uint32_t>(occupied.size()));
    }

    static bool valid_road_exclusions(const vector<Vector4>& cached)
    {
        constexpr uint32_t grid_size = road_grid_size;
        bool hit = cached.size() >= 2 + grid_size * grid_size &&
            cached[0].z > 0.0f && cached[0].w > 0.0f && cached[1].x == grid_size && cached[1].y == grid_size;
        for (uint32_t i = 0; hit && i < grid_size * grid_size; ++i)
        {
            const Vector4& range = cached[2 + i];
            hit = std::isfinite(range.x) && std::isfinite(range.y) && range.x >= 2 + grid_size * grid_size &&
                range.y >= 0 && double(range.x) + double(range.y) * 2 <= double(cached.size()) &&
                (range.z == 0 || (range.z > 0 && double(range.z) + road_mask_records(static_cast<uint32_t>(range.y)) <= double(cached.size()) &&
                    range.w == (range.y > 512 ? 4u : (static_cast<uint32_t>(range.y) + 31) / 32)));
        }
        return hit;
    }

    void Terrain::RefreshSplinePropCarves()
    {
        // The biome map is far too coarse to represent a narrow road. Build a
        // spatial index of the rendered footprint, shared by CPU and GPU scatter.
        constexpr uint32_t grid_size = road_grid_size;
        const Vector4 mapping = GetMappingWorld();
        if (mapping.z <= 0.0f || mapping.w <= 0.0f) return;
        const Stopwatch timer;
        generated_cache::Hash hash;
        hash.Add(uint32_t(7)); hash.Add(grid_size); hash.Add(mapping);
        if (m_river_network)
        {
            hash.Add(m_river_network->GetHash());
        }
        vector<Entity*> roads;
        for (Entity* entity : World::GetEntities())
        {
            if (!entity || !entity->GetActive()) continue;
            Spline* spline = entity->GetComponent<Spline>();
            const bool road = spline && spline->GetMeshEnabled() && spline->GetProfile() == SplineProfile::Road;
            // A tagged foundation blocks scatter under buildings without carving the terrain height.
            if (!road && !entity->HasTag("terrain_no_scatter")) continue;
            for (Entity* part : {entity, road ? entity->GetChildByName("spline_sidewalk") : nullptr,
                                        road ? entity->GetChildByName("spline_road_shoulder") : nullptr})
            {
                if (!part || !part->GetActive()) continue;
                Render* render = part->GetComponent<Render>();
                Mesh* mesh = render ? render->GetMesh() : nullptr;
                if (!mesh || render->GetSubMeshIndex() >= mesh->GetSubMeshCount()) continue;
                const SubMesh& sub = mesh->GetSubMesh(render->GetSubMeshIndex());
                if (sub.root.index_count == 0) continue;
                roads.push_back(part);
            }
        }

        auto fingerprint = [&](bool bulk)
        {
            generated_cache::Hash digest = hash;
            auto append = [&](const void* p, size_t size)
            {
                if (bulk) digest.Add(generated_cache::HashBytes(p, size));
                else digest.Bytes(p, size);
            };
            for (Entity* part : roads)
            {
                Render* render = part->GetComponent<Render>();
                Mesh* mesh = render->GetMesh();
                const SubMesh& sub = mesh->GetSubMesh(render->GetSubMeshIndex());
                const GeometryRange& root = sub.root;
                digest.Add(part->GetMatrix());
                digest.Add(uint32_t(part->HasTag("terrain_lawn")));
                digest.Add(root.vertex_count); digest.Add(root.index_count);
                append(mesh->GetVertices().data() + root.vertex_offset, size_t(root.vertex_count) * sizeof(RHI_Vertex_PosTexNorTan));
                append(mesh->GetIndices().data() + root.index_offset, size_t(root.index_count) * sizeof(uint32_t));
                for (const auto& cluster : sub.clusters)
                    if (!cluster.refinements.empty()) digest.Add(cluster.refinements.front().page->checksum);
            }
            return digest.value;
        };
        const uint64_t input = m_preload ? fingerprint(true) : 0;
        hash.value = input && input == m_preload->previous.exclusions.input ? m_preload->previous.exclusions.key : fingerprint(false);
        if (m_preload) m_preload->current.exclusions = {input, hash.value};
        if (!m_road_exclusions.empty() && m_road_exclusions_hash == hash.value)
        {
            return;
        }
        const auto cache_path = generated_cache::Path(World::GetResourceDirectory(), "road_exclusions", hash.value);
        vector<Vector4> cached;
        if (m_preload && hash.value == m_preload->previous.exclusions.key)
        {
            if (m_preload->ready.valid()) m_preload->ready.get();
            cached = move(m_preload->reads->exclusions);
        }
        // a window packed in the background reads the list that is about to be replaced
        unique_lock<mutex> window_lock(m_road_window_mutex);
        FinishRoadWindow();
        bool hit = !cached.empty();
        if (!hit)
            hit = generated_cache::Load(cache_path, hash.value, cached) && valid_road_exclusions(cached);
        hit = hit && cached[0] == mapping;
        if (hit)
        {
            m_road_exclusions = move(cached);
        }
        else
        {
            vector<vector<Vector4>> cells(grid_size * grid_size);
            auto cell_x = [&](float x) { return clamp(static_cast<int>((x - mapping.x) * mapping.z * grid_size), 0, static_cast<int>(grid_size) - 1); };
            auto cell_z = [&](float z) { return clamp(static_cast<int>((z - mapping.y) * mapping.w * grid_size), 0, static_cast<int>(grid_size) - 1); };
            auto add_render = [&](Entity* entity)
            {
                if (!entity || !entity->GetActive()) return;
                Render* render = entity->GetComponent<Render>();
                Mesh* mesh = render ? render->GetMesh() : nullptr;
                if (!mesh || render->GetSubMeshIndex() >= mesh->GetSubMeshCount()) return;
                const SubMesh& sub = mesh->GetSubMesh(render->GetSubMeshIndex());
                if (sub.root.index_count == 0) return;
                vector<RHI_Vertex_PosTexNorTan> vertices;
                vector<uint32_t> indices;
                if (!mesh->ReadGeometry(render->GetSubMeshIndex(), &indices, &vertices)) return;
                const Matrix& world = entity->GetMatrix();
                const bool shoulder = entity->GetObjectName() == "spline_road_shoulder" && entity->GetParent() &&
                    entity->GetParent()->GetComponent<Spline>();
                // A graded field, such as an airfield. Grass grows all over it, trees and rocks stay off.
                const bool lawn = entity->HasTag("terrain_lawn");
                for (size_t i = 0; i + 2 < indices.size(); i += 3)
                {
                    const Vector3 a = world * vertices[indices[i]].get_position();
                    const Vector3 b = world * vertices[indices[i + 1]].get_position();
                    const Vector3 c = world * vertices[indices[i + 2]].get_position();
                    const float area = (b.x - a.x) * (c.z - a.z) - (b.z - a.z) * (c.x - a.x);
                    if (fabsf(area) < 1e-6f) continue; // vertical curb faces have no footprint
                    Vector4 third(c.x, c.z, 0.0f, 0.0f);
                    if ((shoulder || lawn) && abs(b.y - a.y) < 5.1f && abs(c.y - a.y) < 5.1f)
                    {
                        // Use the two spare fields of an exclusion triangle. Keep a full precision
                        // height origin, two 10-bit centimetre deltas and three 3-bit bank distances.
                        // Bit 30 keeps the packed float finite and normal even on a flat shoulder.
                        auto bank = [&](size_t k)
                        {
                            if (lawn) return 5u; // short and a little uneven, like mown ground
                            const float metres = abs(vertices[indices[i + k]].get_uv().x) * 2.25f;
                            return static_cast<uint32_t>(min(7.0f, metres * 4.0f + 0.5f));
                        };
                        auto delta = [&](float y) { return static_cast<uint32_t>(lroundf((y - a.y) * 100.0f) + 512); };
                        const uint32_t profile = 0x40000000u | delta(b.y) | (delta(c.y) << 10) |
                            (bank(0) << 20) | (bank(1) << 23) | (bank(2) << 26);
                        third.z = a.y;
                        memcpy(&third.w, &profile, sizeof(profile));
                    }
                    const int x0 = cell_x(min(a.x, min(b.x, c.x))), x1 = cell_x(max(a.x, max(b.x, c.x)));
                    const int z0 = cell_z(min(a.z, min(b.z, c.z))), z1 = cell_z(max(a.z, max(b.z, c.z)));
                    for (int z = z0; z <= z1; ++z)
                    for (int x = x0; x <= x1; ++x)
                    {
                        auto& cell = cells[z * grid_size + x];
                        cell.emplace_back(a.x, a.z, b.x, b.z);
                        cell.push_back(third);
                    }
                }
            };
            for (Entity* entity : roads) add_render(entity);
            if (m_river_network && GetEntity())
            {
                // water and loose stones carry no meadow, the outer half of a bar grows some tufts
                const Matrix& world = GetEntity()->GetMatrix();
                auto add_triangle = [&](const Vector3& a, const Vector3& b, const Vector3& c)
                {
                    const int x0 = cell_x(min(a.x, min(b.x, c.x))), x1 = cell_x(max(a.x, max(b.x, c.x)));
                    const int z0 = cell_z(min(a.z, min(b.z, c.z))), z1 = cell_z(max(a.z, max(b.z, c.z)));
                    for (int z = z0; z <= z1; ++z)
                    {
                        for (int x = x0; x <= x1; ++x)
                        {
                            auto& cell = cells[z * grid_size + x];
                            cell.emplace_back(a.x, a.z, b.x, b.z);
                            cell.emplace_back(c.x, c.z, 0.0f, 0.0f);
                        }
                    }
                };
                for (const RiverNetwork::River& river : m_river_network->GetRivers())
                {
                    Vector3 left, right;
                    for (size_t i = 0; i < river.points.size(); ++i)
                    {
                        const RiverNetwork::Point& point = river.points[i];
                        const Vector2 side = point.Side();
                        const float reach_right = point.radius + 0.6f * RiverNetwork::BarWidth(point, 1.0f);
                        const float reach_left  = point.radius + 0.6f * RiverNetwork::BarWidth(point, -1.0f);
                        const Vector3 next_right = world * (point.position + Vector3(side.x, 0.0f, side.y) * reach_right);
                        const Vector3 next_left  = world * (point.position - Vector3(side.x, 0.0f, side.y) * reach_left);
                        if (i > 0)
                        {
                            add_triangle(left, right, next_left);
                            add_triangle(right, next_right, next_left);
                        }
                        left  = next_left;
                        right = next_right;
                    }
                }
            }
            m_road_exclusions.assign(2 + grid_size * grid_size, Vector4::Zero);
            m_road_exclusions[0] = mapping;
            m_road_exclusions[1] = Vector4(static_cast<float>(grid_size), static_cast<float>(grid_size), 0.0f, 0.0f);
            for (uint32_t i = 0; i < cells.size(); ++i)
            {
                m_road_exclusions[2 + i] = Vector4(static_cast<float>(m_road_exclusions.size()), static_cast<float>(cells[i].size() / 2), 0.0f, 0.0f);
                m_road_exclusions.insert(m_road_exclusions.end(), cells[i].begin(), cells[i].end());
            }
            build_road_masks(m_road_exclusions, mapping, grid_size);
            generated_cache::Save(cache_path, hash.value, m_road_exclusions);
        }
        m_road_exclusions_hash = hash.value;
        SP_LOG_INFO("Road exclusion bake: %s, %.2f ms", hit ? "hit" : "miss (missing/stale/invalid)", timer.GetElapsedTimeMs());
        m_road_exclusion_buffer_dirty = true;
        // Seeds retain the original instances, so removing/narrowing a road restores
        // nearby vegetation instead of making each rebuild progressively emptier.
        window_lock.unlock();
        ApplySplineCarveToProps(mapping.x, mapping.y, mapping.x + 1.0f / mapping.z, mapping.y + 1.0f / mapping.w);
    }

    vector<Terrain::PlatformFootprint> Terrain::GetPlatformFootprints() const
    {
        vector<PlatformFootprint> footprints;
        footprints.reserve(m_platforms.size() + (m_live_pad_active ? 1 : 0));
        const TerrainGridMapping mapping = GetGridMapping();
        const float cell = max(max(mapping.scale_x, mapping.scale_z), 1.0f);
        auto add = [&](const TerrainPlatform& pad)
        {
            float deform_hx = 0.0f;
            float deform_hz = 0.0f;
            pad_deform_extents(pad, cell, deform_hx, deform_hz);
            const float cy = cosf(pad.yaw);
            const float sy = sinf(pad.yaw);
            const float ex = fabsf(cy) * deform_hx + fabsf(sy) * deform_hz;
            const float ez = fabsf(sy) * deform_hx + fabsf(cy) * deform_hz;
            footprints.push_back({
                pad.center_x, pad.center_z,
                pad.half_x, pad.half_z,
                deform_hx, deform_hz,
                cy, sy,
                pad.center_x - ex, pad.center_z - ez,
                pad.center_x + ex, pad.center_z + ez
            });
        };
        if (m_live_pad_active) add(m_live_pad);
        for (const TerrainPlatform& pad : m_platforms) add(pad);
        return footprints;
    }

    void Terrain::ClearPropSeeds()
    {
        m_prop_instance_seed.clear();
        m_prop_entity_seed.clear();
    }

    void Terrain::RecordPropInstanceSeed(uint64_t entity_id, const shared_ptr<const vector<Instance>>& seed)
    {
        if (seed)
            m_prop_instance_seed[entity_id] = seed;
        else
            m_prop_instance_seed.erase(entity_id);
    }

    bool Terrain::IsOnRoad(float world_x, float world_z, float clearance) const
    {
        if (m_river_network && m_entity_ptr)
        {
            // the terrain only ever carries a translation, this runs for millions of plants
            const Vector3& origin = m_entity_ptr->GetMatrix().GetTranslation();
            const float x = world_x - origin.x;
            const float z = world_z - origin.z;
            float ground  = 0.0f;
            if (m_river_network->Reaches(x, z) && m_positions_seed.size() == m_positions.size())
            {
                ground = TerrainSystem::SampleHeight(m_positions_seed, m_dense_width, m_dense_height, x, z, GetGridMapping());
                const RiverNetwork::Shape shape = m_river_network->Evaluate(x, z, ground);
                if (shape.edge < 0.8f + clearance || shape.sediment > 0.6f || fabsf(ground - shape.height) > 0.6f)
                {
                    return true;
                }
            }
        }

        return IsUnderPavement(world_x, world_z, clearance);
    }

    bool Terrain::IsUnderPavement(float world_x, float world_z, float clearance) const
    {
        if (m_road_exclusions.size() < 2) return false;
        if (clearance > 0.0f)
        {
            // Footprint probes can land in neighbouring exclusion cells.
            constexpr float d = 0.70710678f;
            static const Vector2 ring[] = {{1,0}, {d,d}, {0,1}, {-d,d}, {-1,0}, {-d,-d}, {0,-1}, {d,-d}};
            for (const Vector2& dir : ring)
                if (IsUnderPavement(world_x + dir.x * clearance, world_z + dir.y * clearance)) return true;
        }
        const Vector4& mapping = m_road_exclusions[0];
        const float u = (world_x - mapping.x) * mapping.z, v = (world_z - mapping.y) * mapping.w;
        if (u < 0.0f || v < 0.0f || u > 1.0f || v > 1.0f) return false;
        const uint32_t width = static_cast<uint32_t>(m_road_exclusions[1].x);
        const uint32_t height = static_cast<uint32_t>(m_road_exclusions[1].y);
        const float grid_x = u * width, grid_z = v * height;
        const uint32_t x = min(static_cast<uint32_t>(grid_x), width - 1);
        const uint32_t z = min(static_cast<uint32_t>(grid_z), height - 1);
        const Vector4& range = m_road_exclusions[2 + z * width + x];
        const uint32_t count = static_cast<uint32_t>(range.y);
        if (!count) return false;
        const Vector4* triangles = m_road_exclusions.data() + static_cast<uint32_t>(range.x);
        auto overlaps = [&](uint32_t first, uint32_t end)
        {
            for (uint32_t i = first; i < end; ++i)
            {
                const Vector4& ab = triangles[i * 2];
                const Vector4& c = triangles[i * 2 + 1];
                const float e0 = (ab.z - ab.x) * (world_z - ab.y) - (ab.w - ab.y) * (world_x - ab.x);
                const float e1 = (c.x - ab.z) * (world_z - ab.w) - (c.y - ab.w) * (world_x - ab.z);
                const float e2 = (ab.x - c.x) * (world_z - c.y) - (ab.y - c.y) * (world_x - c.x);
                if ((e0 >= -1e-4f && e1 >= -1e-4f && e2 >= -1e-4f) || (e0 <= 1e-4f && e1 <= 1e-4f && e2 <= 1e-4f)) return true;
            }
            return false;
        };
        if (range.z == 0) return overlaps(0, count);

        // build_road_masks includes projection roundoff and both winding tolerances.
        // These are the original CPU blocks, before GPU palette packing splits them.
        const uint32_t side = count > 512 ? 16u : 8u;
        const uint32_t block = static_cast<uint32_t>(range.w);
        const uint32_t words = count > 512 ? (count + 127) / 128 : 1;
        const uint32_t tx = min(static_cast<uint32_t>((grid_x - x) * side), side - 1);
        const uint32_t tz = min(static_cast<uint32_t>((grid_z - z) * side), side - 1);
        const uint32_t start = (tz * side + tx) * words;
        const auto* masks = reinterpret_cast<const uint8_t*>(m_road_exclusions.data() + static_cast<uint32_t>(range.z));
        for (uint32_t w = 0; w < words; ++w)
        {
            uint32_t mask;
            memcpy(&mask, masks + (start + w) * sizeof(mask), sizeof(mask));
            for (; mask; mask &= mask - 1)
            {
                const uint32_t first = (w * 32 + countr_zero(mask)) * block;
                if (overlaps(first, min(first + block, count))) return true;
            }
        }
        return false;
    }

    // Keep the CPU queries and the on-disk bake unchanged. For scatter, share identical
    // pairs of words within each cell (three XZ positions and one shoulder profile per
    // triangle). Bitwise keys preserve every float and the packed shoulder bits.

    // In dense cells even a single 16x16 mask can select thousands of triangles, a paved
    // drive modelled brick by brick stacks hundreds of bevels and undersides per tile.
    // Scatter only asks whether something covers a point, so keep the few triangles that
    // decide it. A tile paved edge to edge needs none, it is flagged as covered instead.
    static constexpr uint32_t road_dense_count   = 1024;
    static constexpr uint32_t road_dense_side    = 64;
    static constexpr uint32_t road_tile_covered  = UINT32_MAX; // grass_placement.hlsl

    struct DenseRoadTiles
    {
        vector<RoadPair> ranges;    // first triangle and count per tile, or road_tile_covered
        vector<uint32_t> triangles; // indices into the cell's original list
    };

    // Convex remainder of a tile, in metres from its centre.
    struct RoadTilePiece
    {
        static constexpr uint32_t capacity = 12;
        array<array<double, 2>, capacity> points;
        uint32_t count = 0;

        void add(const array<double, 2>& point)
        {
            // One past the capacity marks an overflow, the caller then keeps the whole piece.
            if (count < capacity) points[count] = point;
            count = min(count + 1, capacity + 1);
        }

        double area() const
        {
            double sum = 0.0;
            for (uint32_t i = 0; i < count; ++i)
            {
                const auto& a = points[i];
                const auto& b = points[(i + 1) % count];
                sum += a[0] * b[1] - b[0] * a[1];
            }
            return 0.5 * abs(sum);
        }
    };

    static DenseRoadTiles build_dense_road_tiles(const vector<Vector4>& source, uint32_t cell)
    {
        constexpr uint32_t side       = road_dense_side;
        constexpr uint32_t max_pieces = 64;
        constexpr double sliver       = 1e-6; // a square millimetre, seams between bricks are not ground
        const Vector4& mapping = source[0];
        const Vector4& range = source[2 + cell];
        const uint32_t count = static_cast<uint32_t>(range.y);
        const uint32_t parent_side = 16; // build_road_masks
        const uint32_t block = static_cast<uint32_t>(range.w);
        const uint32_t words = (count + block * 32 - 1) / (block * 32);
        const Vector4* triangles = source.data() + static_cast<uint32_t>(range.x);
        const Vector4* masks = source.data() + static_cast<uint32_t>(range.z);
        const uint32_t width = static_cast<uint32_t>(source[1].x);
        const float dx = 1.0f / (mapping.z * width * side);
        const float dz = 1.0f / (mapping.w * source[1].y * side);
        const float x0 = mapping.x + (cell % width) * side * dx;
        const float z0 = mapping.y + (cell / width) * side * dz;
        const float guard = road_projection_guard(mapping);

        // Shoulders and lawns shape the grass instead of removing it, all of them stay.
        vector<double> areas(count);
        vector<uint8_t> opaque(count);
        for (uint32_t i = 0; i < count; ++i)
        {
            const Vector4& ab = triangles[2 * i];
            const Vector4& c  = triangles[2 * i + 1];
            areas[i]  = abs((double(ab.z) - ab.x) * (double(c.y) - ab.y) - (double(ab.w) - ab.y) * (double(c.x) - ab.x));
            opaque[i] = bit_cast<uint32_t>(c.w) == 0;
        }

        DenseRoadTiles tiles;
        tiles.ranges.resize(side * side);
        vector<uint32_t> candidates;
        vector<RoadTilePiece> pieces, remaining;
        for (uint32_t z = 0; z < side; ++z)
        for (uint32_t x = 0; x < side; ++x)
        {
            const float px = x0 + (x + 0.5f) * dx;
            const float pz = z0 + (z + 0.5f) * dz;
            const uint32_t parent = (z * parent_side / side) * parent_side + x * parent_side / side;
            candidates.clear();
            for (uint32_t w = 0; w < words; ++w)
            {
                uint32_t mask;
                memcpy(&mask, reinterpret_cast<const uint8_t*>(masks) + (parent * words + w) * sizeof(mask), sizeof(mask));
                for (; mask; mask &= mask - 1)
                {
                    const uint32_t first = (w * 32 + countr_zero(mask)) * block;
                    for (uint32_t i = first; i < min(first + block, count); ++i)
                    {
                        if (road_overlaps_tile(triangles[2 * i], triangles[2 * i + 1], px, pz, 0.5f * dx + guard, 0.5f * dz + guard))
                            candidates.push_back(i);
                    }
                }
            }

            // Large faces first, the bevels and undersides beneath them then add nothing.
            sort(candidates.begin(), candidates.end(), [&](uint32_t a, uint32_t b)
            {
                if (opaque[a] != opaque[b]) return opaque[a] > opaque[b];
                return !opaque[a] || areas[a] == areas[b] ? a < b : areas[a] > areas[b];
            });

            const uint32_t start = static_cast<uint32_t>(tiles.triangles.size());
            const double half_x = 0.5 * dx, half_z = 0.5 * dz;
            pieces.resize(1);
            pieces[0].count = 0;
            pieces[0].add({-half_x, -half_z});
            pieces[0].add({ half_x, -half_z});
            pieces[0].add({ half_x,  half_z});
            pieces[0].add({-half_x,  half_z});
            for (uint32_t i : candidates)
            {
                if (!opaque[i] || pieces.size() > max_pieces)
                {
                    tiles.triangles.push_back(i);
                    continue;
                }
                const Vector4& ab = triangles[2 * i];
                const Vector4& c  = triangles[2 * i + 1];
                const array<array<double, 2>, 3> corners =
                {{
                    {double(ab.x) - px, double(ab.y) - pz}, {double(ab.z) - px, double(ab.w) - pz}, {double(c.x) - px, double(c.y) - pz}
                }};
                const double winding = (corners[1][0] - corners[0][0]) * (corners[2][1] - corners[0][1]) -
                    (corners[1][1] - corners[0][1]) * (corners[2][0] - corners[0][0]) >= 0.0 ? 1.0 : -1.0;

                // Subtract the triangle from what is left of the tile.
                bool contributes = false;
                remaining.clear();
                for (const RoadTilePiece& piece : pieces)
                {
                    RoadTilePiece inside = piece;
                    const size_t first_outside = remaining.size();
                    bool overflow = false;
                    for (uint32_t e = 0; e < 3 && inside.count >= 3 && !overflow; ++e)
                    {
                        const auto& a = corners[e];
                        const auto& b = corners[(e + 1) % 3];
                        auto distance = [&](const array<double, 2>& p) { return winding * ((b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])); };
                        RoadTilePiece kept, cut;
                        for (uint32_t k = 0; k < inside.count; ++k)
                        {
                            const auto& p = inside.points[k];
                            const auto& q = inside.points[(k + 1) % inside.count];
                            const double dp = distance(p), dq = distance(q);
                            if (dp >= 0.0) kept.add(p);
                            if (dp <= 0.0) cut.add(p);
                            if ((dp > 0.0 && dq < 0.0) || (dp < 0.0 && dq > 0.0))
                            {
                                const double t = dp / (dp - dq);
                                const array<double, 2> crossing = {p[0] + (q[0] - p[0]) * t, p[1] + (q[1] - p[1]) * t};
                                kept.add(crossing);
                                cut.add(crossing);
                            }
                        }
                        overflow = kept.count > RoadTilePiece::capacity || cut.count > RoadTilePiece::capacity;
                        if (overflow) break;
                        if (cut.count >= 3 && cut.area() > sliver) remaining.push_back(cut);
                        inside = kept;
                    }
                    if (!overflow && (inside.count < 3 || inside.area() <= sliver))
                    {
                        remaining.resize(first_outside);
                        remaining.push_back(piece);
                        continue;
                    }
                    contributes = true;
                    if (overflow)
                    {
                        remaining.resize(first_outside);
                        remaining.push_back(piece);
                    }
                }
                if (!contributes) continue;
                tiles.triangles.push_back(i);
                pieces.swap(remaining);
                if (pieces.empty()) break;
            }

            RoadPair& tile = tiles.ranges[z * side + x];
            if (pieces.empty())
            {
                tiles.triangles.resize(start);
                tile = {start, road_tile_covered};
            }
            else
            {
                tile = {start, static_cast<uint32_t>(tiles.triangles.size()) - start};
            }
        }
        return tiles;
    }

    static bool pack_dense_road_tiles(vector<RoadPair>& output, const vector<Vector4>& source, const DenseRoadTiles& tiles, uint32_t cell, uint32_t header)
    {
        // The palette follows the header and only holds triangles some tile still refers to.
        const Vector4* triangles = source.data() + static_cast<uint32_t>(source[2 + cell].x);
        const uint32_t count = static_cast<uint32_t>(source[2 + cell].y);
        vector<array<uint16_t, 4>> packed(count);
        vector<uint8_t> seen(count);
        unordered_map<uint64_t, uint32_t> palette;
        for (uint32_t i : tiles.triangles)
        {
            if (seen[i]) continue;
            seen[i] = 1;
            RoadPair pairs[4];
            memcpy(pairs, triangles + i * 2, sizeof(pairs));
            for (uint32_t k = 0; k < 4; ++k)
            {
                const auto [entry, added] = palette.try_emplace((uint64_t(pairs[k][0]) << 32) | pairs[k][1], static_cast<uint32_t>(palette.size()));
                if (added) output.push_back(pairs[k]);
                if (entry->second > UINT16_MAX)
                {
                    output.resize(header + 2);
                    return false;
                }
                packed[i][k] = static_cast<uint16_t>(entry->second);
            }
        }

        const uint32_t table = static_cast<uint32_t>(output.size());
        const uint32_t first = table + static_cast<uint32_t>(tiles.ranges.size());
        for (const RoadPair& tile : tiles.ranges) output.push_back({first + tile[0], tile[1]});
        for (uint32_t i : tiles.triangles)
        {
            RoadPair reference;
            memcpy(reference.data(), packed[i].data(), sizeof(reference));
            output.push_back(reference);
        }
        output[header] = {table, count};
        output[header + 1] = {0, 3}; // 64x64 tile ranges of four 16-bit palette indices
        return true;
    }

    // A single bit in a baked 8x8 tile can select sixteen triangles. Split
    // those blocks into pairs at upload, retaining the original triangle order.
    static void pack_road_pairs(vector<RoadPair>& output, const vector<Vector4>& source, uint32_t cell)
    {
        const Vector4& mapping = source[0];
        const Vector4& range = source[2 + cell];
        const uint32_t width = static_cast<uint32_t>(source[1].x);
        const uint32_t count = static_cast<uint32_t>(range.y);
        const uint32_t words = (count + 63) / 64;
        const uint32_t block = (count + 31) / 32;
        const float dx = 1.0f / (mapping.z * width * 8);
        const float dz = 1.0f / (mapping.w * source[1].y * 8);
        const float x0 = mapping.x + (cell % width) * 8 * dx;
        const float z0 = mapping.y + (cell / width) * 8 * dz;
        const float guard = road_projection_guard(mapping);
        const Vector4* triangles = source.data() + static_cast<uint32_t>(range.x);
        uint32_t masks[64];
        memcpy(masks, source.data() + static_cast<uint32_t>(range.z), sizeof(masks));
        const size_t base = output.size();
        output.resize(base + 32 * words);
        for (uint32_t i = 0; i < count; ++i)
        {
            const Vector4& ab = triangles[2 * i];
            const Vector4& c = triangles[2 * i + 1];
            const float left = min({ab.x, ab.z, c.x}), right = max({ab.x, ab.z, c.x});
            const float low  = min({ab.y, ab.w, c.y}), high  = max({ab.y, ab.w, c.y});
            const float sx = right - left, sz = high - low;

            // The shader accepts either winding with a signed-edge tolerance.
            // Bound rounding over the whole cell. For a nondegenerate triangle,
            // each barycentric weight can be at most tolerance / area below zero.
            const float rx = max(abs(x0 - right), abs(x0 + 8 * dx - left)) + guard;
            const float rz = max(abs(z0 - high), abs(z0 + 8 * dz - low)) + guard;
            const float tolerance = 1e-4f + 16 * numeric_limits<float>::epsilon() * (sx * rz + sz * rx);
            const double area = abs((double(ab.z) - ab.x) * (double(c.y) - ab.y) - (double(ab.w) - ab.y) * (double(c.x) - ab.x));
            const bool bounded = area > 3 * tolerance;
            const float margin = bounded ? static_cast<float>(2 * tolerance / area) : 0.0f;
            const float half_x = 0.5f * dx + guard;
            const float half_z = 0.5f * dz + guard;
            for (uint32_t z = 0; z < 8; ++z)
            {
                const float pz = z0 + (z + 0.5f) * dz;
                if (bounded && (pz < low - margin * sz - half_z || pz > high + margin * sz + half_z)) continue;
                for (uint32_t x = 0; x < 8; ++x)
                {
                    const uint32_t tile = z * 8 + x;
                    if (!(masks[tile] & (1u << (i / block)))) continue;
                    const float px = x0 + (x + 0.5f) * dx;
                    if (bounded && (px < left - margin * sx - half_x || px > right + margin * sx + half_x)) continue;
                    if (!road_overlaps_tile(ab, c, px, pz, half_x, half_z)) continue;
                    const uint32_t word = tile * words + i / 64;
                    output[base + word / 2][word & 1u] |= 1u << ((i / 2) & 31u);
                }
            }
        }
    }

    // Packs a rectangle of cells as a grid of its own, scatter only ever looks around the camera.
    static vector<RoadPair> pack_road_exclusions(const vector<Vector4>& source, const array<uint32_t, 4>& window)
    {
        if (source.size() < 2 || !window[2] || !window[3]) return vector<RoadPair>(3);

        // grass_placement.hlsl: mapping, grid dimensions, one offset per cell.
        const uint32_t grid_width  = static_cast<uint32_t>(source[1].x);
        const uint32_t grid_height = static_cast<uint32_t>(source[1].y);
        const uint32_t width  = window[2];
        const uint32_t height = window[3];
        const auto source_cell = [&](uint32_t cell) { return (window[1] + cell / width) * grid_width + window[0] + cell % width; };
        const Vector4 mapping(
            source[0].x + window[0] / (source[0].z * grid_width), source[0].y + window[1] / (source[0].w * grid_height),
            source[0].z * grid_width / width, source[0].w * grid_height / height);
        vector<RoadPair> output;
        output.resize(3 + (width * height + 1) / 2);
        static_assert(sizeof(Vector4) == 2 * sizeof(RoadPair));
        memcpy(output.data(), &mapping, sizeof(Vector4));
        output[2] = {width, height};

        // The cells are independent and a paved one takes milliseconds.
        vector<uint32_t> dense_cells;
        for (uint32_t cell = 0; cell < width * height; ++cell)
        {
            const Vector4& range = source[2 + source_cell(cell)];
            if (range.y > road_dense_count && range.z != 0) dense_cells.push_back(cell);
        }
        vector<DenseRoadTiles> dense_tiles(dense_cells.size());
        if (!dense_cells.empty())
        {
            atomic<uint32_t> next = 0;
            ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
            {
                for (uint32_t i = next.fetch_add(1); i < dense_cells.size(); i = next.fetch_add(1))
                    dense_tiles[i] = build_dense_road_tiles(source, source_cell(dense_cells[i]));
            }, static_cast<uint32_t>(dense_cells.size()));
        }
        size_t dense_cursor = 0;

        array<uint32_t, 4096> lookup = {};
        vector<RoadPair> palette;
        vector<uint16_t> indices;
        for (uint32_t cell = 0; cell < width * height; ++cell)
        {
            const Vector4& range = source[2 + source_cell(cell)];
            const uint32_t count = static_cast<uint32_t>(range.y);
            if (!count) continue;

            const uint32_t header = static_cast<uint32_t>(output.size());
            output[3 + cell / 2][cell % 2] = header;
            output.resize(header + 2);
            if (dense_cursor < dense_cells.size() && dense_cells[dense_cursor] == cell && pack_dense_road_tiles(output, source, dense_tiles[dense_cursor++], source_cell(cell), header))
                continue;
            const Vector4* triangles = source.data() + static_cast<uint32_t>(range.x);

            // The direct-mapped lookup is just an accelerator. A collision adds a
            // duplicate pair to the palette and never changes a triangle's values.
            palette.clear();
            indices.clear();
            if (count <= 65536 / 4)
            {
                for (uint32_t i = 0; i < count; ++i)
                {
                    RoadPair pairs[4];
                    memcpy(pairs, triangles + i * 2, sizeof(pairs));
                    for (const RoadPair& pair : pairs)
                    {
                        uint32_t& index = lookup[((pair[0] * 0x9e3779b9u) ^ (pair[1] * 0x85ebca6bu)) >> 20];
                        if (index >= palette.size() || palette[index] != pair)
                        {
                            index = static_cast<uint32_t>(palette.size());
                            palette.push_back(pair);
                        }
                        indices.push_back(static_cast<uint16_t>(index));
                    }
                }
            }

            // Each triangle uses one or two index words. Retain raw triangles for
            // oversized cells or where the palette wouldn't save space.
            const uint32_t words = palette.size() <= 256 ? 1u : 2u;
            const uint32_t index_pairs = (count * words + 1) / 2;
            if (palette.empty() || palette.size() + index_pairs >= count * 4)
            {
                output[header] = {header + 2, count};
                output.resize(header + 2 + count * 4);
                memcpy(output.data() + header + 2, triangles, count * 2 * sizeof(Vector4));
            }
            else
            {
                output.insert(output.end(), palette.begin(), palette.end());
                const uint32_t start = static_cast<uint32_t>(output.size());
                output[header] = {start, count};
                output[header + 1][1] = words;
                output.resize(start + index_pairs);
                const uint32_t shift = words == 1 ? 2 : 1;
                for (uint32_t i = 0; i < indices.size(); ++i)
                {
                    const uint32_t word = i >> shift;
                    const uint32_t bit = (i * 8 * words) & 31;
                    output[start + word / 2][word % 2] |= static_cast<uint32_t>(indices[i]) << bit;
                }
            }

            // The tile masks address the original triangle order, including repeats.
            if (range.z != 0)
            {
                const uint32_t start = static_cast<uint32_t>(output.size());
                output[header + 1][0] = start;
                if (count > 64 && count <= 512)
                {
                    pack_road_pairs(output, source, source_cell(cell));
                    continue;
                }
                output.resize(start + 2 * road_mask_records(count));
                memcpy(output.data() + start, source.data() + static_cast<uint32_t>(range.z), road_mask_records(count) * sizeof(Vector4));
            }
        }
        return output;
    }

    void Terrain::FinishRoadWindow()
    {
        if (m_road_window_build.valid()) m_road_window_build.wait();
        m_road_window_build = {};
        m_road_window_data.reset();
    }

    RHI_Buffer* Terrain::GetRoadExclusionBuffer(const Vector3& eye, float radius)
    {
        // The whole network takes hundreds of megabytes and scatter reads a few hundred metres of it. A window follows
        // the camera, the next one is packed by a worker and uploaded in slices before the camera reaches the edge.
        constexpr float window_margin     = 200.0f;
        constexpr float window_prefetch   = 130.0f;
        constexpr size_t upload_per_frame = 2 * 1024 * 1024 / sizeof(RoadPair);
        constexpr uint64_t busy_frames    = 8; // frames in flight may still read a window

        lock_guard<mutex> lock(m_road_window_mutex);
        const uint64_t frame = Renderer::GetFrameNumber();
        if (m_road_exclusion_buffer_dirty)
        {
            FinishRoadWindow();
            for (RoadWindow& window : m_road_windows) window.ready = false;
            m_road_exclusion_buffer_dirty = false;
        }

        // cells within reach of the eye, clamped to the grid
        const bool empty      = m_road_exclusions.size() < 2;
        const Vector4 mapping = empty ? Vector4(0.0f, 0.0f, 1.0f, 1.0f) : m_road_exclusions[0];
        const int grid_x      = empty ? 1 : static_cast<int>(m_road_exclusions[1].x);
        const int grid_z      = empty ? 1 : static_cast<int>(m_road_exclusions[1].y);
        auto reach = [&](float margin)
        {
            const float r = radius + margin;
            auto cell = [](float position, float origin, float scale, int size) { return clamp(static_cast<int>(floorf((position - origin) * scale * size)), 0, size - 1); };
            const int x0 = cell(eye.x - r, mapping.x, mapping.z, grid_x), x1 = cell(eye.x + r, mapping.x, mapping.z, grid_x);
            const int z0 = cell(eye.z - r, mapping.y, mapping.w, grid_z), z1 = cell(eye.z + r, mapping.y, mapping.w, grid_z);
            return array<uint32_t, 4>{ static_cast<uint32_t>(x0), static_cast<uint32_t>(z0), static_cast<uint32_t>(x1 - x0 + 1), static_cast<uint32_t>(z1 - z0 + 1) };
        };
        auto covers = [](const array<uint32_t, 4>& window, const array<uint32_t, 4>& cells)
        {
            return cells[0] >= window[0] && cells[1] >= window[1] && cells[0] + cells[2] <= window[0] + window[2] && cells[1] + cells[3] <= window[1] + window[3];
        };
        auto find = [&](const array<uint32_t, 4>& cells) -> RoadWindow*
        {
            for (RoadWindow& window : m_road_windows)
                if (window.ready && covers(window.cells, cells)) return &window;
            return nullptr;
        };
        // the slot nobody has read for the longest time, its buffer is replaced when it is too small or still in use
        auto claim = [&](size_t count) -> RoadWindow&
        {
            RoadWindow& window = *min_element(m_road_windows.begin(), m_road_windows.end(), [](const RoadWindow& a, const RoadWindow& b) { return a.last_used < b.last_used; });
            window.ready = false;
            if (!window.buffer || window.buffer->GetElementCount() < count || window.last_used + busy_frames > frame)
            {
                window.buffer = make_shared<RHI_Buffer>(RHI_Buffer_Type::Storage, sizeof(RoadPair),
                    static_cast<uint32_t>(count + count / 4), nullptr, false, "terrain_road_exclusions");
            }
            return window;
        };

        // continue the window that is on its way
        if (m_road_window_build.valid() && m_road_window_build.wait_for(chrono::seconds(0)) == future_status::ready)
        {
            const vector<RoadPair>& data = *m_road_window_data;
            if (m_road_window_uploaded == 0)
            {
                RoadWindow& window  = claim(data.size());
                window.cells        = m_road_window_cells;
                window.last_used    = frame; // not up for grabs while it fills
                m_road_window_index = static_cast<uint32_t>(&window - m_road_windows.data());
            }
            RoadWindow& window = m_road_windows[m_road_window_index];
            const size_t count = min(upload_per_frame, data.size() - m_road_window_uploaded);
            RHI_CommandList::UpdateBuffer(window.buffer.get(), m_road_window_uploaded * sizeof(RoadPair), count * sizeof(RoadPair), data.data() + m_road_window_uploaded, false);
            m_road_window_uploaded += count;
            window.last_used = frame;
            if (m_road_window_uploaded == data.size())
            {
                window.ready = true;
                FinishRoadWindow();
            }
        }

        RoadWindow* current = find(reach(window_prefetch));
        if (!current)
        {
            if (!m_road_window_build.valid())
            {
                m_road_window_cells    = reach(window_margin);
                m_road_window_uploaded = 0;
                m_road_window_data     = make_shared<vector<RoadPair>>();
                m_road_window_build    = ThreadPool::AddTask([this, data = m_road_window_data, cells = m_road_window_cells]()
                {
                    *data = pack_road_exclusions(m_road_exclusions, cells);
                });
            }
            current = find(reach(0.0f));
        }
        if (!current)
        {
            // the first frame and jumps across the map can not wait
            FinishRoadWindow();
            const array<uint32_t, 4> cells = reach(window_margin);
            const vector<RoadPair> data    = pack_road_exclusions(m_road_exclusions, cells);
            RoadWindow& window = claim(data.size());
            RHI_CommandList::UpdateBuffer(window.buffer.get(), 0, data.size() * sizeof(RoadPair), data.data(), false);
            window.cells = cells;
            window.ready = true;
            current      = &window;
        }
        current->last_used = frame;
        return current->buffer.get();
    }

    void Terrain::ApplySplineCarveToProps(float min_x, float min_z, float max_x, float max_z)
    {
        if (!m_entity_ptr)
        {
            return;
        }

        if (m_prop_instance_seed.empty() && m_prop_entity_seed.empty())
        {
            SnapshotPropInstances();
        }

        if (m_map_width < 2 || m_map_height < 2)
        {
            return;
        }

        if (m_prop_instance_seed.empty() && m_prop_entity_seed.empty()) return;
        const vector<PlatformFootprint> footprints = GetPlatformFootprints();
        deque<PlatformGrid> grids;

        float local_min_x = min_x;
        float local_min_z = min_z;
        float local_max_x = max_x;
        float local_max_z = max_z;
        if (Entity* entity = GetEntity())
        {
            const Matrix inverse = entity->GetMatrix().Inverted();
            const Vector3 corners[4] =
            {
                inverse * Vector3(min_x, 0.0f, min_z),
                inverse * Vector3(max_x, 0.0f, min_z),
                inverse * Vector3(min_x, 0.0f, max_z),
                inverse * Vector3(max_x, 0.0f, max_z)
            };

            local_min_x = local_max_x = corners[0].x;
            local_min_z = local_max_z = corners[0].z;
            for (int i = 1; i < 4; i++)
            {
                local_min_x = min(local_min_x, corners[i].x);
                local_max_x = max(local_max_x, corners[i].x);
                local_min_z = min(local_min_z, corners[i].z);
                local_max_z = max(local_max_z, corners[i].z);
            }
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const uint32_t n = max(m_tile_count, 1u);
        const float tile_w = max(mapping.extent_x / static_cast<float>(n), 0.001f);
        const float tile_d = max(mapping.extent_z / static_cast<float>(n), 0.001f);
        const int tx0 = max(static_cast<int>(floorf((local_min_x + mapping.offset_x) / tile_w)) - 1, 0);
        const int tz0 = max(static_cast<int>(floorf((local_min_z + mapping.offset_z) / tile_d)) - 1, 0);
        const int tx1 = min(static_cast<int>(floorf((local_max_x + mapping.offset_x) / tile_w)) + 1, static_cast<int>(n) - 1);
        const int tz1 = min(static_cast<int>(floorf((local_max_z + mapping.offset_z) / tile_d)) + 1, static_cast<int>(n) - 1);
        if (tx0 > tx1 || tz0 > tz1)
        {
            return;
        }

        unordered_set<int> dirty_tiles;
        dirty_tiles.reserve(static_cast<size_t>(max(tx1 - tx0 + 1, 1) * max(tz1 - tz0 + 1, 1)));
        for (int tz = tz0; tz <= tz1; tz++)
        {
            for (int tx = tx0; tx <= tx1; tx++)
            {
                dirty_tiles.insert(tz * static_cast<int>(n) + tx);
            }
        }

        struct PropFilter
        {
            Render* render;
            Matrix world;
            shared_ptr<const vector<Instance>> seed;
            const TerrainScatterLayer* surface;
            const PlatformGrid* grid;
            vector<Instance> kept;
        };
        vector<PropFilter> filters;
        function<void(Entity*, bool, const PlatformGrid&)> visit = [&](Entity* entity, bool inside_prop, const PlatformGrid& grid)
        {
            if (!entity)
            {
                return;
            }

            const bool prop = inside_prop || entity->HasTag("terrain_prop");
            if (prop)
            {
                const uint64_t id = entity->GetObjectId();
                if (Render* render = entity->GetComponent<Render>())
                {
                    auto seed = m_prop_instance_seed.find(id);
                    if (seed != m_prop_instance_seed.end())
                    {
                        filters.push_back({render, entity->GetMatrix(), seed->second, SurfacePropLayer(entity), &grid, {}});
                    }
                    else if (entity->GetChildrenCount() == 0)
                    {
                        auto active = m_prop_entity_seed.find(id);
                        Vector3 position = entity->GetPosition();
                        const auto coverage = grid.Query(position);
                        if (coverage == PlatformGrid::Coverage::Blocked || IsOnRoad(position.x, position.z))
                        {
                            entity->SetActive(false);
                        }
                        else
                        {
                            if (active != m_prop_entity_seed.end()) entity->SetActive(active->second);
                            if (coverage == PlatformGrid::Coverage::Ring && SampleHeight(position.x, position.z, position.y))
                                entity->SetPosition(position);
                        }
                    }
                }
            }

            const uint32_t child_count = entity->GetChildrenCount();
            for (uint32_t i = 0; i < child_count; i++)
            {
                visit(entity->GetChildByIndex(i), prop, grid);
            }
        };

        for (Entity* child : m_entity_ptr->GetChildren())
        {
            const int index = ParseTileIndex(child);
            if (index < 0 || dirty_tiles.find(index) == dirty_tiles.end())
            {
                continue;
            }

            if (child->GetChildrenCount() == 0) continue;
            Render* render = child->GetComponent<Render>();
            PlatformGrid& grid = grids.emplace_back();
            grid.Build(render ? render->GetBoundingBox() : BoundingBox(), footprints);
            visit(child, false, grid);
        }

        // Scene lookup and publication stay on the main thread. Workers only
        // read immutable seeds, road footprints and captured transforms.
        const Stopwatch filter_timer;
        const Matrix terrain_inverse = m_entity_ptr->GetMatrix().Inverted();
        if (!filters.empty()) ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
        {
            for (uint32_t i = begin; i < end; ++i)
            {
                PropFilter& filter = filters[i];
                const Vector3 offset = (filter.world * terrain_inverse).GetTranslation();
                const Matrix inverse = filter.world.Inverted();
                filter.kept.reserve(filter.seed->size());
                for (Instance local : *filter.seed)
                {
                    if (filter.grid->KeepInstance(*this, filter.world, inverse, offset, filter.surface, local))
                        filter.kept.push_back(local);
                }
            }
        }, static_cast<uint32_t>(filters.size()));
        const float filter_ms = filter_timer.GetElapsedTimeMs();
        for (PropFilter& filter : filters)
        {
            const auto& current = filter.render->GetSceneData().instances;
            if (current.size() != filter.kept.size() ||
                (!current.empty() && memcmp(current.data(), filter.kept.data(), current.size() * sizeof(Instance)) != 0))
                filter.render->SetInstances(filter.kept);
            // an empty list draws one copy at the tile origin, so a batch without survivors is hidden
            filter.render->GetEntity()->SetActive(!filter.kept.empty());
        }
        SP_LOG_INFO("Vegetation road filtering: %.2f ms, publish %.2f ms", filter_ms, filter_timer.GetElapsedTimeMs() - filter_ms);
    }

    void Terrain::RebuildMeshData(bool update_placement)
    {
        if (m_dense_width < 2 || m_dense_height < 2 || m_positions.empty())
        {
            return;
        }

        m_vertices.resize(m_dense_width * m_dense_height);
        m_indices.resize((m_dense_width - 1) * (m_dense_height - 1) * 6);
        TerrainSystem::GenerateVerticesAndIndices(
            m_vertices,
            m_indices,
            m_positions,
            m_dense_width,
            m_dense_height
        );
        TerrainSystem::GenerateNormals(m_vertices, m_dense_width, m_dense_height);
        geometry_processing::split_grid_into_tiles(
            m_vertices,
            m_dense_width,
            m_dense_height,
            m_tile_count,
            m_tile_vertices,
            m_tile_indices,
            m_tile_offsets
        );

        if (update_placement)
        {
            m_triangle_data.clear();
            for (uint32_t tile_index = 0; tile_index < m_tile_vertices.size(); tile_index++)
            {
                placement::compute_triangle_data(
                    m_tile_vertices,
                    m_tile_indices,
                    tile_index,
                    m_triangle_data
                );
            }
        }
    }

    float Terrain::ResolveSeaLevelLocal() const
    {
        return GetSeaLevelLocal();
    }

    bool Terrain::ApplyShorelineLock()
    {
        if (!HasHeightfield())
        {
            return false;
        }

        return TerrainSystem::ApplyCoastalProfile(
            m_positions,
            m_height_data.empty() ? nullptr : &m_height_data,
            m_dense_width,
            m_dense_height,
            GetGridMapping(),
            ResolveSeaLevelLocal()
        );
    }

    void Terrain::LockShoreline()
    {
        if (!ApplyShorelineLock())
        {
            SP_LOG_INFO("shoreline already locked");
            return;
        }

        RebuildSurface(true);
    }

    bool Terrain::ApplyFlowChannelCarve()
    {
        if (!HasHeightfield())
        {
            return false;
        }

        TerrainChannelCarve params;
        params.sea_level = ResolveSeaLevelLocal();

        return TerrainSystem::CarveFlowChannels(
            m_positions,
            m_height_data.empty() ? nullptr : &m_height_data,
            m_dense_width,
            m_dense_height,
            params
        );
    }

    namespace
    {
        float river_radius(const TerrainFlowPath& path, size_t i)
        {
            if (i == 0) return 0.01f; // close the spring to a point
            const float t = float(i) / float(path.points.size() - 1);
            const float width = lerp(path.width_start, path.width_end, t);
            const Vector3& p = path.points[i];
            const float variation = 0.10f * sinf(p.x * 0.023f + p.z * 0.017f) + 0.07f * sinf(p.z * 0.041f - p.x * 0.027f);
            return width * 0.5f * (1.0f + variation);
        }

        struct RiverSample
        {
            float distance;
            float level;
            float radius;
        };

        // Rasterise only the strip around each reach. Resolve overlaps before
        // changing heights so adjacent segments don't repeatedly cut a bend.
        unordered_map<uint32_t, RiverSample> river_samples(const vector<TerrainFlowPath>& paths,
            const Vector3& lo, const Vector3& hi, uint32_t width, uint32_t height)
        {
            unordered_map<uint32_t, RiverSample> samples;
            const float dx = (hi.x - lo.x) / (width - 1);
            const float dz = (hi.z - lo.z) / (height - 1);
            for (const auto& path : paths)
            {
                for (size_t i = 1; i < path.points.size(); ++i)
                {
                    const Vector3& a = path.points[i - 1];
                    const Vector3& b = path.points[i];
                    const float ra = river_radius(path, i - 1);
                    const float rb = river_radius(path, i);
                    const float reach = max(ra, rb) * 2.2f + max(dx, dz);
                    const int x0 = max(0, int((min(a.x, b.x) - reach - lo.x) / dx));
                    const int z0 = max(0, int((min(a.z, b.z) - reach - lo.z) / dz));
                    const int x1 = min(int(width) - 1, int((max(a.x, b.x) + reach - lo.x) / dx));
                    const int z1 = min(int(height) - 1, int((max(a.z, b.z) + reach - lo.z) / dz));
                    const float vx = b.x - a.x;
                    const float vz = b.z - a.z;
                    const float inv = 1.0f / max(vx * vx + vz * vz, 0.001f);
                    for (int z = z0; z <= z1; ++z)
                    for (int x = x0; x <= x1; ++x)
                    {
                        const float px = lo.x + x * dx - a.x;
                        const float pz = lo.z + z * dz - a.z;
                        const float t = clamp((px * vx + pz * vz) * inv, 0.0f, 1.0f);
                        const float u = px - vx * t;
                        const float v = pz - vz * t;
                        const float distance = sqrtf(u * u + v * v);
                        const uint32_t index = z * width + x;
                        auto it = samples.find(index);
                        if (it == samples.end() || distance < it->second.distance)
                            samples[index] = {distance, lerp(a.y, b.y, t), lerp(ra, rb, t)};
                    }
                }
            }
            return samples;
        }
    }

    void Terrain::PrepareFlowRivers()
    {
        auto& paths = m_rivers;
        paths.clear();
        m_river_ground.clear();
        m_river_cut.clear();
        const float sea_level = ResolveSeaLevelLocal();

        // authored rivers replace the traced ones, they shape the ground without editing the heights
        m_river_network = RiverNetwork::Load(get_terrain_cache_directory() + "rivers.xml", sea_level);
        if (m_river_network)
        {
            return;
        }

        constexpr uint32_t max_paths = 16;
        generated_cache::Hash recipe;
        recipe.Add(uint32_t(2)); // flow tracing policy
        recipe.Add(max_paths);
        recipe.Add(m_dense_width);
        recipe.Add(m_dense_height);
        recipe.Add(sea_level);
        recipe.Add(generated_cache::HashBytes(m_positions.data(), m_positions.size() * sizeof(Vector3)));
        const auto bake = generated_cache::Path(World::GetResourceDirectory(), "river_paths", recipe.value);
        struct River { uint32_t count; float width_start, width_end; };
        vector<River> rivers;
        vector<Vector3> points;
        bool hit = generated_cache::Load(bake, recipe.value, rivers, points) && rivers.size() <= max_paths;
        size_t offset = 0;
        if (hit)
        {
            for (const River& river : rivers)
            {
                if (river.count < 3 || river.count > points.size() - offset)
                {
                    hit = false;
                    break;
                }
                paths.push_back({{points.begin() + offset, points.begin() + offset + river.count}, river.width_start, river.width_end});
                offset += river.count;
            }
            hit = hit && offset == points.size();
        }
        if (!hit)
        {
            TerrainSystem::TraceFlowPaths(paths, m_positions, m_dense_width, m_dense_height, sea_level, max_paths);
            rivers.clear();
            points.clear();
            for (const TerrainFlowPath& path : paths)
            {
                rivers.push_back({static_cast<uint32_t>(path.points.size()), path.width_start, path.width_end});
                points.insert(points.end(), path.points.begin(), path.points.end());
            }
            generated_cache::Save(bake, recipe.value, rivers, points);
        }


        const auto samples = river_samples(paths, m_positions.front(), m_positions.back(), m_dense_width, m_dense_height);
        for (const auto& [index, sample] : samples)
        {
            const float r = sample.distance / sample.radius;
            if (r >= 2.2f) continue;
            const float depth = clamp(sample.radius * 0.12f, 1.0f, 2.8f);
            const float bed = sample.level + depth * (min(r * r, 1.6f) - 1.0f);
            const float t = saturate((r - 1.25f) / 0.95f);
            float& y = m_positions[index].y;
            // Leave the seabed open at the mouth.
            y = lerp(sample.level <= sea_level ? min(bed, y) : bed, y, t * t * (3.0f - 2.0f * t));
            m_height_data[index] = y;
        }
    }

    span<const BoundingBox> Terrain::GetRiverBounds(uint64_t entity_id) const
    {
        const auto it = m_river_bounds.find(entity_id);
        if (it == m_river_bounds.end())
            return {};
        return it->second;
    }

    void Terrain::SpawnFlowRivers()
    {
        Entity* root = GetEntity();
        if (!root || !HasHeightfield() || m_tile_offsets.empty())
        {
            return;
        }

        m_river_bounds.clear();
        // leftover from when rivers sat on the terrain root
        vector<Entity*> root_children = root->GetChildren();
        for (Entity* child : root_children)
        {
            if (child && child->GetObjectName().rfind("river_", 0) == 0)
            {
                World::RemoveEntity(child);
            }
        }

        vector<Entity*> tiles(m_tile_offsets.size(), nullptr);
        for (Entity* child : root->GetChildren())
        {
            const int index = ParseTileIndex(child);
            if (index >= 0 && static_cast<uint32_t>(index) < tiles.size())
            {
                tiles[static_cast<uint32_t>(index)] = child;
            }
        }

        // rivers traced on the previous ground, a rebuild that kept its tiles keeps these too
        for (Entity* tile : tiles)
        {
            if (!tile)
            {
                continue;
            }

            vector<Entity*> tile_children = tile->GetChildren();
            for (Entity* child : tile_children)
            {
                if (child && child->GetObjectName().rfind("river_", 0) == 0)
                {
                    World::RemoveEntity(child);
                }
            }
        }

        struct Ribbon
        {
            vector<Vector3> points;
            vector<float> radii;
        };
        vector<Ribbon> ribbons;
        const bool authored = m_river_network != nullptr;
        if (authored)
        {
            for (const RiverNetwork::River& river : m_river_network->GetRivers())
            {
                Ribbon& ribbon = ribbons.emplace_back();
                for (const RiverNetwork::Point& point : river.points)
                {
                    ribbon.points.push_back(point.position);
                    ribbon.radii.push_back(point.radius);
                }
            }
        }
        else
        {
            for (const TerrainFlowPath& path : m_rivers)
            {
                Ribbon& ribbon = ribbons.emplace_back();
                ribbon.points  = path.points;
                for (size_t i = 0; i < path.points.size(); ++i)
                {
                    ribbon.radii.push_back(river_radius(path, i));
                }
            }
        }
        if (ribbons.empty())
        {
            return;
        }

        shared_ptr<Material> water_material = make_shared<Material>();
        water_material->SetPersistent(false);
        water_material->SetResourceName("river_water" + string(EXTENSION_MATERIAL));
        water_material->SetColor(Color(0.0f, 0.09f, 0.13f, 0.9f));
        water_material->SetProperty(MaterialProperty::Roughness,            0.05f);
        water_material->SetProperty(MaterialProperty::SubsurfaceScattering, 0.3f);
        water_material->SetProperty(MaterialProperty::IsWater,              1.0f);
        water_material->SetProperty(MaterialProperty::IsRiver,              1.0f);
        water_material->SetProperty(MaterialProperty::Ior,                  Material::EnumToIor(MaterialIor::Water));
        water_material->SetProperty(MaterialProperty::CullMode,             static_cast<float>(RHI_CullMode::None));

        for (uint32_t i = 0; i < ribbons.size(); i++)
        {
            const Ribbon& path = ribbons[i];
            if (path.points.size() < 3)
            {
                continue;
            }

            const Vector3 mid = path.points[path.points.size() / 2];
            uint32_t tile_index = 0;
            float best_dist = numeric_limits<float>::max();
            for (uint32_t t = 0; t < m_tile_offsets.size(); t++)
            {
                const float dx = mid.x - m_tile_offsets[t].x;
                const float dz = mid.z - m_tile_offsets[t].z;
                const float dist = dx * dx + dz * dz;
                if (dist < best_dist)
                {
                    best_dist  = dist;
                    tile_index = t;
                }
            }

            Entity* tile = tiles[tile_index];
            if (!tile)
            {
                continue;
            }

            Entity* river = World::CreateEntity();
            river->SetObjectName("river_" + to_string(i));
            river->SetTransient(true);
            river->SetParent(tile);
            river->SetPositionLocal(Vector3::Zero);

            // Tangent follows the current. U is signed distance in bank radii.
            // Wrap downstream metres per segment for half precision.
            vector<RHI_Vertex_PosTexNorTan> vertices;
            vector<uint32_t> indices;
            const Vector3 tile_offset = m_tile_offsets[tile_index];
            float distance = 0.0f;
            // an authored bank wanders around the radius, the water runs level under it and meets it anywhere
            constexpr uint32_t cross_section_size = 5;
            for (size_t j = 1; j < path.points.size(); ++j)
            {
                const float length = Vector3::Distance(path.points[j - 1], path.points[j]);
                const float start = fmodf(distance, 32.0f);
                const uint32_t base = static_cast<uint32_t>(vertices.size());
                for (size_t k : {j - 1, j})
                {
                    const Vector3 tangent = (path.points[min(k + 1, path.points.size() - 1)] - path.points[k ? k - 1 : 0]).Normalized();
                    const Vector3 side = Vector3(tangent.z, 0, -tangent.x).Normalized();
                    const Vector3 normal = Vector3::Cross(tangent, side);
                    const float radius = path.radii[k];
                    const float outer  = authored ? 1.25f + 0.6f / max(radius, 0.1f) : 1.45f;
                    const float cross_section[cross_section_size] = { -outer, -0.94f, 0.0f, 0.94f, outer };
                    for (float u : cross_section)
                    {
                        Vector3 p = path.points[k] - tile_offset + side * (u * radius);
                        // Submerge the skirts inside the banks.
                        if (!authored && fabsf(u) > 1.0f) p.y -= 3.5f;
                        vertices.emplace_back(p, Vector2(u, k == j ? start + length : start), normal, tangent);
                    }
                }
                for (uint32_t n = base; n < base + 4; ++n)
                    indices.insert(indices.end(), {n, n + 5, n + 1, n + 1, n + 5, n + 6});
                distance += length;
            }
            // A single river can cross kilometres of unrelated terrain. Keep
            // local bounds for short stretches before the mesh is reordered.
            auto& bounds = m_river_bounds[river->GetObjectId()];
            constexpr size_t vertices_per_box = 8 * 2 * cross_section_size;
            for (size_t first = 0; first < vertices.size(); first += vertices_per_box)
            {
                const size_t count = min(vertices_per_box, vertices.size() - first);
                bounds.emplace_back(vertices.data() + first, static_cast<uint32_t>(count));
            }
            auto mesh = make_shared<Mesh>();
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale), false);
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessSkipCache), true);
            mesh->AddGeometry(vertices, indices);
            mesh->CreateGpuBuffers();
            Render* render = river->AddComponent<Render>();
            render->SetOwnedMesh(mesh);
            render->SetMaterial(water_material);
            render->SetFlag(RenderFlags::CastsShadows, false);
        }
    }

    vector<Vector2> Terrain::FindRiverBridges(vector<Vector3> road) const
    {
        if (!m_river_network || !m_entity_ptr)
        {
            return {};
        }

        const Vector3 origin = m_entity_ptr->GetMatrix().GetTranslation();
        for (Vector3& point : road)
        {
            point -= origin;
        }
        return m_river_network->FindBridges(road);
    }

    float Terrain::LowerToRiver(float world_x, float world_z, float world_y) const
    {
        if (!m_river_network || !m_entity_ptr)
        {
            return world_y;
        }

        const Vector3 origin = m_entity_ptr->GetMatrix().GetTranslation();
        const float x = world_x - origin.x;
        const float z = world_z - origin.z;
        return m_river_network->Reaches(x, z) ? min(world_y, m_river_network->Evaluate(x, z, world_y - origin.y).height + origin.y) : world_y;
    }

    vector<Vector3> Terrain::CollectRoadsAlongRivers() const
    {
        vector<Vector3> discs;
        if (!m_river_network)
        {
            return discs;
        }

        for (const auto& [id, job] : m_road_carve_jobs)
        {
            for (size_t i = 0; i + 1 < job.points.size(); ++i)
            {
                const Vector3& a      = job.points[i];
                const Vector3& b      = job.points[i + 1];
                const float length    = Vector2::Distance(Vector2(a.x, a.z), Vector2(b.x, b.z));
                const uint32_t pieces = max(static_cast<uint32_t>(ceilf(length / 2.0f)), 1u);
                for (uint32_t k = 0; k < pieces; ++k)
                {
                    const float t = static_cast<float>(k) / static_cast<float>(pieces);
                    const float x = lerp(a.x, b.x, t);
                    const float z = lerp(a.z, b.z, t);
                    if (m_river_network->Reaches(x, z))
                    {
                        discs.emplace_back(x, z, lerp(job.half_widths[i], job.half_widths[i + 1], t) + job.fill_margin);
                    }
                }
            }
        }
        return discs;
    }

    void Terrain::SpawnRiverBridges()
    {
        Entity* root = GetEntity();
        if (!root)
        {
            return;
        }

        const vector<Entity*> children = root->GetChildren();
        for (Entity* child : children)
        {
            if (child && child->GetObjectName().rfind("bridge_river_", 0) == 0)
            {
                World::RemoveEntity(child);
            }
        }

        if (!m_river_network || m_road_carve_jobs.empty())
        {
            return;
        }

        shared_ptr<Material> material;
        if (!m_river_network->GetBridgeMaterial().empty())
        {
            if (shared_ptr<Material> source = ResourceCache::Load<Material>(m_river_network->GetBridgeMaterial()))
            {
                // the stones follow the arches, so the bridge brings its own uv in metres
                material = source->Clone("river_bridge" + string(EXTENSION_MATERIAL));
                material->SetPersistent(false);
                material->SetPropertyRuntime(MaterialProperty::WorldSpaceUv, 0.0f);
                material->SetPropertyRuntime(MaterialProperty::TextureTilingX, 1.0f);
                material->SetPropertyRuntime(MaterialProperty::TextureTilingY, 1.0f);
            }
        }

        uint32_t count = 0;
        const Matrix& to_world = root->GetMatrix();
        for (const auto& [id, job] : m_road_carve_jobs)
        {
            float distance = 0.0f;
            float last     = -numeric_limits<float>::max();
            vector<float> along(job.points.size(), 0.0f);
            for (size_t i = 1; i < job.points.size(); ++i)
            {
                along[i] = along[i - 1] + Vector2::Distance(Vector2(job.points[i].x, job.points[i].z), Vector2(job.points[i - 1].x, job.points[i - 1].z));
            }

            for (size_t i = 0; i + 1 < job.points.size(); ++i)
            {
                RiverNetwork::Crossing crossing;
                const Vector3& a = job.points[i];
                const Vector3& b = job.points[i + 1];
                if (!m_river_network->Reaches((a.x + b.x) * 0.5f, (a.z + b.z) * 0.5f) || !m_river_network->FindCrossing(a, b, crossing))
                {
                    continue;
                }

                const float length = max(along[i + 1] - along[i], 1e-4f);
                distance = along[i] + Vector2::Distance(Vector2(a.x, a.z), crossing.center);
                if (distance - last < 12.0f)
                {
                    continue; // the road brushes the same bend twice
                }
                last = distance;

                auto sample = [&](float s, RiverBridge::Frame& frame)
                {
                    const float target = clamp(s, 0.0f, along.back());
                    const size_t upper = clamp(static_cast<size_t>(upper_bound(along.begin(), along.end(), target) - along.begin()), size_t(1), along.size() - 1);
                    const float t      = clamp((target - along[upper - 1]) / max(along[upper] - along[upper - 1], 1e-4f), 0.0f, 1.0f);
                    frame.position     = job.points[upper - 1] + (job.points[upper] - job.points[upper - 1]) * t;
                    frame.half_width   = lerp(job.half_widths[upper - 1], job.half_widths[upper], t) + job.fill_margin;
                };

                const Vector2 direction = Vector2(b.x - a.x, b.z - a.z) / length;
                const Vector2 across(direction.y, -direction.x);
                const float sine   = max(fabsf(crossing.flow.x * across.x + crossing.flow.y * across.y), 0.5f);
                const float cosine = (crossing.flow.x * direction.x + crossing.flow.y * direction.y) *
                    ((crossing.flow.x * across.x + crossing.flow.y * across.y) < 0.0f ? -1.0f : 1.0f);

                RiverBridge bridge;
                bridge.opening  = (RiverNetwork::OpeningRadius(crossing.radius) + RiverNetwork::abutment_clearance) / sine;
                bridge.skew     = clamp(cosine / sine, -1.0f, 1.0f);
                bridge.level    = crossing.level;
                bridge.bed_drop = job.bed_drop;

                // the road may end at a junction close to the water, the wing walls stop with it
                RiverBridge::Frame middle;
                sample(distance, middle);
                const float wanted = bridge.opening + RiverNetwork::WingLength(middle.position.y - crossing.level) + 0.5f;
                const float reach  = max(min({ wanted, distance, along.back() - distance }), bridge.opening + 2.0f);
                const uint32_t steps = static_cast<uint32_t>(ceilf(2.0f * reach / bridge.step));
                for (uint32_t k = 0; k <= steps; ++k)
                {
                    const float s = distance + (static_cast<float>(k) - static_cast<float>(steps) * 0.5f) * bridge.step;
                    RiverBridge::Frame frame, before, after;
                    sample(s, frame);
                    sample(s - 1.0f, before);
                    sample(s + 1.0f, after);
                    const Vector2 delta(after.position.x - before.position.x, after.position.z - before.position.z);
                    frame.direction = delta.LengthSquared() > 1e-6f ? delta.Normalized() : direction;
                    bridge.frames.push_back(frame);
                }

                // another road that joins here keeps its mouth free of parapets
                vector<pair<const RoadCarveJob*, size_t>> neighbours;
                for (const auto& [other_id, other] : m_road_carve_jobs)
                {
                    for (size_t k = 0; other_id != id && k + 1 < other.points.size(); ++k)
                    {
                        const Vector3& p = other.points[k];
                        if (fabsf(p.x - crossing.center.x) < reach + 30.0f && fabsf(p.z - crossing.center.y) < reach + 30.0f)
                        {
                            neighbours.push_back({ &other, k });
                        }
                    }
                }
                bridge.blocked = [&neighbours](float x, float z)
                {
                    for (const auto& [other, k] : neighbours)
                    {
                        const Vector3& p = other->points[k];
                        const Vector3& q = other->points[k + 1];
                        const float vx = q.x - p.x;
                        const float vz = q.z - p.z;
                        const float t  = clamp(((x - p.x) * vx + (z - p.z) * vz) / max(vx * vx + vz * vz, 1e-4f), 0.0f, 1.0f);
                        const float ox = x - p.x - vx * t;
                        const float oz = z - p.z - vz * t;
                        const float half = lerp(other->half_widths[k], other->half_widths[k + 1], t) + 0.4f;
                        if (ox * ox + oz * oz < half * half)
                        {
                            return true;
                        }
                    }
                    return false;
                };

                RiverBridge::Frame centre;
                sample(distance, centre);
                const Vector3 origin = centre.position;
                Entity* owner        = World::GetEntityById(id);
                SP_LOG_INFO("River crossing: road '%s' at (%.1f, %.2f, %.1f), water %.2f, clearance %.2f m, width %.1f m",
                    owner ? owner->GetObjectName().c_str() : "?", origin.x, (to_world * origin).y, origin.z,
                    (to_world * Vector3(origin.x, crossing.level, origin.z)).y, origin.y - crossing.level, crossing.radius * 2.0f);

                vector<RHI_Vertex_PosTexNorTan> vertices;
                vector<uint32_t> indices;
                if (!bridge.Build(origin, vertices, indices))
                {
                    SP_LOG_WARNING("Road '%s' at (%.1f, %.2f, %.1f) is only %.2f m over the river, too low for a bridge",
                        owner ? owner->GetObjectName().c_str() : "?", origin.x, (to_world * origin).y, origin.z, origin.y - crossing.level);
                    continue;
                }

                Entity* entity = World::CreateEntity();
                entity->SetObjectName("bridge_river_" + to_string(count++));
                entity->SetTransient(true);
                entity->SetParent(root);
                entity->SetPositionLocal(origin);
                auto mesh = make_shared<Mesh>();
                mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
                mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale), false);
                mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessSkipCache), true);
                mesh->AddGeometry(vertices, indices);
                mesh->CreateGpuBuffers();
                Render* render = entity->AddComponent<Render>();
                render->SetOwnedMesh(mesh);
                if (material)
                {
                    render->SetMaterial(material);
                }
                Physics* physics = entity->AddComponent<Physics>();
                physics->SetUseConvexHull(false);
                physics->SetBodyType(BodyType::Mesh);
            }
        }
        SP_LOG_INFO("Built %u river bridges", count);
    }

    void Terrain::MakeIslandShore()
    {
        if (!HasHeightfield())
        {
            SP_LOG_WARNING("no heightfield to turn into an island");
            return;
        }

        // local height at the rim so world y lands at sea level
        const float edge_local = GetSeaLevelLocal();

        // shore must cover at least a couple of grid cells or the slope is invisible
        const TerrainGridMapping mapping = GetGridMapping();
        const float min_shore = max(mapping.scale_x, mapping.scale_z) * 2.0f;
        const float shore = max(m_shore_width, min_shore);

        TerrainSystem::ApplyIslandShore(
            m_positions,
            m_height_data.empty() ? nullptr : &m_height_data,
            m_dense_width,
            m_dense_height,
            mapping,
            shore,
            edge_local
        );

        RebuildSurface(true);
    }

    void Terrain::BakeHeightMapPixels()
    {
        if (m_positions.empty() || m_dense_width == 0 || m_dense_height == 0)
        {
            m_height_gpu_bytes.clear();
            m_height_preview_bytes.clear();
            return;
        }

        const uint32_t sample_count = m_dense_width * m_dense_height;

        m_height_gpu_bytes.resize(static_cast<size_t>(sample_count) * sizeof(float));
        float* heights = reinterpret_cast<float*>(m_height_gpu_bytes.data());
        auto copy_world_y = [this, heights](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                heights[i] = m_positions[i].y;
            }
        };
        ThreadPool::ParallelLoop(copy_world_y, sample_count);

        m_height_bake_min = m_positions[0].y;
        m_height_bake_max = m_positions[0].y;
        float min_x = m_positions[0].x;
        float max_x = m_positions[0].x;
        float min_z = m_positions[0].z;
        float max_z = m_positions[0].z;
        for (const Vector3& position : m_positions)
        {
            m_height_bake_min = min(m_height_bake_min, position.y);
            m_height_bake_max = max(m_height_bake_max, position.y);
            min_x = min(min_x, position.x);
            max_x = max(max_x, position.x);
            min_z = min(min_z, position.z);
            max_z = max(max_z, position.z);
        }

        m_world_mapping = Vector4(
            min_x,
            min_z,
            1.0f / max(max_x - min_x, epsilon),
            1.0f / max(max_z - min_z, epsilon)
        );

        const float height_range = max(m_height_bake_max - m_height_bake_min, epsilon);
        m_height_preview_bytes.resize(static_cast<size_t>(sample_count) * 4);
        uint8_t* pixels = m_height_preview_bytes.data();
        auto copy_heights = [this, pixels, height_range](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                const float t = saturate((m_positions[i].y - m_height_bake_min) / height_range);
                const uint8_t value = static_cast<uint8_t>(t * 255.0f + 0.5f);
                const uint32_t offset = i * 4;
                pixels[offset + 0] = value;
                pixels[offset + 1] = value;
                pixels[offset + 2] = value;
                pixels[offset + 3] = 255;
            }
        };
        ThreadPool::ParallelLoop(copy_heights, sample_count);
    }

    void Terrain::UploadHeightMapTextures()
    {
        if (m_height_gpu_bytes.empty() || m_dense_width == 0 || m_dense_height == 0)
        {
            return;
        }

        {
            ++m_surface_revision;
            vector<RHI_Texture_Slice> slices = to_single_mip_slice(m_height_gpu_bytes);
            m_height_map_gpu_retired = m_height_map_gpu;
            m_height_map_gpu = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D,
                m_dense_width, m_dense_height, 1, 1,
                RHI_Format::R32_Float, RHI_Texture_Srv,
                "terrain_height_gpu", move(slices)
            );
        }

        if (!m_height_preview_bytes.empty())
        {
            vector<RHI_Texture_Slice> slices = to_single_mip_slice(m_height_preview_bytes);
            m_height_map_final_retired = m_height_map_final;
            m_height_map_final = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D,
                m_dense_width, m_dense_height, 1, 1,
                RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Srv,
                "terrain_baked", move(slices)
            );
        }

        m_height_gpu_bytes.clear();
        m_height_preview_bytes.clear();
    }

    void Terrain::BakeHeightMapTexture()
    {
        BakeHeightMapPixels();
        UploadHeightMapTextures();
    }

    bool Terrain::UploadHeightRegion(const TerrainDirtyRect& rect)
    {
        if (!HasHeightfield() || rect.IsEmpty())
        {
            return false;
        }

        // no texture yet, or one from a different grid, the full bake is the only option
        const bool texture_fits =
            m_height_map_gpu &&
            m_height_map_gpu->GetWidth() == m_dense_width &&
            m_height_map_gpu->GetHeight() == m_dense_height &&
            m_height_map_gpu->GetRhiResource() != nullptr;
        if (!texture_fits)
        {
            BakeHeightMapTexture();
            return true;
        }

        const int32_t x0 = clamp(rect.x0, 0, static_cast<int32_t>(m_dense_width) - 1);
        const int32_t x1 = clamp(rect.x1, 0, static_cast<int32_t>(m_dense_width) - 1);
        const int32_t z0 = clamp(rect.z0, 0, static_cast<int32_t>(m_dense_height) - 1);
        const int32_t z1 = clamp(rect.z1, 0, static_cast<int32_t>(m_dense_height) - 1);
        if (x1 < x0 || z1 < z0)
        {
            return false;
        }
        const uint32_t width  = static_cast<uint32_t>(x1 - x0 + 1);
        const uint32_t height = static_cast<uint32_t>(z1 - z0 + 1);

        vector<float> heights(static_cast<size_t>(width) * height);
        for (int32_t z = z0; z <= z1; z++)
        {
            const size_t row = static_cast<size_t>(z) * m_dense_width;
            float* out       = heights.data() + static_cast<size_t>(z - z0) * width;
            for (int32_t x = x0; x <= x1; x++)
            {
                out[x - x0] = m_positions[row + x].y;
            }
        }

        ++m_surface_revision;
        Renderer::QueueTextureRegionUpload(m_height_map_gpu, static_cast<uint32_t>(x0), static_cast<uint32_t>(z0), width, height, heights.data());

        // the imgui preview follows with the range of the last full bake, anything outside it saturates
        const bool preview_fits =
            m_height_map_final &&
            m_height_map_final->GetWidth() == m_dense_width &&
            m_height_map_final->GetHeight() == m_dense_height &&
            m_height_map_final->GetRhiResource() != nullptr;
        if (preview_fits)
        {
            const float range = max(m_height_bake_max - m_height_bake_min, epsilon);
            vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
            for (size_t i = 0; i < heights.size(); i++)
            {
                const float t       = saturate((heights[i] - m_height_bake_min) / range);
                const uint8_t value = static_cast<uint8_t>(t * 255.0f + 0.5f);
                pixels[i * 4 + 0]   = value;
                pixels[i * 4 + 1]   = value;
                pixels[i * 4 + 2]   = value;
                pixels[i * 4 + 3]   = 255;
            }
            Renderer::QueueTextureRegionUpload(m_height_map_final, static_cast<uint32_t>(x0), static_cast<uint32_t>(z0), width, height, pixels.data());
        }

        return false;
    }

    bool Terrain::LoadTerrainMapsFromCache(uint64_t surface_hash)
    {
        ifstream file(get_terrain_maps_cache_path(), ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        uint64_t stored_hash = 0;
        uint32_t width       = 0;
        uint32_t height      = 0;
        file.read(reinterpret_cast<char*>(&stored_hash), sizeof(uint64_t));
        file.read(reinterpret_cast<char*>(&width),  sizeof(uint32_t));
        file.read(reinterpret_cast<char*>(&height), sizeof(uint32_t));

        if (!file || stored_hash != surface_hash || width == 0 || height == 0 || width > 8192 || height > 8192)
        {
            return false;
        }

        const size_t byte_count = static_cast<size_t>(width) * height * 4;
        m_map_a_pixels.resize(byte_count);
        m_map_b_pixels.resize(byte_count);
        m_prop_mask_pixels.resize(byte_count);
        file.read(reinterpret_cast<char*>(m_map_a_pixels.data()), byte_count);
        file.read(reinterpret_cast<char*>(m_map_b_pixels.data()), byte_count);
        file.read(reinterpret_cast<char*>(m_prop_mask_pixels.data()), byte_count);

        if (!file)
        {
            m_map_a_pixels.clear();
            m_map_b_pixels.clear();
            m_prop_mask_pixels.clear();
            return false;
        }

        m_map_width  = width;
        m_map_height = height;
        return true;
    }

    void Terrain::SaveTerrainMapsToCache(uint64_t surface_hash) const
    {
        if (m_map_a_pixels.empty() || m_map_b_pixels.empty() || m_prop_mask_pixels.empty())
        {
            return;
        }

        ofstream file(get_terrain_maps_cache_path(), ios::binary);
        if (!file.is_open())
        {
            return;
        }

        file.write(reinterpret_cast<const char*>(&surface_hash), sizeof(uint64_t));
        file.write(reinterpret_cast<const char*>(&m_map_width),  sizeof(uint32_t));
        file.write(reinterpret_cast<const char*>(&m_map_height), sizeof(uint32_t));
        file.write(reinterpret_cast<const char*>(m_map_a_pixels.data()), m_map_a_pixels.size());
        file.write(reinterpret_cast<const char*>(m_map_b_pixels.data()), m_map_b_pixels.size());
        file.write(reinterpret_cast<const char*>(m_prop_mask_pixels.data()), m_prop_mask_pixels.size());
    }

    void Terrain::BakeTerrainMaps(bool allow_cache)
    {
        if (m_positions.empty() || m_dense_width < 16 || m_dense_height < 16)
        {
            return;
        }

        // world mapping first, the shader needs it even if the analysis itself comes from cache
        {
            float min_x = m_positions[0].x;
            float max_x = m_positions[0].x;
            float min_z = m_positions[0].z;
            float max_z = m_positions[0].z;
            for (const Vector3& position : m_positions)
            {
                min_x = min(min_x, position.x);
                max_x = max(max_x, position.x);
                min_z = min(min_z, position.z);
                max_z = max(max_z, position.z);
            }

            m_world_mapping = Vector4(
                min_x,
                min_z,
                1.0f / max(max_x - min_x, epsilon),
                1.0f / max(max_z - min_z, epsilon)
            );
        }

        // Key the analysis by its actual inputs, including sculpted heights and
        // building pads. The procedural recipe alone cannot identify this surface.
        // Keep live brush updates uncached; their regional repairs own the maps.
        uint64_t surface_hash = ComputeCacheHash();
        generated_cache::Hash analysis_input;
        if (allow_cache && m_preload)
        {
            analysis_input.Add(surface_hash);
            analysis_input.Add(m_dense_width); analysis_input.Add(m_dense_height);
            analysis_input.Add(GetSeaLevelLocal());
            analysis_input.Add(generated_cache::HashBytes(m_positions.data(), m_positions.size() * sizeof(Vector3)));
            if (m_erosion_maps.IsValid(m_positions.size()))
            {
                analysis_input.Add(generated_cache::HashBytes(m_erosion_maps.wear.data(), m_positions.size() * sizeof(float)));
                analysis_input.Add(generated_cache::HashBytes(m_erosion_maps.deposition.data(), m_positions.size() * sizeof(float)));
            }
        }
        if (allow_cache && m_preload && analysis_input.value && m_preload->previous.analysis.input == analysis_input.value)
            surface_hash = m_preload->previous.analysis.key;
        else if (allow_cache)
        {
            auto hash_bytes = [&surface_hash](const void* data, size_t size)
            {
                const uint8_t* bytes = static_cast<const uint8_t*>(data);
                for (size_t i = 0; i < size; ++i)
                {
                    surface_hash = (surface_hash ^ bytes[i]) * 1099511628211ull;
                }
            };
            const uint32_t analysis_cache_version = 2;
            const float sea_level = GetSeaLevelLocal();
            hash_bytes(&analysis_cache_version, sizeof(analysis_cache_version));
            hash_bytes(&m_dense_width, sizeof(m_dense_width));
            hash_bytes(&m_dense_height, sizeof(m_dense_height));
            hash_bytes(&sea_level, sizeof(sea_level));
            hash_bytes(m_positions.data(), m_positions.size() * sizeof(Vector3));
            const bool has_erosion = m_erosion_maps.IsValid(m_positions.size());
            hash_bytes(&has_erosion, sizeof(has_erosion));
            if (has_erosion)
            {
                hash_bytes(m_erosion_maps.wear.data(), m_erosion_maps.wear.size() * sizeof(float));
                hash_bytes(m_erosion_maps.deposition.data(), m_erosion_maps.deposition.size() * sizeof(float));
            }
        }
        if (allow_cache && m_preload) m_preload->current.analysis = {analysis_input.value, surface_hash};
        // the gravel of the authored rivers is painted into the analysis
        if (m_river_network)
        {
            surface_hash = (surface_hash ^ m_river_network->GetHash()) * 1099511628211ull;
        }
        if (!allow_cache || !LoadTerrainMapsFromCache(surface_hash))
        {
            TerrainAnalysisMaps analysis;
            TerrainSystem::ComputeAnalysisMaps(
                analysis,
                m_positions,
                m_dense_width,
                m_dense_height,
                GetSeaLevelLocal(),
                m_erosion_maps.IsValid(m_positions.size()) ? &m_erosion_maps : nullptr
            );

            if (!analysis.IsValid())
            {
                return;
            }

            m_map_width  = analysis.width;
            m_map_height = analysis.height;

            const size_t cell_count = static_cast<size_t>(m_map_width) * m_map_height;
            m_map_a_pixels.resize(cell_count * 4);
            m_map_b_pixels.resize(cell_count * 4);

            auto to_byte = [](float value) { return static_cast<uint8_t>(saturate(value) * 255.0f + 0.5f); };

            auto encode = [&](uint32_t start, uint32_t end)
            {
                for (uint32_t i = start; i < end; i++)
                {
                    const size_t offset = static_cast<size_t>(i) * 4;

                    m_map_a_pixels[offset + 0] = to_byte(analysis.curvature[i]);
                    m_map_a_pixels[offset + 1] = to_byte(analysis.flow[i]);
                    m_map_a_pixels[offset + 2] = to_byte(analysis.occlusion[i]);
                    m_map_a_pixels[offset + 3] = to_byte(analysis.deposition[i]);

                    m_map_b_pixels[offset + 0] = to_byte(analysis.wear[i]);
                    m_map_b_pixels[offset + 1] = to_byte(analysis.insolation[i]);
                    m_map_b_pixels[offset + 2] = 0; // river sediment
                    m_map_b_pixels[offset + 3] = to_byte(analysis.talus[i]);
                }
            };
            ThreadPool::ParallelLoop(encode, static_cast<uint32_t>(cell_count));

            // The analysis grid can be coarser than the bed. Feather the
            // sediment footprint over one texel to keep narrow reaches connected.
            const float texel = (m_positions.back().x - m_positions.front().x) / (m_map_width - 1);
            for (const auto& [index, sample] : river_samples(m_rivers, m_positions.front(), m_positions.back(), m_map_width, m_map_height))
            {
                const float bank = saturate(0.65f + (sample.radius * 1.45f - sample.distance) / texel);
                m_map_b_pixels[index * 4 + 2] = to_byte(bank);
            }
            if (m_river_network)
            {
                for (uint32_t z = 0; z < m_map_height; ++z)
                {
                    for (uint32_t x = 0; x < m_map_width; ++x)
                    {
                        const float lx = m_positions.front().x + static_cast<float>(x) * texel;
                        const float lz = m_positions.front().z + static_cast<float>(z) * texel;
                        if (!m_river_network->Reaches(lx, lz))
                        {
                            continue;
                        }
                        const float edge = m_river_network->Evaluate(lx, lz, 1.0e5f).edge;
                        m_map_b_pixels[(static_cast<size_t>(z) * m_map_width + x) * 4 + 2] = to_byte(saturate(0.55f - (edge - 1.5f) / texel));
                    }
                }
            }

            BakePropMask();
            if (allow_cache)
            {
                SaveTerrainMapsToCache(surface_hash);
            }
        }
        else
        {
            // cached analysis, still rebake the mask so placement tracks the current layer rules
            BakePropMask();
            SP_LOG_INFO("Reused terrain surface analysis cache");
        }

        if (m_map_a_pixels.empty() || m_map_b_pixels.empty())
        {
            return;
        }
    }

    void Terrain::UploadTerrainMaps()
    {
        if (m_map_a_pixels.empty() || m_map_b_pixels.empty() || m_map_width == 0 || m_map_height == 0)
        {
            return;
        }

        ++m_surface_revision;
        m_map_a_retired = m_map_a;
        m_map_b_retired = m_map_b;
        m_prop_mask_retired = m_prop_mask;

        m_map_a = make_shared<RHI_Texture>(
            RHI_Texture_Type::Type2D,
            m_map_width, m_map_height, 1, 1,
            RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Srv,
            "terrain_analysis_a", to_single_mip_slice(m_map_a_pixels)
        );

        m_map_b = make_shared<RHI_Texture>(
            RHI_Texture_Type::Type2D,
            m_map_width, m_map_height, 1, 1,
            RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Srv,
            "terrain_analysis_b", to_single_mip_slice(m_map_b_pixels)
        );

        if (!m_prop_mask_pixels.empty())
        {
            m_prop_mask = make_shared<RHI_Texture>(
                RHI_Texture_Type::Type2D,
                m_map_width, m_map_height, 1, 1,
                RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Srv,
                "terrain_prop_mask", to_single_mip_slice(m_prop_mask_pixels)
            );
            m_prop_mask->PrepareForGpu();
        }
        m_prop_mask_dirty.Clear();

        m_map_a->PrepareForGpu();
        m_map_b->PrepareForGpu();
    }

    void Terrain::DetachTileMeshes()
    {
        if (!m_entity_ptr)
        {
            return;
        }

        // removeentity is deferred to world tick, clear draws now so the renderer
        // cannot touch a mesh that generate is about to free
        for (Entity* child : m_entity_ptr->GetChildren())
        {
            if (!child)
            {
                continue;
            }

            if (child->GetObjectName().rfind("tile_", 0) != 0)
            {
                continue;
            }

            if (Render* render = child->GetComponent<Render>())
            {
                render->ClearMesh();
            }
        }
    }

    void Terrain::ClearTileEntities()
    {
        if (!m_entity_ptr)
        {
            return;
        }

        DetachTileMeshes();

        vector<Entity*> children = m_entity_ptr->GetChildren();
        for (Entity* child : children)
        {
            if (!child)
            {
                continue;
            }

            string name = child->GetObjectName();
            if (name.rfind("tile_", 0) == 0)
            {
                World::RemoveEntity(child);
            }
        }
    }

    void Terrain::RefreshPhysics()
    {
        if (!m_entity_ptr)
        {
            return;
        }

        // the surface itself never carries a body, the tiles do
        m_entity_ptr->RemoveComponent<Physics>();

        if (!HasHeightfield())
        {
            return;
        }

        // one static grid per tile, physx samples the heights directly so there is nothing to cook and
        // the collision matches the rendered mesh exactly, cooked per tile meshes did neither, keeping
        // it per tile is what lets the distance activation drop everything but the tiles around you
        Physics::PrefetchTerrainHeightfields(this);
        for (Entity* child : m_entity_ptr->GetChildren())
        {
            if (ParseTileIndex(child) < 0)
            {
                continue;
            }

            Physics* physics = child->GetComponent<Physics>();
            if (!physics)
            {
                physics = child->AddComponent<Physics>();
            }

            physics->SetStatic(true);
            if (physics->GetBodyType() == BodyType::Heightfield)
            {
                // the type setter is a no op when the type already matches, so the stale grid needs forcing out
                physics->Rebuild();
            }
            else
            {
                physics->SetBodyType(BodyType::Heightfield);
            }
        }
        Physics::ClearPrefetchedHeightfields();
    }

    void Terrain::CreateTileEntities()
    {
        ClearTileEntities();

        if (!m_mesh)
        {
            return;
        }

        const uint32_t tile_count_entities = static_cast<uint32_t>(m_tile_offsets.size());
        for (uint32_t tile_index = 0; tile_index < tile_count_entities; tile_index++)
        {
            Entity* entity = World::CreateEntity();
            entity->SetObjectName("tile_" + to_string(tile_index + 1));
            entity->SetTransient(true);
            entity->SetParent(GetEntity());
            // offsets are terrain local, SetPosition would fight the parent world y
            entity->SetPositionLocal(m_tile_offsets[tile_index]);

            if (Render* render = entity->AddComponent<Render>())
            {
                render->SetMesh(m_mesh.get(), tile_index);
                render->SetFlag(RenderFlags::ResidentRayProxy);
                render->SetMaterial(m_material);
            }
        }
    }

    void Terrain::RebuildSurface(bool update_placement, bool preview)
    {
        if (!HasHeightfield())
        {
            SP_LOG_WARNING("no heightfield to rebuild");
            return;
        }

        // a full rebuild supersedes any region still waiting on a flush
        if (!m_height_dirty.IsEmpty() && m_height_data.size() == m_positions.size())
        {
            TerrainSystem::SyncHeightDataFromPositions(m_height_data, m_positions);
        }
        m_height_dirty.Clear();
        if (!preview)
        {
            m_physics_dirty.Clear();
            m_detail_collision_dirty.Clear();
            m_prop_mask_bake_dirty.Clear();
        }
        if (update_placement)
        {
            m_props_dirty.Clear();
        }

        m_vertices.resize(m_dense_width * m_dense_height);
        m_indices.resize((m_dense_width - 1) * (m_dense_height - 1) * 6);
        TerrainSystem::GenerateVerticesAndIndices(m_vertices, m_indices, m_positions, m_dense_width, m_dense_height);
        TerrainSystem::GenerateNormals(m_vertices, m_dense_width, m_dense_height);

        uint32_t tile_count = max(m_tile_count, 1u);
        geometry_processing::split_grid_into_tiles(
            m_vertices,
            m_dense_width,
            m_dense_height,
            tile_count,
            m_tile_vertices,
            m_tile_indices,
            m_tile_offsets
        );

        if (update_placement)
        {
            m_triangle_data.clear();
            for (uint32_t tile_index = 0; tile_index < m_tile_vertices.size(); tile_index++)
            {
                placement::compute_triangle_data(m_tile_vertices, m_tile_indices, tile_index, m_triangle_data);
            }
        }

        if (!preview)
        {
            BakeHeightMapTexture();
            // a surface rebuild means the heights are no longer the procedural ones the cache describes
            BakeTerrainMaps(false);
            ReapplyPropMaskHoles();
            UploadTerrainMaps();
        }

        m_height_samples = m_dense_width * m_dense_height;
        m_vertex_count   = static_cast<uint32_t>(m_vertices.size());
        m_index_count    = static_cast<uint32_t>(m_indices.size());
        m_triangle_count = m_index_count / 3;
        if (!preview)
        {
            m_area_km2 = TerrainSystem::ComputeSurfaceAreaKm2(m_vertices, m_indices);
        }

        vector<Entity*> existing_tiles(m_tile_offsets.size(), nullptr);
        uint32_t existing_count = 0;
        if (m_entity_ptr)
        {
            for (Entity* child : m_entity_ptr->GetChildren())
            {
                const int index = ParseTileIndex(child);
                if (index >= 0 && static_cast<uint32_t>(index) < existing_tiles.size() && !existing_tiles[index])
                {
                    existing_tiles[index] = child;
                    existing_count++;
                }
            }
        }
        const bool reuse_tiles = existing_count == existing_tiles.size() && !existing_tiles.empty();

        // drop tile draws before freeing the mesh they still reference
        DetachTileMeshes();

        ResourceCache::Remove(m_mesh);
        m_mesh.reset();
        if (!preview)
        {
            // Reuse the terrain_tiles disk cache so flat/sculpted terrains avoid recooking LODs and meshlets every load
            BuildCpuMesh();
            if (m_mesh_pending)
            {
                m_mesh = m_mesh_pending;
                m_mesh_pending.reset();
                m_mesh->CreateGpuBuffers();
            }
        }
        if (!m_mesh)
        {
            m_mesh = make_shared<Mesh>();
            m_mesh->SetObjectName("terrain_mesh");
            m_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
            m_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessPreserveTerrainEdges), true);

            // a committed rebuild gets the same lod chain generate builds, otherwise the terrain draws
            // at full density everywhere until the next regenerate, previews stay cheap
            BuildTileMesh(*m_mesh, !preview);
            m_mesh->CreateGpuBuffers();
        }

        if (reuse_tiles)
        {
            for (uint32_t tile_index = 0; tile_index < existing_tiles.size(); tile_index++)
            {
                Entity* tile = existing_tiles[tile_index];
                if (!tile)
                {
                    continue;
                }

                tile->SetPositionLocal(m_tile_offsets[tile_index]);
                if (Render* render = tile->GetComponent<Render>())
                {
                    render->SetMesh(m_mesh.get(), tile_index);
                }
            }
        }
        else
        {
            ClearTileEntities();
            CreateTileEntities();
        }

        if (!preview)
        {
            RefreshPhysics();
            RefreshLayers();
        }
        PushToRenderer();
        if (!preview)
        {
            // Reattach the original water profile so raised roads can cover it.
            SpawnFlowRivers();
        }

        if (!preview)
        {
            DestroyPadOverlays();
            RebuildCommittedRefines();
        }

        m_vertices.clear();
        m_indices.clear();
        m_tile_vertices.clear();
        m_tile_indices.clear();
    }

    void Terrain::CreateFlat(uint32_t base_width, uint32_t base_height, optional<float> ground_y)
    {
        bool expected = false;
        if (!m_is_generating.compare_exchange_strong(expected, true))
        {
            SP_LOG_WARNING("terrain generation already in progress");
            return;
        }

        worker_scope worker(m_worker_busy, m_worker_thread);

        m_height_map_seed = nullptr;
        Clear();
        ClearRoadCarve();

        // remembered on its own, so moving the sea later does not drag the ground along
        m_flat_y = ground_y.value_or(GetSeaLevelLocal());

        TerrainSystem::CreateFlatHeightfield(
            m_height_data,
            m_positions,
            base_width,
            base_height,
            m_density,
            m_scale,
            *m_flat_y
        );

        m_width        = base_width;
        m_height       = base_height;
        m_dense_width  = m_density * (base_width - 1) + 1;
        m_dense_height = m_density * (base_height - 1) + 1;

        ApplySculptLayer();
        SnapshotSeed();
        SetLivePlatform(nullptr);
        m_live_pad_dirty  = false;
        m_live_pad_props_dirty = false;
        if (!ProgressTracker::IsLoading(ProgressType::World))
        {
            PruneOrphanPlatforms();
        }
        ApplyPlatformsToHeightfield();
        RebuildSurface(true);

        WorldHelpers::PopulateTerrainBiomeProps(this);

        m_is_generating = false;
    }

    void Terrain::SetTileCountAxis(uint32_t count)
    {
        m_tile_count = max(count, 1u);
    }

    Terrain* Terrain::FromCollider(Entity* entity)
    {
        if (!entity) return nullptr;
        if (Terrain* terrain = entity->GetComponent<Terrain>()) return terrain;
        Entity* parent = entity->GetParent();
        if (!parent) return nullptr;

        // Roads and scattered props can live under the same terrain. Only
        // the generated ground tiles inherit its material layers.
        const Physics* physics = entity->GetComponent<Physics>();
        if (physics && (physics->GetBodyType() == BodyType::Heightfield ||
                        entity->GetObjectName().starts_with("terrain_detail_")))
            return parent->GetComponent<Terrain>();
        return nullptr;
    }

    int Terrain::ParseTileIndex(Entity* entity)
    {
        if (!entity)
        {
            return -1;
        }

        const string& name = entity->GetObjectName();
        if (name.rfind("tile_", 0) != 0)
        {
            return -1;
        }

        try
        {
            const int one_based = stoi(name.substr(5));
            return one_based > 0 ? one_based - 1 : -1;
        }
        catch (...)
        {
            return -1;
        }
    }

    void Terrain::Regenerate()
    {
        if (m_height_map_seed)
        {
            FileSystem::Delete(get_terrain_cache_bin_path());
            FileSystem::Delete(get_terrain_mesh_cache_path());
            FileSystem::Delete(get_terrain_maps_cache_path());
            Generate();
            return;
        }

        if (m_width > 1 && m_height > 1)
        {
            CreateFlat(m_width, m_height, m_flat_y);
            return;
        }

        SP_LOG_WARNING("nothing to regenerate, assign a height map or create a flat terrain first");
    }

    bool Terrain::RegenerateTile(uint32_t tile_index)
    {
        if (!HasHeightfield())
        {
            SP_LOG_WARNING("no heightfield, generate the terrain first");
            return false;
        }

        const uint32_t n = max(m_tile_count, 1u);
        if (tile_index >= n * n)
        {
            SP_LOG_WARNING("tile index %u out of range for %ux%u grid", tile_index, n, n);
            return false;
        }

        if (m_sculpt.IsEmpty())
        {
            return true;
        }

        const TerrainGridMapping mapping = GetGridMapping();
        const float tile_w = mapping.extent_x / static_cast<float>(n);
        const float tile_d = mapping.extent_z / static_cast<float>(n);
        const uint32_t tx  = tile_index % n;
        const uint32_t tz  = tile_index / n;
        const float x0     = -mapping.offset_x + static_cast<float>(tx) * tile_w;
        const float z0     = -mapping.offset_z + static_cast<float>(tz) * tile_d;

        // the sculpt comes out, pads repaint from the seed, roads regrade on the next tick
        ClearSculptInRect(x0, z0, x0 + tile_w, z0 + tile_d);
        if (m_road_carve_delta.size() == m_positions.size())
        {
            MarkSplineHeightCarvesDirty();
        }
        return true;
    }

    void Terrain::Clear()
    {
        m_props_population_step = {};
        if (m_props_commit_pending.exchange(false, memory_order_acq_rel))
        {
            m_is_generating.store(false, memory_order_release);
        }
        // detach and queue tile removal before freeing geometry they pointed at
        ClearTileEntities();

        m_vertices.clear();
        m_indices.clear();
        m_tile_vertices.clear();
        m_tile_indices.clear();
        m_tile_offsets.clear();
        m_triangle_data.clear();
        m_positions.clear();
        m_positions_seed.clear();
        m_height_data.clear();
        m_erosion_maps = TerrainErosionMaps();
        m_rivers.clear();
        m_river_network.reset();
        m_river_ground.clear();
        m_river_cut.clear();
        m_prop_mask_seed.clear();
        m_prop_instance_seed.clear();
        m_prop_entity_seed.clear();
        m_height_samples         = 0;
        m_vertex_count           = 0;
        m_index_count            = 0;
        m_triangle_count         = 0;
        m_area_km2               = 0.0f;
        SetLivePlatform(nullptr);
        m_live_pad_dirty     = false;
        m_live_pad_props_dirty = false;
        m_live_pad           = {};
        m_live_track_entity  = 0;
        m_height_dirty.Clear();
        m_physics_dirty.Clear();
        m_detail_collision_dirty.Clear();
        m_prop_mask_dirty.Clear();
        m_prop_mask_bake_dirty.Clear();
        m_props_dirty.Clear();
        DestroyPadOverlays();
        DestroyAllPadRefines();
        ResourceCache::Remove(m_mesh);
        m_mesh = nullptr;
    }
}
