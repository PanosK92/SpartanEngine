/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// Split Radiance Cascades
// https://github.com/entropylost/chandra
// Keys wrap in C0 before shifting so parent grids stay aligned across zero.
#ifndef SPARTAN_SPLIT_RC
#define SPARTAN_SPLIT_RC
#include "common.hlsl"

// Merge and gather exchange directional samples across one 32-lane wave.
#if defined(API_D3D12) && defined(SP_WAVE32)
    #define SPLIT_RC_WAVE_SIZE [WaveSize(32)]
#else
    #define SPLIT_RC_WAVE_SIZE
#endif

#define SPLIT_RC_NUM_CASCADES (4)
#define SPLIT_RC_MAX_PROBES (131072)   // c0 capacity and probe array stride
#define SPLIT_RC_HASH_SLOTS (4 * SPLIT_RC_MAX_PROBES)   // low occupancy for linear probing
// direction bins of a c0 probe (8 x 4, equal area); 4 times more each cascade up, while a
// cascade has about 4 times fewer probes on screen, so the bin stride stays constant
#define SPLIT_RC_BASE_DIRECTIONS (32)
#define SPLIT_RC_CM1_STRIDE (3u)
#define SPLIT_RC_BINS_PER_CASCADE (SPLIT_RC_MAX_PROBES * SPLIT_RC_BASE_DIRECTIONS)

#define SPLIT_RC_TOTAL_BINS (SPLIT_RC_NUM_CASCADES * SPLIT_RC_BINS_PER_CASCADE)
#define SPLIT_RC_MERGED_BINS ((SPLIT_RC_TOTAL_BINS - SPLIT_RC_BINS_PER_CASCADE) / 4)

// one 6x6 octahedral irradiance map plus a one-texel border per c0 probe
#define SPLIT_RC_TILE_SIZE 8
#define SPLIT_RC_TILES_PER_ROW 512

// high water mark, dropped allocations, free count, allocation cursor
// reuse the last cursor for next_max_cascade_ray_direction after allocation
#define SPLIT_RC_COUNTERS_PER_CASCADE (4)
#define SPLIT_RC_RAY_OFFSET_COUNTER ((SPLIT_RC_NUM_CASCADES - 1) * SPLIT_RC_COUNTERS_PER_CASCADE + 3)

// One previous hit per 4x4 pixel tile in sparse mode.
#define SPLIT_RC_BOUNCE_STRIDE 4u

#define rc_width  pass_uint(pass_split_rc::width)
#define rc_height pass_uint(pass_split_rc::height)

static const uint split_rc_ray_rate_full      = 0;
static const uint split_rc_ray_rate_half      = 1;
static const uint split_rc_ray_rate_quarter   = 2;
static const uint split_rc_ray_rate_double    = 3;
static const uint split_rc_multibounce_sparse = 1;
static const uint split_rc_multibounce_fine   = 3;
static const uint split_rc_specular_preview   = 3;
static const uint SPLIT_RC_FEEDBACK_OFFSET    = SPLIT_RC_MERGED_BINS;

struct Receiver
{
    float3 position;
    uint normal;
};

struct SavedHit
{
    uint instance;
    uint primitive;
    float2 bary;
    uint vertex_offset;
    uint index_offset;
    uint material;
    uint back_face;
};

// The RHI looks up structured buffers by slot. Keep these clear of the
// decals, rain and dirt SRVs used when evaluating ray hits.
RWStructuredBuffer<uint>         rc_keys           : register(u96);
RWStructuredBuffer<uint>         rc_indices        : register(u67);
RWStructuredBuffer<uint>         rc_probes         : register(u97);
RWStructuredBuffer<uint>         rc_life           : register(u98);
RWStructuredBuffer<uint>         rc_free_list      : register(u71);
RWStructuredBuffer<uint>         rc_rays           : register(u72);
RWStructuredBuffer<uint>         rc_totals         : register(u73);
RWStructuredBuffer<float4>       rc_fluence        : register(u74);
RWStructuredBuffer<float>        rc_counts         : register(u75);
RWStructuredBuffer<float>        rc_quality        : register(u76);
RWStructuredBuffer<uint>         rc_votes          : register(u77);
RWStructuredBuffer<uint2>        rc_merged         : register(u78);
RWStructuredBuffer<Receiver>     rc_receivers      : register(u79);
RWStructuredBuffer<float>        rc_depths         : register(u99);
RWStructuredBuffer<SavedHit>     rc_hits           : register(u81);
RWStructuredBuffer<uint>         rc_heads          : register(u82);
RWStructuredBuffer<uint2>        rc_links          : register(u83);
RWStructuredBuffer<float4>       rc_colors         : register(u84);
RWStructuredBuffer<uint>         rc_edges          : register(u85);
RWStructuredBuffer<uint2>        rc_grid           : register(u86);
RWStructuredBuffer<uint>         rc_args           : register(u87);

