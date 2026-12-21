/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "split_rc_common.hlsl"

// Keep exact counts outside the indirect arguments. D3D12 cannot bind the
// argument buffer as a UAV in the dispatch that consumes it.
static const uint contact_edge_count  = 17u;
static const uint ggx_edge_count      = 18u;
static const uint edge_groups_per_row = 8192u;

void queue_edge(uint index, uint counter, uint args_offset, uint pixels_per_group)
{
    uint slot;
    InterlockedAdd(rc_totals[counter], 1u, slot);
    rc_edges[slot] = index;

    // Grow X for the first row, then add one row at a time. Y starts at 1.
    if (slot < edge_groups_per_row * pixels_per_group)
    {
        InterlockedMax(rc_args[args_offset], slot / pixels_per_group + 1u);
    }
    else if (slot % (edge_groups_per_row * pixels_per_group) == 0u)
    {
        InterlockedAdd(rc_args[args_offset + 1u], 1u);
    }
}

float3 gather_normal(float3 shading, float3 geometric)
{
    // the raster and ray tracing meshes can have different silhouettes
    if (dot(shading, shading) < 1e-6f)
    {
        return geometric;
    }
    // double-sided surfaces can be viewed from the back
    return normalize(dot(shading, geometric) < 0.0f ? -shading : shading);
}

// both gathers use the same trilinear footprint and probe quality
uint gather_corner(float3 pos, int3 offset, uint lod, out float weight)
{
    float spacing = level_voxel_size(0.1f, lod);
    // derive both parts from one rounded coordinate; near a probe centre
    // (pos - spacing / 2) / spacing and pos / spacing - 0.5 can land on
    // opposite sides of an integer and move the lookup by a whole cell
    float3 grid  = pos / spacing - 0.5f;
    int3 rc_base = int3(floor(grid));
    uint key     = pack_probe_key(rc_base + offset, lod);
    uint probe   = find_probe_index(0, key);
    if (probe >= SPLIT_RC_MAX_PROBES)
    {
        weight = 0.0f;
        return 0;
    }

    float3 f    = grid - float3(rc_base);
    float3 axis = select(offset == int3(1, 1, 1), f, 1.0f - f);
    weight      = axis.x * axis.y * axis.z * rc_quality[probe];
    return probe;
}

// The environment fallback needs sky visibility even when specular tracing
// is off. Store the blocked fraction in diffuse alpha. Unknown stays open.
float sky_occlusion(uint probe)
{
    float observations = rc_quality[probe];
    float misses       = rc_quality[sky_vote_index(probe)];
    return observations > 0.0f ? saturate(1.0f - misses / observations) : 0.0f;
}

// Cosine integration over the 4 × 4 angular samples in each C0 bin.
// https://github.com/entropylost/chandra/blob/main/src/algorithm/splat.rs
static const half4 cm1_cos_phi[] =
{
    half4(0.995185h, 0.956940h, 0.881921h, 0.773010h),
    half4(0.634393h, 0.471397h, 0.290285h, 0.098017h),
    half4(-0.098017h, -0.290285h, -0.471397h, -0.634393h),
    half4(-0.773010h, -0.881921h, -0.956940h, -0.995185h),
    half4(-0.995185h, -0.956940h, -0.881921h, -0.773010h),
    half4(-0.634393h, -0.471397h, -0.290285h, -0.098017h),
    half4(0.098017h, 0.290285h, 0.471397h, 0.634393h),
    half4(0.773010h, 0.881921h, 0.956940h, 0.995185h)
};
static const half4 cm1_height[] =
{
    half4(-0.937500h, -0.812500h, -0.687500h, -0.562500h),
    half4(-0.437500h, -0.312500h, -0.187500h, -0.062500h),
    half4(0.062500h, 0.187500h, 0.312500h, 0.437500h),
    half4(0.562500h, 0.687500h, 0.812500h, 0.937500h)
};
static const half4 cm1_radius[] =
{
    half4(0.347985h, 0.582961h, 0.726184h, 0.826797h),
    half4(0.899218h, 0.949918h, 0.982265h, 0.998045h),
    half4(0.998045h, 0.982265h, 0.949918h, 0.899218h),
    half4(0.826797h, 0.726184h, 0.582961h, 0.347985h)
};

float cm1_cosine(float2 bin, float3 n)
{
    uint x       = uint(bin.x);
    uint y       = uint(bin.y);
    half3 normal = half3(n);
    half4 xy     = cm1_cos_phi[x] * normal.x + cm1_cos_phi[(x + 6) & 7] * normal.y;
    half4 z      = cm1_height[y] * normal.z;
    half4 radius = cm1_radius[y];
    half4 sum    = 0.0h;
    for (uint j = 0; j < 4; j++)
    {
        sum += max(xy * radius[j] + z[j], 0.0h);
    }
    return float(dot(sum, 0.0625f.xxxx));
}

