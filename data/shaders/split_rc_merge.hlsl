/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "split_rc_common.hlsl"

static uint find_parent(uint key, uint corner, uint upper_level, out float weight)
{
    uint3 cell;
    uint lod;
    unpack_probe_key(key, cell, lod);
    int3 rc_base    = (int3(cell) - 1) >> 1;
    int3 offset     = int3(corner & 1u, (corner >> 1) & 1u, (corner >> 2) & 1u);
    int3 upper_cell = (rc_base + offset) & int(0x1FFu >> upper_level);
    uint upper_key  = pack_probe_key(upper_cell, lod);
    uint parent     = find_probe_index(upper_level, upper_key);
    weight          = 0.0f;
    if (parent >= SPLIT_RC_MAX_PROBES)
    {
        return 0;
    }

    int3 near_corner = int3(~cell & 1u);
    float3 axis      = select(offset == near_corner, 0.75f.xxx, 0.25f.xxx);
    weight           = axis.x * axis.y * axis.z * rc_quality[upper_level * SPLIT_RC_MAX_PROBES + parent];
    return parent;
}

// top down, 32 directions from the same probe per group; one lane per corner
// does the hash lookup, then the whole group shares the eight parent indices
groupshared float4 values[32];
groupshared float3 directions[32];

SPLIT_RC_WAVE_SIZE
[numthreads(32, 1, 1)]
void main_cs(uint2 group : SV_GroupID)
{
    uint lane    = WaveGetLaneIndex();
    uint id      = group.x * 32u + lane + group.y * SPLIT_RC_MAX_PROBES;
    uint cascade = pass_uint(pass_split_rc::cascade);
    uint2 grid   = cascade_bin_grid(cascade);
    uint dirs    = grid.x * grid.y;
    uint probe   = id / dirs;
    uint key     = rc_probes[cascade * SPLIT_RC_MAX_PROBES + probe];

    if (probe >= rc_totals[cascade * SPLIT_RC_COUNTERS_PER_CASCADE] || key == 0)
    {
        // rebuild frees slots after insertion; a slot reused next frame must
        // supply zero light until its new owner has contributed to a merge
        // this also invalidates every unused slot on the first frame after reset
        if (cascade == 0 && pass_uint(pass_split_rc::multibounce))
        {
            rc_merged[SPLIT_RC_FEEDBACK_OFFSET + id] = 0;
        }
        return;
    }

    uint direction = id % dirs;
    uint b         = cascade * SPLIT_RC_BINS_PER_CASCADE + id;
    if (direction == 0)
    {
        uint node         = cascade * SPLIT_RC_MAX_PROBES + probe;
        rc_quality[node] += float(rc_votes[node]);
        if (cascade == 0)
        {
            uint sky = sky_vote_index(probe);
            rc_quality[sky] += float(rc_votes[sky]);
        }
    }
    float4 sums   = float4(rc_fluence[b]);
    float count   = float(rc_counts[b]);
    float passed  = sums.w;
    float3 rc_far = 0.0f;
    if (cascade + 1 < SPLIT_RC_NUM_CASCADES && WaveActiveAnyTrue(passed > 0))
    {
        uint parent  = 0;
        float weight = 0.0f;
        if (lane < 8)
        {
            parent = find_parent(key, lane, cascade + 1, weight);
        }

        // Parent cones already average valid directions. Weight each
        // corner by its trilinear contribution and probe quality.
        float4 sum = 0.0f;
        for (uint corner = 0; corner < 8; corner++)
        {
            float w = WaveReadLaneAt(weight, corner);
            uint p  = WaveReadLaneAt(parent, corner);
            if (w > 0.0f && passed > 0)
            {
                uint index = merged_offset(cascade + 1) + p * dirs + direction;
                sum       += load_half(rc_merged[index]) * w;
            }
        }
        rc_far = sum.rgb / max(sum.w, 1e-5f);
    }

    // Merge before decaying history. Divide RGB and transmission by the
    // same count and keep empty bins invalid.
    // https://github.com/entropylost/chandra/blob/main/src/algorithm/rc.rs
    float4 value = 0.0f;
    float4 mean  = 0.0f;
    if (count > 0.0f)
    {
        mean  = sums / count;
        value = float4(mean.rgb + rc_far * mean.w, 1.0f);
    }

    // Keep two samples in sparse bins. Decay the sums by the change in
    // rounded weight to preserve the mean as the history ages.
    if (count > 2.0f * split_rc_sample_weight)
    {
        float weight  = round(count * pass_float(pass_split_rc::falloff));
        float4 scaled = sums * (weight / count);
        rc_counts[b]  = uint(weight);
        rc_fluence[b] = uint4(scaled.rgb + bin_dither(b), round(min(scaled.w, weight)));
    }

    if (cascade == 0)
    {
        // The GGX gather reads the current C0 even with multibounce off.
        // GI rays can reuse these same directions on the next frame.
        rc_merged[SPLIT_RC_FEEDBACK_OFFSET + id] = store_half(value);

        // a per-pixel shadow mask needs each incoming direction separately
        // defer cosine integration until the gather; preserve missing bins in w
        if (pass_uint(pass_split_rc::contact) != 0)
        {
            // The spare half of this 8x8 tile holds C0 radiance and transmission
            // before the parent merge, with exactly the same history and count.
            uint2 pixel = irradiance_tile(probe) + cm1_texel(direction);
            tex_uav[pixel] = value;
            tex_uav[pixel + uint2(0, 4)] = mean;
            return;
        }

        // one group owns all 32 directions of this probe; integrate them once
        // per tile texel here instead of doing 32 cosine tests per neighbour per pixel
        values[lane]     = value;
        directions[lane] = bin_to_dir(direction, grid);
        GroupMemoryBarrierWithGroupSync();
        for (uint t = lane; t < 64; t += 32)
        {
            uint2 texel   = uint2(t % 8, t / 8);
            float3 normal = irradiance_direction(texel);
            float4 sum    = 0.0f;
            for (uint i = 0; i < 32; i++)
            {
                sum += values[i] * max(0.0f, dot(normal, directions[i]));
            }
            // keep the cosine sum in w for normalization after interpolation
            tex_uav[irradiance_tile(probe) + texel] = sum;
        }
    }
    else
    {
        // each valid direction covers the same solid angle; divide by the number
        // present, then store one validity weight per cone for spatial interpolation
        value += WaveReadLaneAt(value, lane ^ 1u);
        value += WaveReadLaneAt(value, lane ^ 2u);
        if ((id & 3u) == 0)
        {
            // round once after full-precision accumulation and normalization
            float4 cone = value / max(value.w, 1.0f);
            rc_merged[merged_offset(cascade) + id / 4] = store_half(cone);
        }
    }
}