// C1 and C2 occupy only 1/4 and 1/16 of their vote and quality strides.
// Their unused upper halves hold one sky miss count per C0 probe, with the
// same reset, lifetime and decay as the total number of C0 observations.
uint sky_vote_index(uint probe)
{
    const uint half_stride = SPLIT_RC_MAX_PROBES / 2;
    uint cascade           = 1u + probe / half_stride;
    return cascade * SPLIT_RC_MAX_PROBES + half_stride + probe % half_stride;
}

bool split_rc_full_coverage(uint rate)
{
    return rate == split_rc_ray_rate_full || rate == split_rc_ray_rate_double;
}

uint2 store_half(float4 value)
{
    uint4 packed = f32tof16(clamp(value, -65504.0f, 65504.0f));
    return packed.xy | (packed.zw << 16);
}

float4 load_half(uint2 value)
{
    return f16tof32(uint4(value & 65535u, value >> 16));
}

bool missed(Receiver receiver)
{
    return asuint(receiver.position.x) == 0x7f800000u;
}

Receiver empty_receiver()
{
    Receiver receiver = { asfloat(0x7f800000u).xxx, 0u };
    return receiver;
}

uint pack_probe_key(int3 cell, uint lod)
{
    uint x = uint(cell.x) & 0x1FF;
    uint y = uint(cell.y) & 0x1FF;
    uint z = uint(cell.z) & 0x1FF;
    return (x << 23) | (y << 14) | (z << 5) | (lod + 1);
}

void unpack_probe_key(uint key, out uint3 cell, out uint lod)
{
    cell.x = (key >> 23) & 0x1FF;
    cell.y = (key >> 14) & 0x1FF;
    cell.z = (key >> 5) & 0x1FF;
    lod    = (key & 0x1F) - 1;
}

// yesod rand; each component depends on the preceding update
uint3 pcg3d(uint3 v)
{
    v    = v * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    return v;
}

uint hash_uint(uint key)
{
    return pcg3d(uint3(0, key, 937)).x;
}

// Algorithm 2; lambert cylindrical equal-area projection around Z
// a band of unit sphere between two heights spans 2 pi times the height
// difference; equal steps in z and azimuth give each bin 4 pi / (cols * rows)
// steradians; this matters for the equal weights in the 2x2 cone average
// https://mathworld.wolfram.com/ArchimedesHat-BoxTheorem.html
//
// c0 is 8 x 4 and every cascade up doubles both, so a bin (x, y) splits into the
// 2 x 2 bins (2x..2x+1, 2y..2y+1) of the cascade above
uint2 cascade_bin_grid(uint cascade)
{
    return uint2(8u << cascade, 4u << cascade);
}

float2 direction_uv(float3 d)
{
    // metal's fast atan2 can turn (-0, +1, 0) into an azimuth of -pi/2
    // adjacent floor triangles can differ only in the sign bit of zero
    // decoding that azimuth sends both the ray and the gather below the floor
    // preserve the quadrant before packing and give the poles a fixed azimuth
    float phi = all(d.xy == 0.0f) ? 0.0f : atan2(d.y, d.x);
    return float2(frac(phi / (2.0f * 3.14159265359f)), d.z * 0.5f + 0.5f);
}