// A single binary hit used to switch a whole directional bin between
// lit and black. Estimate fractional coverage over the footprint of
// the bin, keeping the strongest blocker along the ray.
float cm1_occlusion(float3 direction, float3 pos, float3 geometric, float3 eye, float distance,
    float start, uint taps, out uint2 blocker)
{
    blocker          = 0;
    float3 delta     = direction * distance;
    float3 clip      = (mul(float4(pos, 1.0f), get_view_projection())).xyw;
    float3 step_clip = (mul(float4(delta, 0.0f), get_view_projection())).xyw;
    float2 size      = float2(rc_width, rc_height);

    // Once diffuse has converged, GGX still marches the saved depths.
    // Use their projection or TAA jitter makes flat surfaces self-occlude.
    float2 jitter = pass_float2(pass_split_rc::depth_jitter) - buffer_frame.taa_jitter_current;
    clip.xy      += jitter * clip.z;
    step_clip.xy += jitter * step_clip.z;

    // apply the viewport transform once in homogeneous coordinates. Each
    // midpoint then needs just a perspective divide to address the depth plane.
    float2 scale  = size * float2(0.5f, -0.5f);
    float2 origin = clip.xy * scale + clip.z * (0.5f * size);
    float2 step   = step_clip.xy * scale + step_clip.z * (0.5f * size);

    // At unit view depth the ray varies linearly with screen coordinates.
    // Project the geometric normal onto those two axes once per march.
    // Anchoring at the projected receiver also accounts for camera jitter.
    float2 inv_projection = float2(get_projection_inverted()[0].x, get_projection_inverted()[1].y);
    float2 normal_view    = (mul(float4(geometric, 0.0f), get_view())).xy;
    float2 slope          = normal_view * inv_projection * float2(2.0f, -2.0f) / size;
    float plane           = dot(geometric, pos - eye);
    float intercept       = plane / clip.z + dot(0.5f - origin / clip.z, slope);
    float inv_radius      = 1.0f / distance;
    float inv_thickness   = inv_radius * length(pos - eye) / max(clip.z, 1e-5f);

    float occlusion = 0.0f;
    [unroll]
    for (uint j = 0; j < taps; j++)
    {
        float t            = start + float(j) / float(taps);
        float w            = clip.z + t * step_clip.z;
        float2 coord       = (origin + t * step) / max(w, 1e-10f);
        bool inside        = w > 0.0f && all(coord >= 0.0f) && all(coord < size);
        uint2 xy           = uint2(clamp(coord, 0.0f, size - 1.0f));
        float object_depth = rc_depths[xy.y * rc_width + xy.x];
        float projection   = dot(float2(xy), slope) + intercept;
        float height       = object_depth * projection - plane;

        // The cone widens with distance. Fade in past the relative
        // depth bias and fade out over the last quarter of the allowed
        // thickness. A coplanar surface still has zero coverage.
        float gap          = (w - object_depth) * inv_thickness;
        float coverage     = saturate((w * 0.9992f - object_depth) * inv_thickness / (0.025f + 0.18f * t));
        float plane_weight = saturate((height * inv_radius - 0.001f) * 128.0f);
        float depth_weight = saturate((1.0f - gap) * 4.0f);

        // Keep full contact inside half the radius and taper to zero
        // at the endpoint. The quartic is 15/16 at t = 0.5.
        float radial_weight = saturate((1.0f - t * t * t * t) * (16.0f / 15.0f));
        float weight        = coverage * plane_weight * depth_weight * radial_weight;
        if (inside && object_depth > 0.0f && weight > occlusion)
        {
            occlusion = weight;
            blocker   = xy;
        }
    }
    return occlusion;
}

// Block transported light while retaining a bounded local contribution.
// An emissive blocker can itself be the source. Never brighten the
// measured bin or fill a missing direction with screen-space light.
float3 cm1_radiance(float3 incident, float3 local_radiance, float coverage)
{
    return lerp(incident, min(incident, local_radiance), coverage);
}

uint4 specular_bins(float2 uv, uint cascade, out float4 weights)
{
    uint2 size  = cascade_bin_grid(cascade);
    float2 grid = uv * float2(size) - 0.5f;
    float2 f    = frac(grid);
    weights     = float4(1.0f - f.x, f.x, 1.0f - f.x, f.x) * float4(1.0f - f.y, 1.0f - f.y, f.y, f.y);

    int2 cell = int2(floor(grid));
    uint x0   = interleave_bits(uint(cell.x) & (size.x - 1));
    uint x1   = interleave_bits(uint(cell.x + 1) & (size.x - 1));
    uint y0   = interleave_bits(uint(max(cell.y, 0))) << 1;
    uint y1   = interleave_bits(uint(min(cell.y + 1, int(size.y) - 1))) << 1;
    return uint4(x0 | y0, x1 | y0, x0 | y1, x1 | y1);
}

