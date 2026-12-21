/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ======================
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif
#include "terrain.h"
#include "../entity.h"
#include "../../rhi/texture.h"
//=================================

// oriented box and pad math shared by the terrain translation units
namespace spartan::terrain_common
{
    // Use the same spatial lookup and seating rules for initial scatter and live road edits.
    // The footprints are immutable and outlive every tile in a batch.
    struct PlatformGrid
    {
        using Pad = Terrain::PlatformFootprint;
        enum class Coverage { Clear, Ring, Blocked };
        static constexpr uint32_t axis = 16;
        math::Vector3 origin, scale;
        bool has_pads = false;
        std::array<std::vector<const Pad*>, axis * axis> pads;

        uint32_t Cell(float x, float z) const
        {
            auto bin = [](float value) { return static_cast<uint32_t>(std::clamp(value, 0.0f, float(axis - 1))); };
            return bin((z - origin.z) * scale.z) * axis + bin((x - origin.x) * scale.x);
        }

        void Build(const math::BoundingBox& box, const std::vector<Pad>& footprints)
        {
            const bool bounded = !box.IsInfinite() && box.GetMin().IsFinite() && box.GetMax().IsFinite();
            origin = bounded ? box.GetMin() : math::Vector3::Zero;
            scale = bounded ? math::Vector3(axis / std::max(1.0f, box.GetSize().x), 0.0f, axis / std::max(1.0f, box.GetSize().z)) : math::Vector3::Zero;
            for (const Pad& pad : footprints)
            {
                if (bounded && (pad.max_x < box.GetMin().x || pad.min_x > box.GetMax().x ||
                                pad.max_z < box.GetMin().z || pad.min_z > box.GetMax().z))
                    continue;
                has_pads = true;
                const uint32_t first = Cell(pad.min_x, pad.min_z);
                const uint32_t last = Cell(pad.max_x, pad.max_z);
                for (uint32_t z = first / axis; z <= last / axis; ++z)
                    for (uint32_t x = first % axis; x <= last % axis; ++x)
                        pads[z * axis + x].push_back(&pad);
            }
        }

        Coverage Query(const math::Vector3& position) const
        {
            if (!has_pads) return Coverage::Clear;
            Coverage result = Coverage::Clear;
            for (const Pad* pad : pads[Cell(position.x, position.z)])
            {
                if (position.x < pad->min_x || position.x > pad->max_x ||
                    position.z < pad->min_z || position.z > pad->max_z)
                    continue;
                const float dx = position.x - pad->x;
                const float dz = position.z - pad->z;
                const float lx = fabsf(dx * pad->cos_yaw + dz * pad->sin_yaw);
                const float lz = fabsf(-dx * pad->sin_yaw + dz * pad->cos_yaw);
                if (lx <= pad->half_x && lz <= pad->half_z) return Coverage::Blocked;
                if (lx <= pad->deform_hx && lz <= pad->deform_hz) result = Coverage::Ring;
            }
            return result;
        }

        bool KeepInstance(const Terrain& terrain, const math::Matrix& world, const math::Matrix& inverse,
                          const math::Vector3& offset, const TerrainScatterLayer* surface, Instance& local) const
        {
            const math::Vector3 position = world * math::Vector3(local.position_x, local.position_y, local.position_z);
            const float clearance = surface ? 0.56f * std::max(local.scale_x, local.scale_z) : 0.0f;
            if (terrain.IsOnRoad(position.x, position.z, clearance)) return false;
            const Coverage coverage = Query(position);
            if (coverage == Coverage::Blocked) return false;
            if (coverage == Coverage::Ring)
            {
                float height = position.y;
                if (terrain.SampleHeight(position.x, position.z, height))
                {
                    const math::Vector3 p = inverse * math::Vector3(position.x, height, position.z);
                    if (fabsf(p.y - local.position_y) > 1e-3f)
                    {
                        local.position_x = p.x;
                        local.position_y = p.y;
                        local.position_z = p.z;
                    }
                }
            }
            if (surface) terrain.SeatSurfaceProp(local, offset, *surface);
            return true;
        }
    };

    // Begin the fill beyond the shelf. Ramp its gradient from level to the
    // authored slope over one metre, leaving roads without banks unchanged.
    inline float road_fill_distance(float over, float margin)
    {
        const float d = std::max(0.0f, over - margin);
        const float t = std::min(d, margin > 0.0f ? 1.0f : 0.0f);
        return (d - t) + 0.5f * t * t;
    }