// morton order; removing the two low bits gives the containing cone's
// index directly, so the four values averaged by merge are consecutive
uint interleave_bits(uint x)
{
    x = (x | (x << 4)) & 0x0f0fu;
    x = (x | (x << 2)) & 0x3333u;
    return (x | (x << 1)) & 0x5555u;
}

uint compact_bits(uint x)
{
    x &= 0x5555u;
    x = (x | (x >> 1)) & 0x3333u;
    x = (x | (x >> 2)) & 0x0f0fu;
    return (x | (x >> 4)) & 0xffu;
}

uint dir_to_bin(float2 uv, uint2 grid)
{
    float2 below_grid = asfloat(asuint(float2(grid)) - 1u);
    uint2 xy          = uint2(uv * below_grid);
    return interleave_bits(xy.x) | (interleave_bits(xy.y) << 1);
}

// share the inverse between the continuous ray sampler and the bin centres
// used in shading; rotating only one of them changes the cosine weights
float3 uv_to_dir(float2 uv)
{
    float phi = uv.x * 2.0f * 3.14159265359f;
    float z   = uv.y * 2.0f - 1.0f;
    float r   = sqrt(max(0.0f, 1.0f - z * z));
    return float3(r * cos(phi), r * sin(phi), z);
}

float3 bin_to_dir(uint bin, uint2 grid)
{
    uint2 xy = uint2(compact_bits(bin), compact_bits(bin >> 1));
    return uv_to_dir((float2(xy) + 0.5f) / float2(grid));
}

float3 receiver_normal(Receiver receiver)
{
    return uv_to_dir(float2(receiver.normal & 65535u, receiver.normal >> 16) / 65535.0f);
}

// Start R2 at zero and apply one random shift to the entire sequence.
// Orient one direction from each antipodal pair toward the receiver.
// https://github.com/entropylost/chandra/blob/main/src/algorithm/trace.rs
float3 ray_direction(uint index, uint tick, float3 normal)
{
    float2 r2     = float2(index * uint2(3242174889u, 2447445413u)) * 2.3283064365386963e-10f;
    float2 jitter = float2(pcg3d(uint3(tick, 29, 968)).xy) * 2.3283064365386963e-10f;
    float2 uv     = frac(r2 + jitter);
    float3 dir    = uv_to_dir(float2(uv.x * 0.5f, uv.y));
    return dot(dir, normal) < 0.0f ? -dir : dir;
}

// yesod offset_ray; shift by representable steps except very near zero
// the offset applies only to the origin, never to probe lookup positions
float3 offset_ray(float3 p, float3 n)
{
    int3 delta     = int3(1024.0f * n);
    float3 shifted = asfloat(asint(p) + select(p < 0.0f, -delta, delta));
    return select(abs(p) < (1.0f / 32.0f), p + n * (1.0f / 65536.0f), shifted);
}

// c0 is the first cutoff in world units; each later cutoff is four times farther
uint hit_cascade(float t, float c0)
{
    float cascade = ceil(max(0.5f * log2(t / c0), 0.0f));
    return uint(min(cascade, float(SPLIT_RC_NUM_CASCADES - 1)));
}

float level_voxel_size(float rc_base, uint level)
{
    return rc_base * float(1u << level);
}

// Screen-space contact radius only. World rays must still see occluders
// inside this interval, including surfaces absent from the depth buffer.
float cm1_distance(uint lod)
{
    return (pass_uint(pass_split_rc::contact) != 0 ? 1.0f : 0.0f) * level_voxel_size(0.1f, lod);
}

// the first four rows of each 8x8 tile hold the 32 bins in morton order
uint2 cm1_texel(uint direction)
{
    return uint2(direction & 7u, direction >> 3u);
}