// interpolate the four neighbours of one direction; only raw intervals
// have separate counts, merged cones carry validity in w
float4 sample_direction(float2 uv, uint cascade, uint address, bool raw, out float count)
{
    float4 weights;
    uint4 bins   = specular_bins(uv, cascade, weights);
    float4 value = 0.0f;
    count        = 0.0f;
    for (uint i = 0; i < 4; i++)
    {
        value += (raw ? rc_fluence[address + bins[i]] : load_half(rc_merged[address + bins[i]])) * weights[i];
        if (raw)
        {
            count += rc_counts[address + bins[i]] * weights[i];
        }
    }

    // every longitude meets at the pole; clamping the last row alone
    // pinches bright lamps into spokes when looking along the z axis
    // interpolate to that row's mean over the final half texel
    uint2 size  = cascade_bin_grid(cascade);
    float polar = 1.0f - 2.0f * float(size.y) * min(uv.y, 1.0f - uv.y);
    if (polar > 0.0f)
    {
        uint row    = uv.y < 0.5f ? 0u : (interleave_bits(size.y - 1) << 1);
        float4 sum  = 0.0f;
        float total = 0.0f;
        // Every row is a multiple of eight bins. Share the high Morton bits
        // across each block and let the compiler fold the eight low offsets.
        for (uint rc_base = 0; rc_base < size.x; rc_base += 8)
        {
            uint high = row | interleave_bits(rc_base);
            [unroll]
            for (uint x = 0; x < 8; x++)
            {
                uint index = high | interleave_bits(x);
                sum       += (raw ? rc_fluence[address + index] : load_half(rc_merged[address + index]));
                if (raw)
                {
                    total += rc_counts[address + index];
                }
            }
        }
        value = lerp(value, sum / float(size.x), polar);
        count = lerp(count, total / float(size.x), polar);
    }
    return value;
}

// four pixels per simdgroup, eight corners per pixel as in the diffuse gather
float4 sum_corners(float4 v)
{
    v += WaveReadLaneAt(v, WaveGetLaneIndex() ^ (4));
    v += WaveReadLaneAt(v, WaveGetLaneIndex() ^ (8));
    v += WaveReadLaneAt(v, WaveGetLaneIndex() ^ (16));
    return v;
}

// The R2 samples represent equal solid angles. For a fixed view the
// rendering cosine cancels NoL in the microfacet BRDF. Normalisation
// removes the common view and distribution factors. Deferred applies
// the material Fresnel response once, after this radiance estimate.
float ggx_weight(float3 normal, float3 view, float3 light, float alpha2)
{
    float nl = saturate(dot(normal, light));
    float3 h = view + light;
    float nh = saturate(dot(normal, h) * rsqrt(max(dot(h, h), 1e-7f)));
    float d  = alpha2 / (1.0f - nh * nh + alpha2 * nh * nh);
    float g  = 2.0f * nl / (nl + sqrt(alpha2 + (1.0f - alpha2) * nl * nl));
    return d * d * g;
}

// The latest C0 merge already spans the whole path. For a broad lobe
// integrate its facing hemisphere. Opposite directions form one pair.
float4 ggx_hemisphere(float3 pos, uint lod,
    int3 corner, float3 normal, float3 view, float alpha2, float occlusion)
{
    float3 grid  = pos / level_voxel_size(0.1f, lod) - 0.5f;
    int3 rc_base = int3(floor(grid));
    float3 f     = grid - float3(rc_base);
    float3 axis  = select(corner == int3(1, 1, 1), f, 1.0f - f);
    uint key     = pack_probe_key(rc_base + corner, lod);
    uint probe   = find_probe_index(0, key);
    float4 sum   = 0.0f;
    if (probe < SPLIT_RC_MAX_PROBES)
    {
        uint start = SPLIT_RC_FEEDBACK_OFFSET + probe * SPLIT_RC_BASE_DIRECTIONS;

        const uint opposite = interleave_bits(4u) | (interleave_bits(3u) << 1);
        [unroll]
        for (uint i = 0; i < SPLIT_RC_BASE_DIRECTIONS / 2; i++)
        {
            float3 light = bin_to_dir(i, cascade_bin_grid(0));
            bool flip    = dot(normal, light) < 0.0f;
            uint bin     = flip ? (i ^ opposite) : i;
            float weight = ggx_weight(normal, view, flip ? -light : light, alpha2);
            float4 value = load_half(rc_merged[start + bin]);
            if (occlusion > 0.0f)
            {
                // In the broad lobe J0 is already merged. Recover its share
                // with the same count and decay used by the merge.
                uint index        = probe * SPLIT_RC_BASE_DIRECTIONS + bin;
                float3 near_light = rc_fluence[index].rgb / max(rc_counts[index], 0.0001f);
                value.rgb         = cm1_radiance(value.rgb, near_light, occlusion);
            }
            sum += value * weight;
        }
    }
    return sum_corners(sum * (axis.x * axis.y * axis.z));
}

// Each of the eight spatial lanes supplies one direction and its GGX
// weight. All eight corners read that direction from their own probe.
void ggx_accumulate(uint bins, uint bin, float weight, inout float4 sum)
{
    [unroll]
    for (uint tap = 0; tap < 8; tap++)
    {
        uint index = WaveReadLaneAt(bin, WaveGetLaneIndex() ^ (tap * 4u));
        float w    = WaveReadLaneAt(weight, WaveGetLaneIndex() ^ (tap * 4u));
        sum       += load_half(rc_merged[bins + index]) * w;
    }
}