    // Detail pages have a common Z for each row. Keep the original global sample
    // coordinates and operation order for the edge test and the full cut/fill.
    template<bool edge, typename Job>
    inline void constrain_detail_row(const Job& job, size_t s, const float* xs, float z, uint32_t count,
                                     float plateau, float band, float* highest, float* lowest)
    {
        const auto& a = job.points[s];
        const auto& b = job.points[s + 1];
        const float dx = b.x - a.x, dz = b.z - a.z, dy = b.y - a.y;
        const float len = dx * dx + dz * dz;
        const float half_a = job.half_widths[s], dh = job.half_widths[s + 1] - half_a;
        const float dot_z = (z - a.z) * dz;
        uint32_t i = 0;
#if defined(__AVX2__)
        const auto broadcast = [](float x) { return _mm256_set1_ps(x); };
        const __m256 zero = _mm256_setzero_ps();
        for (; i + 8 <= count; i += 8)
        {
            const __m256 x = _mm256_loadu_ps(xs + i);
            __m256 t = zero;
            if (len > 1e-8f)
            {
                const __m256 dot_x = _mm256_mul_ps(_mm256_sub_ps(x, broadcast(a.x)), broadcast(dx));
                t = _mm256_div_ps(_mm256_add_ps(dot_x, broadcast(dot_z)), broadcast(len));
                t = _mm256_min_ps(_mm256_max_ps(zero, t), broadcast(1.0f));
            }
            const auto interpolate = [t, broadcast](float base, float delta)
            {
                return _mm256_add_ps(broadcast(base), _mm256_mul_ps(broadcast(delta), t));
            };
            const __m256 ox = _mm256_sub_ps(x, interpolate(a.x, dx));
            const __m256 oz = _mm256_sub_ps(broadcast(z), interpolate(a.z, dz));
            const __m256 distance = _mm256_sqrt_ps(_mm256_add_ps(_mm256_mul_ps(ox, ox), _mm256_mul_ps(oz, oz)));
            const __m256 half = interpolate(half_a, dh);
            const __m256 over = _mm256_sub_ps(distance, half);
            const __m256 inside = edge ? _mm256_cmp_ps(over, broadcast(band), _CMP_LE_OQ)
                                       : _mm256_cmp_ps(distance, _mm256_add_ps(half, broadcast(band)), _CMP_LE_OQ);
            if (!_mm256_movemask_ps(inside)) continue;
            const __m256 bed = _mm256_sub_ps(interpolate(a.y, dy), broadcast(job.bed_drop));
            const __m256 d = _mm256_max_ps(zero, _mm256_sub_ps(over, broadcast(job.fill_margin)));
            const __m256 ramp = _mm256_min_ps(d, broadcast(job.fill_margin > 0.0f ? 1.0f : 0.0f));
            const __m256 run = _mm256_add_ps(_mm256_sub_ps(d, ramp), _mm256_mul_ps(_mm256_mul_ps(broadcast(0.5f), ramp), ramp));
            const __m256 fill = _mm256_sub_ps(bed, _mm256_mul_ps(run, broadcast(job.fill_slope)));
            const __m256 cut = _mm256_add_ps(bed, _mm256_mul_ps(_mm256_max_ps(zero, _mm256_sub_ps(over, broadcast(plateau))), broadcast(job.cut_slope)));
            const __m256 high = _mm256_loadu_ps(highest + i), low = _mm256_loadu_ps(lowest + i);
            _mm256_storeu_ps(highest + i, _mm256_blendv_ps(high, _mm256_max_ps(fill, high), inside));
            _mm256_storeu_ps(lowest + i, _mm256_blendv_ps(low, _mm256_min_ps(cut, low), inside));
        }
#endif
        for (; i < count; ++i)
        {
            const float t = len > 1e-8f ? std::clamp(((xs[i] - a.x) * dx + dot_z) / len, 0.0f, 1.0f) : 0.0f;
            const float ox = xs[i] - (a.x + dx * t), oz = z - (a.z + dz * t);
            const float distance = sqrtf(ox * ox + oz * oz);
            const float half = half_a + dh * t;
            const float over = distance - half;
            if (edge ? over > band : distance > half + band) continue;
            const float bed = a.y + dy * t - job.bed_drop;
            highest[i] = std::max(highest[i], bed - road_fill_distance(over, job.fill_margin) * job.fill_slope);
            lowest[i]  = std::min(lowest[i], bed + std::max(0.0f, over - plateau) * job.cut_slope);
        }
    }

    inline float obb_outside_distance(
        float x,
        float z,
        float center_x,
        float center_z,
        float half_x,
        float half_z,
        float yaw
    )
    {
        const float c  = cosf(yaw);
        const float s  = sinf(yaw);
        const float dx = x - center_x;
        const float dz = z - center_z;
        const float lx =  dx * c + dz * s;
        const float lz = -dx * s + dz * c;
        const float ox = std::max(fabsf(lx) - half_x, 0.0f);
        const float oz = std::max(fabsf(lz) - half_z, 0.0f);
        return sqrtf(ox * ox + oz * oz);
    }