// The finer grid assigns the ray range. Both grids receive the same rays
// and the gather applies their weights.
// https://github.com/entropylost/chandra/blob/main/src/cache.rs
uint2 probe_level_range(float3 pos, float3 eye, float radius, out float2 weights)
{
    float3 d = abs(pos - eye);
    // Keep nearby points on LOD zero and reserve the empty key at the far end.
    float index = clamp(log2(max(max(d.x, d.y), d.z) / radius), -0.9f, 30.0f);

    // keep the grid and the blend on the same side of each power of two
    // just below 12 m the coarse grid has nearly all the weight
    // at exactly 12 m fract resets to zero and the first grid gets full weight
    // ceil would still select the fine grid for that one position
    // floor plus one makes the coarse grid the first grid at the boundary
    uint lod = min(uint(floor(index) + 1.0f), 30u);

    // Start the first overlap at 9.6 m so the coarse grid has sampled
    // small lights by the time it takes over at 12 m.
    float w = min(1.0f, (1.0f - frac(index)) / log2(1.25f));
    weights = float2(w, 1.0f - w);
    return uint2(lod, min(lod + 1, 30u));
}

// Reserve consecutive R2 indices for each selected receiver.
uint primary_ray_count()
{
    return pass_uint(pass_split_rc::rate) == split_rc_ray_rate_double ? 2u : 1u;
}

// Counting and tracing must visit exactly the same receivers. Keep one
// diagonal of each quad at half rate and rotate through its four corners
// at quarter rate. Stagger the quads so neighboring tiles sample different
// positions on the same update.
uint2 primary_pixel(uint2 tile, uint phase)
{
    if (split_rc_full_coverage(pass_uint(pass_split_rc::rate)))
    {
        return tile;
    }
    if (pass_uint(pass_split_rc::rate) == split_rc_ray_rate_half)
    {
        return uint2(tile.x * 2u + ((tile.y ^ phase) & 1u), tile.y);
    }

    uint corner = (phase ^ hash_uint(tile.x + tile.y * rc_width)) & 3u;
    return tile * 2u + uint2((corner ^ (corner >> 1u)) & 1u, corner >> 1u);
}

// Resolving a saved hit overwrites it with a receiver. Only read slots
// written by the preceding trace, including after a convergence pause.
// Sparse mode still selects one of the sixteen pixels per 4x4 block.
uint2 secondary_pixel(uint2 tile, uint frame)
{
    const uint stride = SPLIT_RC_BOUNCE_STRIDE;
    bool sparse       = pass_uint(pass_split_rc::multibounce) == split_rc_multibounce_sparse;
    if (split_rc_full_coverage(pass_uint(pass_split_rc::rate)))
    {
        uint2 offset = uint2(frame % stride, (frame / stride) % stride);
        return sparse ? tile * stride + offset : tile;
    }

    uint previous = (pass_uint(pass_split_rc::phase) - 1u) & 15u;
    if (sparse)
    {
        // Choose a sub-tile once per complete primary sampling cycle.
        bool quarter = pass_uint(pass_split_rc::rate) == split_rc_ray_rate_quarter;
        uint2 size   = uint2(stride / 2u, quarter ? stride / 2u : stride);
        uint index   = previous / (quarter ? 4u : 2u);
        tile         = tile * size + uint2(index % size.x, index / size.x);
    }
    return primary_pixel(tile, previous);
}

// Keep the full and sparse grids at their original density. Fine halves the
// spacing for insertion, lifetime tracking, lookup and ray deposition together.
uint secondary_lod(float3 pos, float3 eye)
{
    float2 weights;
    uint primary = probe_level_range(pos, eye, 12.0f, weights).x;
    uint bias = pass_uint(pass_split_rc::multibounce) == split_rc_multibounce_fine ? 1u : 2u;
    return min(primary + bias, 30u);
}

static uint merged_offset(uint cascade)
{
    return (cascade - 1) * (SPLIT_RC_BINS_PER_CASCADE / 4);
}

float3 primary_probe_position(Receiver receiver)
{
    return receiver.position + receiver_normal(receiver) * (0.01f * level_voxel_size(0.1f, 0u));
}

uint nearest_probe(float3 pos, uint lod)
{
    return pack_probe_key(int3(floor(pos / level_voxel_size(0.1f, lod))), lod);
}

// section 6; an 8x8 tile holds 6x6 directions and a border for bilinear filtering
uint2 irradiance_tile(uint probe)
{
    return uint2(probe % SPLIT_RC_TILES_PER_ROW, probe / SPLIT_RC_TILES_PER_ROW) * SPLIT_RC_TILE_SIZE;
}