float4 ggx_patch(uint bins, float2 uv, uint lane,
                        float3 normal, float3 view, float alpha2)
{
    // At either pole all longitudes meet. A fixed 4x4 patch there
    // produces spokes as the reflection crosses the world Z axis.
    // Integrate the whole outer row up to its centre, then fade back
    // to the local patch over the remaining half of the row.
    uint2 size     = cascade_bin_grid(SPLIT_RC_NUM_CASCADES - 2u);
    float distance = min(uv.y, 1.0f - uv.y) * float(size.y);
    float blend    = smoothstep(0.5f, 1.0f, distance);
    float4 ring    = 0.0f;
    if (blend < 1.0f)
    {
        uint row = uv.y < 0.5f ? 0u : (interleave_bits(size.y - 1u) << 1u);
        for (uint rc_base = 0; rc_base < size.x; rc_base += 8u)
        {
            uint bin     = row | interleave_bits(rc_base + lane);
            float3 light = bin_to_dir(bin, size);
            float weight = ggx_weight(normal, view, light, alpha2);
            ggx_accumulate(bins, bin, weight, ring);
        }
        if (blend == 0.0f)
        {
            return ring;
        }
    }

    float2 center = uv * float2(size) - 0.5f;
    int2 origin   = int2(floor(center)) - 1;
    float4 sum    = 0.0f;
    for (uint i = 0; i < 2; i++)
    {
        int2 cell   = origin + int2(lane & 3u, (lane >> 2u) + i * 2u);
        float2 edge = saturate(2.0f - abs(center - float2(cell)));
        // A step past a pole comes back at the opposite longitude.
        if (cell.y < 0 || cell.y >= int(size.y))
        {
            cell.y  = cell.y < 0 ? -1 - cell.y : 2 * int(size.y) - 1 - cell.y;
            cell.x += int(size.x / 2u);
        }
        cell.x &= int(size.x - 1u);
        float3 light = uv_to_dir((float2(cell) + 0.5f) / float2(size));
        uint bin     = interleave_bits(uint(cell.x)) | (interleave_bits(uint(cell.y)) << 1);
        float weight = ggx_weight(normal, view, light, alpha2) * edge.x * edge.y;
        ggx_accumulate(bins, bin, weight, sum);
    }
    return lerp(ring, sum, blend);
}

// Overlay J0, J1 and J2 along the central ray before the GGX-filtered
// far field. Counts and light use the same spatial and angular weights.
// The C3 diagnostic keeps the original unfiltered directional lookup.
float4 specular_cone(float3 pos, uint lod, int3 corner,
    float2 uv, float3 normal, float3 view, float alpha2, bool preview, float visibility)
{
    float3 near_light  = 0.0f;
    float transmission = 1.0f;
    for (uint c = 0; c < SPLIT_RC_NUM_CASCADES; c++)
    {
        float spacing = level_voxel_size(0.1f, lod) * float(1u << c);
        float3 grid   = pos / spacing - 0.5f;
        int3 rc_base  = int3(floor(grid));
        int3 cell     = (rc_base + corner) & int(0x1ffu >> c);
        uint probe    = find_probe_index(c, pack_probe_key(cell, lod));
        float3 f      = grid - float3(rc_base);
        float3 axis   = select(corner == int3(1, 1, 1), f, 1.0f - f);
        float spatial = axis.x * axis.y * axis.z;
        uint dirs     = 32u << (2 * c);

        if (c == SPLIT_RC_NUM_CASCADES - 1)
        {
            // Every lane participates in shuffles, even for an absent corner.
            bool valid  = probe < SPLIT_RC_MAX_PROBES;
            uint offset = merged_offset(c) + (valid ? probe : 0u) * (dirs / 4u);
            float4 rc_far;
            if (preview)
            {
                float unused;
                rc_far = sample_direction(uv, c - 1, offset, false, unused);
            }
            else
            {
                uint lane = uint(corner.x) | (uint(corner.y) << 1u) | (uint(corner.z) << 2u);
                rc_far    = ggx_patch(offset, uv, lane, normal, view, alpha2);
            }
            rc_far = sum_corners(valid ? rc_far * spatial : 0.0f.xxxx);
            return float4(near_light * rc_far.w + transmission * rc_far.rgb, rc_far.w);
        }
        float4 sums = 0.0f;
        float count = 0.0f;
        if (probe < SPLIT_RC_MAX_PROBES)
        {
            uint offset = c * SPLIT_RC_BINS_PER_CASCADE + probe * dirs;
            sums        = sample_direction(uv, c, offset, true, count);
        }
        sums  = sum_corners(sums * spatial);
        count = sum_corners((count * spatial).xxxx).x;
        if (count <= 1e-5f)
        {
            return 0.0f.xxxx;
        }
        near_light   += transmission * (sums.rgb / count);
        transmission *= saturate(sums.w / count);
        if (c == 0)
        {
            // J0 already contains the first hit, including nearby emitters.
            // Visibility limits the light transmitted from farther intervals.
            transmission *= visibility;
        }
        if (transmission == 0.0f)
        {
            return float4(near_light, 1.0f);
        }
    }
    return 0.0f;
}

// Each wave covers four pixels with eight corners each. Assign corners by
// wave lane because the hardware can map local invocations to lanes in any order.
uint3 gather_coordinates(uint2 group)
{
    uint lane = WaveGetLaneIndex();
    return uint3(group.x * 4u + (lane & 3u), group.y, lane >> 2u);
}