    inline void obb_write_aabb(
        float center_x,
        float center_z,
        float half_x,
        float half_z,
        float yaw,
        float& min_x,
        float& min_z,
        float& max_x,
        float& max_z
    )
    {
        const float c = cosf(yaw);
        const float s = sinf(yaw);
        min_x = std::numeric_limits<float>::max();
        min_z = std::numeric_limits<float>::max();
        max_x = -std::numeric_limits<float>::max();
        max_z = -std::numeric_limits<float>::max();
        const float signs[2] = { -1.0f, 1.0f };
        for (float sx : signs)
        {
            for (float sz : signs)
            {
                const float x = center_x + (c * sx * half_x) - (s * sz * half_z);
                const float z = center_z + (s * sx * half_x) + (c * sz * half_z);
                min_x = std::min(min_x, x);
                max_x = std::max(max_x, x);
                min_z = std::min(min_z, z);
                max_z = std::max(max_z, z);
            }
        }
    }

    // how far the ground may be raised to meet an object above it, a prop reaches about a metre, a
    // building up to five, anything further up is floating and leaves the ground alone
    inline float pad_vertical_reach(float half_x, float half_z)
    {
        return std::clamp(0.5f * std::min(half_x, half_z), 1.0f, 5.0f);
    }

    // buildings are dug into slopes and crests, so the ground may be cut deeper than it is raised
    inline float pad_cut_reach(float half_x, float half_z)
    {
        return std::clamp(1.5f * std::min(half_x, half_z), 1.0f, 12.0f);
    }

    // saved pads were accepted when placed and can grade whole terraces, only gross outliers are dropped on load
    constexpr float pad_saved_slack = 25.0f;

    inline bool pad_within_reach(float height, float ground_min, float ground_max, float half_x, float half_z, float slack = 0.0f)
    {
        return height <= ground_max + pad_vertical_reach(half_x, half_z) + slack && height >= ground_min - pad_cut_reach(half_x, half_z) - slack;
    }

    // a cut or fill bank runs this many metres per metre of height, about 22 degrees on average and
    // 31 at its steepest, capped so a deep cut on a cliff does not grade the whole hillside
    constexpr float pad_bank_run = 2.5f;
    constexpr float pad_bank_max = 30.0f;

    inline float pad_bank_margin(float margin, float height, float ground_min, float ground_max)
    {
        const float depth = std::max({ height - ground_min, ground_max - height, 0.0f });
        return std::max(margin, std::min(depth * pad_bank_run, pad_bank_max));
    }

    inline float pad_deform_margin(const TerrainPlatform& pad, float cell)
    {
        return std::max(std::max(pad.margin, 0.0f), std::max(cell, 1.0f));
    }

    inline void pad_deform_extents(
        const TerrainPlatform& pad,
        float cell,
        float& half_x,
        float& half_z
    )
    {
        const float extra = pad_deform_margin(pad, cell);
        half_x = pad.half_x + extra;
        half_z = pad.half_z + extra;
    }

    inline void platform_to_local(
        Entity* terrain_entity,
        const TerrainPlatform& pad,
        float& local_cx,
        float& local_cz,
        float& local_hx,
        float& local_hz,
        float& local_yaw,
        float& local_height
    )
    {
        local_cx     = pad.center_x;
        local_cz     = pad.center_z;
        local_hx     = pad.half_x;
        local_hz     = pad.half_z;
        local_yaw    = pad.yaw;
        local_height = pad.height;
        if (!terrain_entity)
        {
            return;
        }

        const math::Matrix inverse = terrain_entity->GetMatrix().Inverted();
        const math::Vector3 local_center = inverse * math::Vector3(pad.center_x, pad.height, pad.center_z);
        local_cx     = local_center.x;
        local_cz     = local_center.z;
        local_height = local_center.y;

        const math::Vector3 world_axis(pad.center_x + cosf(pad.yaw), pad.height, pad.center_z + sinf(pad.yaw));
        const math::Vector3 local_axis = inverse * world_axis - local_center;
        local_yaw = atan2f(local_axis.z, local_axis.x);

        const math::Vector3 world_x(
            pad.center_x + cosf(pad.yaw) * pad.half_x,
            pad.height,
            pad.center_z + sinf(pad.yaw) * pad.half_x
        );
        const math::Vector3 world_z(
            pad.center_x - sinf(pad.yaw) * pad.half_z,
            pad.height,
            pad.center_z + cosf(pad.yaw) * pad.half_z
        );
        local_hx = (inverse * world_x - local_center).Length();
        local_hz = (inverse * world_z - local_center).Length();
    }

    // a single mip, rhi_texture::prepareforgpu box downsamples the rest because the analysis
    // maps qualify as material textures, building a chain here would append a second one on
    // top of that and push the mip count past rhi_max_mip_count
    inline std::vector<RHI_Texture_Slice> to_single_mip_slice(const std::vector<uint8_t>& pixels)
    {
        std::vector<RHI_Texture_Slice> slices(1);
        slices[0].mips.resize(1);
        slices[0].mips[0].bytes.resize(pixels.size());
        memcpy(slices[0].mips[0].bytes.data(), pixels.data(), pixels.size());

        return slices;
    }
}
