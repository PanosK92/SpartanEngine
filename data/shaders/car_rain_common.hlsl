/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/


#include "common.hlsl"
#include "common_water_drops.hlsl"

// The outermost layer of each projection is baked once when a body is installed.
// Entries pack height, signed normal, map ownership, shelter and convexity.
StructuredBuffer<uint2> rain_geometry : register(t75);
StructuredBuffer<uint> rain_paint     : register(t76);
[[vk::image_format("r32ui")]] RWTexture2D<uint> tex_car_dirt_color_uav : register(u90);
[[vk::image_format("r32ui")]] RWTexture2D<uint> tex_car_dirt_state_uav : register(u91);
[[vk::image_format("r32ui")]] RWTexture2D<uint> tex_car_dirt_wear_uav  : register(u92);

// Low byte of the dirt state. The upper 24 bits remain the drying deadline.
float dirt_coarse(uint state) { return float(state & 63u) / 63.0f; }
uint dirt_grain(float coarse, uint layer) { return uint(saturate(coarse) * 63.0f + 0.5f) | (layer << 6u); }
uint dirt_layer(uint state) { return (state >> 6u) & 3u; }

// Rain and wheel impacts share a single free list. Allocation and release
// are separated by dispatch boundaries so an incoming splash never reuses
// a particle whose sediment or spatial links are still being read.
struct RainParticle
{
    float3 position;
    float mass;
    float3 velocity;
    float seed;
    float steer;
    float course;
    float remaining;
    uint face;
    float3 lean;
    float radius;
};

struct RainLoad
{
    float3 color;
    float mass;
    float coarse;
};

RWStructuredBuffer<RainParticle> rain_particles : register(u77);
RWStructuredBuffer<uint> rain_pool : register(u78);
RWStructuredBuffer<RainLoad> rain_loads : register(u80);

static const uint rain_none = 0xffffffffu;

#if defined(SPAWN) || defined(RAIN_WIPE) || defined(CAR_DEPOSIT)
uint rain_allocate()
{
    uint slot;
    InterlockedAdd(rain_pool[0], 1u, slot);
    if (slot < CAR_RAIN_CAPACITY)
        return rain_pool[slot + 1u];
    InterlockedAdd(rain_pool[0], 0xffffffffu);
    return rain_none;
}
#endif

uint rain_width()  { return uint(buffer_frame.rain_car_atlas.x); }
float rain_pitch() { return buffer_frame.rain_car_box.w; }
uint rain_axis_u(uint axis) { return axis == 0u ? 1u : 0u; }
uint rain_axis_v(uint axis) { return axis == 2u ? 1u : 2u; }

uint2 rain_cell(uint texel)
{
    texel &= 0xffffffu;
    return uint2(texel % rain_width(), texel / rain_width());
}

uint2 rain_geometry_at(uint2 cell) { return rain_geometry[cell.y * rain_width() + cell.x]; }
bool rain_windshield(uint2 cell) { return ((rain_geometry_at(cell).y >> 24u) & 3u) == 3u; }
uint rain_kind(uint2 cell)
{
    // Both glass (3) and paint (1) own their surface on this face.
    uint kind = (rain_geometry_at(cell).y >> 24u) & 3u;
    return (kind & 1u) != 0u ? 1u : kind;
}
float rain_shelter(uint2 cell) { return float((rain_geometry_at(cell).y >> 26u) & 7u) / 7.0f; }
float rain_convexity(uint2 cell) { return float(rain_geometry_at(cell).y >> 29u) / 7.0f; }

float3 rain_normal(uint2 cell)
{
    uint n = rain_geometry_at(cell).y;
    float3 decoded = float3(int3(n << 24u, n << 16u, n << 8u) >> 24);
    return decoded * rsqrt(max(1.0f, dot(decoded, decoded)));
}

uint rain_face(float3 n)
{
    float3 a = abs(n);
    uint axis = a.x > a.y ? (a.x > a.z ? 0u : 2u) : (a.y > a.z ? 1u : 2u);
    return axis * 2u + (n[axis] < 0.0f ? 1u : 0u);
}

float2 rain_uv(uint face, float3 p)
{
    uint axis = face / 2u;
    float3 v = (p - buffer_frame.rain_car_box.xyz) / rain_pitch();
    return float2(v[rain_axis_u(axis)], v[rain_axis_v(axis)]) + 1.0f;
}

bool rain_locate(uint face, float3 p, out uint2 cell, out float2 offset)
{
    float4 rect = buffer_frame.rain_car_faces[face];
    float2 uv = rain_uv(face, p);
    cell = uint2(rect.xy + floor(uv));
    offset = frac(uv) - 0.5f;
    return all(uv >= 0.0f) && all(uv < rect.zw);
}

float rain_depth(uint2 cell, uint axis, float2 offset, float3 n)
{
    float height = asfloat(rain_geometry_at(cell).x);
    if (abs(n[axis]) < 0.25f)
        return height;
    return height - rain_pitch() * dot(offset, float2(n[rain_axis_u(axis)], n[rain_axis_v(axis)])) / n[axis];
}

float3 rain_position(uint face, uint2 cell, float2 offset)
{
    uint axis = face / 2u;
    float2 uv = (float2(cell) - buffer_frame.rain_car_faces[face].xy - 0.5f + offset) * rain_pitch();
    float3 p = buffer_frame.rain_car_box.xyz;
    p[rain_axis_u(axis)] += uv.x;
    p[rain_axis_v(axis)] += uv.y;
    p[axis] = rain_depth(cell, axis, offset, rain_normal(cell));
    return p;
}

// Reconstruct the local tangent plane under the contact patch. A move may
// cross a map edge once, but cannot jump to a different panel across a gap.
bool rain_project(inout uint face, inout float3 p, out uint2 cell, out float3 normal)
{
    normal = 0.0f;
    cell = 0u;
    [unroll]
    for (uint attempt = 0u; attempt < 2u; ++attempt)
    {
        float2 offset;
        if (!rain_locate(face, p, cell, offset))
            return false;
        uint kind = rain_kind(cell);
        if (kind == 0u)
            return false;
        normal = rain_normal(cell);
        uint axis = face / 2u;
        float depth = rain_depth(cell, axis, offset, normal);
        if (abs(depth - p[axis]) > 0.015f)
            return false;
        p[axis] = depth;
        if (kind == 1u)
            return true;
        face = rain_face(normal);
    }
    return false;
}