#if defined(RC_ATLAS)
SPLIT_RC_WAVE_SIZE
[numthreads(32, 1, 1)]
void main_cs(uint2 group : SV_GroupID)
{
    uint3 gid = gather_coordinates(group);
    if (gid.x >= rc_width || gid.y >= rc_height)
    {
        return;
    }
    uint corner       = gid.z;
    Receiver receiver = rc_receivers[gid.y * rc_width + gid.x];
    if (missed(receiver))
    {
        if (corner == 0)
        {
            tex_uav[gid.xy] = 0.0f.xxxx;
        }
        return;
    }

    float3 pos = receiver.position;
    float2 weights;
    uint2 lods        = probe_level_range(pos, get_camera_position(), 12.0f, weights);
    float3 normal     = gather_normal(get_normal(gid.xy), receiver_normal(receiver));
    float2 tile_pos   = 1.0f + 6.0f * irradiance_uv(normal);
    float2 atlas_size = float2(4096, 2048);
    float2 sky        = 0.0f;
    int3 offset       = int3(corner & 1u, (corner >> 1) & 1u, corner >> 2);
    float4 result     = 0.0f;
    for (uint l = 0; l < 2; l++)
    {
        if (weights[l] <= 0.0f)
        {
            continue;
        }
        float w    = 0.0f;
        uint probe = gather_corner(pos, offset, lods[l], w);
        if (w <= 0.0f)
        {
            continue;
        }
        w        *= weights[l];
        float2 uv = (float2(irradiance_tile(probe)) + tile_pos) / atlas_size;
        result   += tex.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0) * w;
        sky      += float2(sky_occlusion(probe), 1.0f) * w;
    }

    // adjacent corners of the same pixel are four lanes apart
    // get_radiance divides once after combining both lods and all corners
    // normalizing earlier gave sparsely sampled probes and newly created lods
    // the same influence as a complete irradiance estimate
    result += WaveReadLaneAt(result, WaveGetLaneIndex() ^ (4));
    result += WaveReadLaneAt(result, WaveGetLaneIndex() ^ (8));
    result += WaveReadLaneAt(result, WaveGetLaneIndex() ^ (16));
    sky += WaveReadLaneAt(sky, WaveGetLaneIndex() ^ 4u);
    sky += WaveReadLaneAt(sky, WaveGetLaneIndex() ^ 8u);
    sky += WaveReadLaneAt(sky, WaveGetLaneIndex() ^ 16u);
    if (corner == 0)
    {
        tex_uav[gid.xy] = float4(result.rgb / max(result.w, 1e-5f), sky.x / max(sky.y, 1e-5f));
    }
}
#elif defined(RC_CONTACT) || defined(RC_CONTACT_GRID) || defined(RC_CONTACT_EDGE)
#if defined(RC_CONTACT)
static const uint gather_stride = 1u;
#elif defined(RC_CONTACT_GRID)
static const uint gather_stride = 3u;
#else
static const uint gather_stride = 0u;
#endif