float2 oct_fold(float2 v)
{
    return (1.0f - abs(v.yx)) * select(v >= 0.0f, 1.0f.xx, -1.0f.xx);
}

float2 irradiance_uv(float3 normal)
{
    float2 v = normal.xy / max(dot(abs(normal), 1.0f.xxx), 1e-8f);
    if (normal.z < 0.0f)
    {
        v = oct_fold(v);
    }
    return v * 0.5f + 0.5f;
}

float3 irradiance_direction(uint2 texel)
{
    // octahedral edges fold back onto themselves in reverse order; use the
    // corresponding interior texel for the border, including the four corners
    uint2 source = texel;
    if (source.x == 0 || source.x == 7)
    {
        source = uint2(clamp(source.x, 1u, 6u), 7 - source.y);
    }
    if (source.y == 0 || source.y == 7)
    {
        source = uint2(7 - source.x, clamp(source.y, 1u, 6u));
    }
    float2 v = (float2(source) - 0.5f) / 3.0f - 1.0f;
    float z  = 1.0f - abs(v.x) - abs(v.y);
    if (z < 0.0f)
    {
        v = oct_fold(v);
    }
    return normalize(float3(v, z));
}

Receiver make_receiver(float3 position, float3 normal)
{
    uint2 packed      = uint2(round(saturate(direction_uv(normal)) * 65535.0f));
    Receiver receiver = { position, packed.x | (packed.y << 16) };
    return receiver;
}

uint find_probe_index(uint cascade, uint key)
{
    uint slot = hash_uint(key);
    for (uint i = 0; i < SPLIT_RC_HASH_SLOTS; ++i)
    {
        uint address = cascade * SPLIT_RC_HASH_SLOTS + ((slot + i) & (SPLIT_RC_HASH_SLOTS - 1));
        uint stored  = rc_keys[address];
        if (stored == key)
        {
            return rc_indices[address];
        }
        if (!stored)
        {
            break;
        }
    }
    return SPLIT_RC_MAX_PROBES;
}

// Readers run only after the insertion dispatch. A loser never waits on the
// winning lane to publish its payload, even when both share one SIMD group.
bool claim(uint cascade, uint key, out uint address)
{
    uint slot = hash_uint(key);
    address   = 0;
#ifndef __spirv__
    [allow_uav_condition]
#endif
    for (uint i = 0; i < SPLIT_RC_HASH_SLOTS; ++i)
    {
        address = cascade * SPLIT_RC_HASH_SLOTS + ((slot + i) & (SPLIT_RC_HASH_SLOTS - 1));
        uint stored;
        InterlockedCompareExchange(rc_keys[address], 0u, key, stored);
        if (!stored || stored == key)
        {
            return stored == 0;
        }
    }
    InterlockedAdd(rc_totals[cascade * 4 + 1], 1u);
    return false;
}

void insert_probe(uint cascade, uint key)
{
    uint address;
    if (!claim(cascade, key, address))
    {
        return;
    }
    uint cursor;
    InterlockedAdd(rc_totals[cascade * 4 + 3], 1u, cursor);
    if (cursor >= rc_totals[cascade * 4 + 2])
    {
        InterlockedAdd(rc_totals[cascade * 4 + 1], 1u);
        rc_indices[address] = SPLIT_RC_MAX_PROBES;
        return;
    }
    uint start = cascade * SPLIT_RC_MAX_PROBES;
    uint index = rc_free_list[start + cursor];
    rc_probes[start + index]  = key;
    rc_indices[address]       = index;
}

uint2 primary_size()
{
    uint rate = pass_uint(pass_split_rc::rate);
    return uint2(split_rc_full_coverage(rate) ? rc_width : (rc_width + 1) / 2, rate == split_rc_ray_rate_quarter ? (rc_height + 1) / 2 : rc_height);
}

uint2 secondary_size()
{
    return pass_uint(pass_split_rc::multibounce) == 1 ? (uint2(rc_width, rc_height) + 3) / 4 : primary_size();
}
#endif