SPLIT_RC_WAVE_SIZE
[numthreads(32, 1, 1)]
void main_cs(uint2 group : SV_GroupID)
{
    uint lane = WaveGetLaneIndex();
    // A unit stride is the original full-resolution gather. In adaptive
    // mode the second dispatch visits only pixels rejected by the resolve.
    uint2 pixel = group * gather_stride;
    if (gather_stride == 0u)
    {
        uint edge = group.x + group.y * edge_groups_per_row;
        if (edge >= rc_totals[contact_edge_count])
        {
            return;
        }
        uint index = rc_edges[edge];
        pixel      = uint2(index % rc_width, index / rc_width);
    }
    uint grid_width   = (rc_width + SPLIT_RC_CM1_STRIDE - 1u) / SPLIT_RC_CM1_STRIDE;
    uint slope_index  = group.y * grid_width + group.x;
    Receiver receiver = rc_receivers[pixel.y * rc_width + pixel.x];
    if (missed(receiver))
    {
        if (lane == 0)
        {
            tex_uav[pixel] = 0.0f.xxxx;
            if (gather_stride > 1u)
            {
                rc_grid[slope_index] = store_half(0.0f.xxxx);
            }
        }
        return;
    }
    float3 pos = receiver.position;
    float3 eye = get_camera_position();
    float2 weights;
    uint2 lods       = probe_level_range(pos, eye, 12.0f, weights);
    float2 bin       = float2(compact_bits(lane), compact_bits(lane >> 1));
    float3 shading   = get_normal(pixel);
    float3 geometric = receiver_normal(receiver);
    float3 normal    = gather_normal(shading, geometric);
    float cosine     = cm1_cosine(bin, normal);

    // Keep each direction at its world-space bin centre. Stagger the
    // four depth samples between bins instead of warping their angles
    // across the surface. A golden ratio sequence fixes the first
    // sample per bin in the inner 80% of its step on both grids.
    float3 direction = uv_to_dir((bin + 0.5f) / float2(cascade_bin_grid(0)));
    float phase      = 0.1f + 0.8f * frac(float(lane) * 0.618034f + 0.5f);

    float4 result = 0.0f;
    float2 sky    = 0.0f;
    for (uint l = 0; l < 2; l++)
    {
        if (weights[l] <= 0.0f)
        {
            continue;
        }

        // Test the same direction at each grid's own length and thickness.
        // Blending the results prevents a 10 to 20 cm jump at the first
        // grid boundary.
        float distance  = cm1_distance(lods[l]);
        float occlusion = 0.0f;
        uint2 blocker   = 0;
        if (cosine > 0.0f)
        {
            occlusion = cm1_occlusion(direction, pos, geometric, eye, distance, phase * 0.25f, 4, blocker);
        }

        // Use the same rays and both grid weights as the lit view. The
        // visibility of a uniform white hemisphere needs no probe data.
        if (pass_bool(pass_split_rc::visibility))
        {
            result.x += (1.0f - occlusion) * weights[l] * cosine;
            result.w += weights[l] * cosine;
            continue;
        }

        float3 emission = occlusion > 0.0f ? tex_emissive[blocker].rgb : 0.0f;
        uint probe      = 0;
        float weight    = 0.0f;
        if (lane < 8)
        {
            int3 offset = int3(lane & 1u, (lane >> 1) & 1u, lane >> 2);
            probe       = gather_corner(pos, offset, lods[l], weight);
            if (weight > 0.0f)
            {
                sky += float2(sky_occlusion(probe), 1.0f) * (weight * weights[l]);
            }
        }

        // issue the tile reads together before the first simd reduction
        // absent corners use tile zero and are skipped by the weight test
        half4 values[8];
        for (uint corner = 0; corner < 8; corner++)
        {
            uint index     = WaveReadLaneAt(probe, corner);
            values[corner] = tex.Load(int3(irradiance_tile(index) + cm1_texel(lane), 0));
        }
        for (uint corner = 0; corner < 8; corner++)
        {
            float w = WaveReadLaneAt(weight, corner) * weights[l];
            if (w <= 0.0f)
            {
                continue;
            }

            // Covered directions count even when the probe bin is empty.
            float4 value = float4(values[corner]);
            value.rgb    = cm1_radiance(value.rgb, emission, occlusion);
            value.w      = lerp(value.w, 1.0f, occlusion);

            // normalize each probe over its valid directions before blending
            // spatially; only the denominator needs a reduction per corner
            // the rgb sum is rc_linear so reduce it once after both lods
            float normalization = WaveActiveSum(value.w * cosine);
            if (normalization >= 0.0001f)
            {
                result.rgb += value.rgb * (w * cosine / normalization);
                result.w   += w;
            }
        }
    }
    if (pass_bool(pass_split_rc::visibility))
    {
        float2 visibility = WaveActiveSum(result.xw);
        if (lane == 0)
        {
            float value    = saturate(visibility.x / max(visibility.y, 1e-5f));
            tex_uav[pixel] = float4(value.xxx, 1.0f);
            if (gather_stride > 1u)
            {
                rc_grid[slope_index] = store_half(0.0f.xxxx);
            }
        }
        return;
    }

    if (gather_stride > 1u)
    {
        // Estimate the fractional change of the cosine integral with the
        // surface normal. Limit grazing contributions and express the slope
        // in the original G-buffer orientation for double-sided surfaces.
        float3 axis     = bin_to_dir(lane, cascade_bin_grid(0));
        float3 gradient = axis / max(cosine, 0.25f);
        float luminance = dot(result.rgb, float3(0.3f, 0.6f, 0.1f));
        float4 moment   = WaveActiveSum(float4(gradient, 1.0f) * luminance);
        if (lane == 0)
        {
            float sign           = dot(shading, normal) < 0.0f ? -1.0f : 1.0f;
            rc_grid[slope_index] = store_half(half4(half3(moment.xyz * (sign / max(moment.w, 1e-5f))), 0.0h));
        }
    }

    // every lane already holds the same spatial weight in w
    result.rgb = WaveActiveSum(result.rgb);
    sky        = WaveActiveSum(sky);
    if (lane == 0)
    {
        tex_uav[pixel] = float4(result.rgb / max(result.w, 1e-5f), sky.x / max(sky.y, 1e-5f));
    }
}
#elif defined(RC_CONTACT_RESOLVE)
[numthreads(8, 8, 1)]
void main_cs(uint2 pixel : SV_DispatchThreadID)
{
    const uint stride = SPLIT_RC_CM1_STRIDE;
    if (pixel.x >= rc_width || pixel.y >= rc_height || all(pixel % stride == 0))
    {
        return;
    }

    uint index  = pixel.y * rc_width + pixel.x;
    float depth = rc_depths[index];
    if (depth == 0.0f)
    {
        tex_uav[pixel] = 0.0f.xxxx;
        return;
    }

    half3 normal = half3(get_normal(pixel));
    uint2 grid   = pixel / stride;
    uint2 last   = (uint2(rc_width, rc_height) - 1u) / stride;
    float2 f     = float2(pixel - grid * stride) / float(stride);
    float4 sum   = 0.0f;
    float total  = 0.0f;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        uint2 corner       = uint2(i & 1u, i >> 1);
        uint2 rc_point     = min(grid + corner, last);
        uint2 rc_sample    = rc_point * stride;
        float2 axis        = select(corner == 1u, f, 1.0f - f);
        float z            = rc_depths[rc_sample.y * rc_width + rc_sample.x];
        half3 other_normal = half3(get_normal(rc_sample));

        // Weight bilinear taps by normal agreement (cos^8) and relative
        // distance. A 0.6% depth difference halves a tap's confidence.
        float relative      = (z - depth) / max(depth * 0.006f, 0.0001f);
        float similarity    = float(saturate(dot(normal, other_normal)));
        float normal_weight = similarity * similarity;
        normal_weight      *= normal_weight;
        normal_weight      *= normal_weight;
        float weight        = axis.x * axis.y * normal_weight / (1.0f + relative * relative * relative * relative);
        if (z == 0.0f)
        {
            weight = 0.0f;
        }

        // Preserve fine normal-map detail with a bounded first-order
        // correction to the irradiance, without another probe lookup.
        uint slope_index = rc_point.y * (last.x + 1u) + rc_point.x;
        float adjustment = float(dot(load_half(rc_grid[slope_index]).xyz, normal - other_normal));
        float4 incoming  = float4(tex_uav[rc_sample]);
        sum.rgb         += incoming.rgb * clamp(1.0f + adjustment * 0.8f, 0.4f, 1.6f) * weight;
        sum.a           += incoming.a * weight;
        total           += weight;
    }

    if (total < 0.4f)
    {
        // Only rejected pixels enter the exact gather.
        queue_edge(index, contact_edge_count, 0u, 1u);
        return;
    }
    tex_uav[pixel] = half4(sum / total);
}
#elif defined(RC_GGX_RESOLVE)
[numthreads(8, 8, 1)]
void main_cs(uint2 pixel : SV_DispatchThreadID)
{
    const uint stride = SPLIT_RC_CM1_STRIDE;
    if (pixel.x >= rc_width || pixel.y >= rc_height)
    {
        return;
    }

    uint index    = pixel.y * rc_width + pixel.x;
    float depth   = rc_depths[index];
    float3 normal = get_normal(pixel);
    if (depth == 0.0f || dot(normal, normal) < 1e-6f)
    {
        tex_uav[pixel] = 0.0f.xxxx;
        return;
    }

    // Reflections turn twice as fast as the surface normal. Tighten
    // the angular tolerance as the material approaches the glossy range.
    float roughness = saturate(gbuffer_unpack_material(tex_material[pixel]).r);
    float tolerance = lerp(0.005f, 0.038f, smoothstep(0.30f, 0.87f, roughness));

    // At unit view depth the ray varies linearly across the screen.
    // Project it onto the normal once to test the local plane using
    // only the depths already needed for the four grid samples.
    float2 pixel_step = float2(2.0f, -2.0f) / float2(rc_width, rc_height);
    float2 scale      = float2(get_projection_inverted()[0].x, get_projection_inverted()[1].y);
    float3 n          = (mul(float4(normal, 0.0f), get_view())).xyz;
    float2 ndc        = (float2(pixel) + 0.5f) * pixel_step - float2(1.0f, -1.0f);
    float projection  = dot(n.xy * scale, ndc - pass_float2(pass_split_rc::depth_jitter)) + n.z;
    float2 slope      = n.xy * scale * pixel_step;
    float plane_bias  = max(depth * 0.002f, 0.0001f);

    uint2 grid = pixel / stride;
    uint2 last = (uint2(rc_width, rc_height) - 1u) / stride;
    float2 f   = float2(pixel - grid * stride) / float(stride);
    float4 sum = 0.0f;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        uint2 corner    = uint2(i & 1u, i >> 1u);
        uint2 rc_point  = min(grid + corner, last);
        uint2 rc_sample = rc_point * stride;
        float2 axis     = select(corner == 1u, f, 1.0f - f);
        float z         = rc_depths[rc_sample.y * rc_width + rc_sample.x];

        // At grazing angles even adjacent pixels on a flat floor can
        // differ greatly in depth. Test distance to the receiver plane
        // and keep a looser depth limit to separate distant surfaces.
        float height          = abs(projection * (z - depth) + z * dot(slope, float2(rc_sample) - float2(pixel)));
        float relative        = max(height, abs(z - depth) * 0.05f) / plane_bias;
        float3 other          = get_normal(rc_sample);
        float other_roughness = gbuffer_unpack_material(tex_material[rc_sample]).r;
        float compatible      = saturate(1.0f - abs(roughness - other_roughness) / max(0.045f, 0.25f * roughness));
        float agreement       = compatible * saturate(1.0f - (1.0f - dot(normal, other)) / tolerance);
        float weight          = axis.x * axis.y * agreement / (1.0f + relative * relative * relative * relative);
        sum                  += load_half(rc_grid[rc_point.y * (last.x + 1u) + rc_point.x]) * weight;
    }

    if (sum.w >= 0.4f)
    {
        tex_uav[pixel] = half4(half3(sum.rgb / sum.w), 1.0h);
        return;
    }

    queue_edge(index, ggx_edge_count, 4u, 4u);
}
#else
#if defined(RC_PREVIEW)
static const uint gather_stride = 1u;
#elif defined(RC_GGX_GRID)
static const uint gather_stride = 3u;
#else
static const uint gather_stride = 0u;
#endif

SPLIT_RC_WAVE_SIZE
[numthreads(32, 1, 1)]
void main_cs(uint2 group : SV_GroupID)
{
    uint3 gid = gather_coordinates(group);
    // Specular also runs on paused frames, reset only its argument block.
    if (gather_stride == 3 && all(gid == 0))
    {
        rc_args[4]                = 0;
        rc_args[5]                = 1;
        rc_totals[ggx_edge_count] = 0;
    }
    uint2 pixel = gid.xy * gather_stride;
    if (gather_stride == 0u)
    {
        // Four independent pixels per group. Ignore padding in the last row.
        uint edge = gid.x + gid.y * (4u * edge_groups_per_row);
        if (edge >= rc_totals[ggx_edge_count])
        {
            return;
        }
        uint index = rc_edges[edge];
        pixel      = uint2(index % rc_width, index / rc_width);
    }
    if (pixel.x >= rc_width || pixel.y >= rc_height)
    {
        return;
    }

    const uint stride = SPLIT_RC_CM1_STRIDE;
    uint slot         = gid.y * ((rc_width + stride - 1) / stride) + gid.x;
    uint corner       = gid.z;
    Receiver receiver = rc_receivers[pixel.y * rc_width + pixel.x];
    float3 n          = get_normal(pixel);
    if (missed(receiver) || dot(n, n) < 1e-6f)
    {
        if (corner == 0)
        {
            if (gather_stride > 1u)
            {
                rc_grid[slot] = store_half(0.0f.xxxx);
            }
            else
            {
                tex_uav[pixel] = 0.0f.xxxx;
            }
        }
        return;
    }

    float3 eye       = get_camera_position();
    float3 pos       = receiver.position;
    float3 geometric = receiver_normal(receiver);
    bool preview     = gather_stride == 1u && pass_uint(pass_split_rc::mode) == split_rc_specular_preview;
    float3 view      = normalize(eye - pos);
    float3 normal    = normalize(n);
    float3 direction = reflect(-view, normal);
    float2 uv        = saturate(direction_uv(direction));
    float roughness  = saturate(gbuffer_unpack_material(tex_material[pixel]).r);
    float alpha      = roughness * roughness;
    float alpha2     = max(alpha * alpha, 1e-6f);
    // Edge repairs use the local hemisphere to avoid sharing a glossy
    // estimate with an incompatible normal, roughness or depth.
    float broad = gather_stride == 0u ? 1.0f : smoothstep(0.32f, 0.47f, roughness);
    float2 weights;
    uint2 lods  = probe_level_range(pos, eye, 12.0f, weights);
    int3 offset = int3(corner & 1u, (corner >> 1) & 1u, corner >> 2);

    float4 result = 0.0f;
    for (uint l = 0; l < 2; l++)
    {
        if (weights[l] <= 0.0f)
        {
            continue;
        }
        // Recheck local visibility along the actual reflection direction
        // before interpolating radiance from neighbouring probes.
        float occlusion = 0.0f;
        if (pass_uint(pass_split_rc::contact) != 0)
        {
            // Each corner checks one midpoint along the reflection
            // direction in screen space, then all eight share coverage.
            float start    = (float(corner) + 0.5f) / 8.0f;
            float distance = cm1_distance(lods[l]);
            uint2 blocker;
            occlusion      = cm1_occlusion(direction, pos, geometric, eye, distance, start, 1, blocker);
            occlusion      = max(occlusion, WaveReadLaneAt(occlusion, WaveGetLaneIndex() ^ (4)));
            occlusion      = max(occlusion, WaveReadLaneAt(occlusion, WaveGetLaneIndex() ^ (8)));
            occlusion      = max(occlusion, WaveReadLaneAt(occlusion, WaveGetLaneIndex() ^ (16)));
            if (occlusion >= 1.0f && preview)
            {
                result.w += weights[l];
                continue;
            }
        }
        // A narrow GGX lobe can fall between bin centres. Its weights
        // can all be tiny, but their scale cancels in the weighted mean.
        // Only zero support means no facing samples were available.
        float visibility = 1.0f - occlusion;
        float4 cone      = 0.0f;
        if (preview || broad < 1.0f)
        {
            float4 fine = specular_cone(pos, lods[l], offset, uv, normal, view, alpha2, preview, preview ? 1.0f : visibility);
            if (fine.w > 0.0f)
            {
                cone = float4(fine.rgb / fine.w, 1.0f) * (preview ? 1.0f : 1.0f - broad);
            }
        }
        if (!preview && cone.w < 1.0f)
        {
            float4 wide = ggx_hemisphere(pos, lods[l], offset, normal, view, alpha2, occlusion);
            if (wide.w > 0.0f)
            {
                cone += float4(wide.rgb / wide.w, 1.0f) * (1.0f - cone.w);
            }
        }
        if (preview)
        {
            cone.rgb *= visibility;
        }
        if (occlusion >= 1.0f)
        {
            cone.w = 1.0f;
        }
        result += cone * weights[l];
    }
    if (corner == 0)
    {
        if (gather_stride > 1u)
        {
            // Share only the incoming cone, never the material response.
            // A valid black hit must remain distinct from a missing probe.
            rc_grid[slot] = store_half(result.w > 1e-5f ? half4(half3(result.rgb / result.w), 1.0h) : 0.0f.xxxx);
            return;
        }

        // A newly allocated probe may have no valid facing directions.
        float3 fallback = preview ? 0.0f.xxx : tex.Load(int3(pixel, 0)).rgb;
        float3 incoming = result.w > 1e-5f ? result.rgb / result.w : fallback;
        tex_uav[pixel]  = float4(incoming, 1.0f);
    }
}
#endif
