/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_TERRAIN_DEFORMATION
#define SPARTAN_TERRAIN_DEFORMATION

#include "common_resources.hlsl"

// tire ruts, see terrain_deformation.h, the field holds the signed ground offset in metres, negative in a
// rut and positive on the soil pushed up beside it, physics reads the same numbers on the cpu
static const float terrain_deformation_cell = 0.0625f;
// the ruts are drawn deeper than the physics pressed them, a few centimetres of real sinkage barely reads on screen
static const float terrain_deformation_visual_scale = 3.5f;
// deepest rut and highest berm the field can hold, see depth_max and berm_high in terrain_deformation.cpp
static const float terrain_deformation_depth_max = 0.25f;
static const float terrain_deformation_berm_max  = 0.12f;

bool terrain_deformation_overlaps(float2 xz_min, float2 xz_max)
{
    float4 bounds = buffer_frame.terrain_deformation_bounds;
    return buffer_frame.terrain_deformation.w > 0.5f && all(xz_max >= bounds.xy) && all(xz_min <= bounds.zw);
}

float terrain_deformation_offset(float2 world_xz)
{
    float4 field = buffer_frame.terrain_deformation;
    if (!terrain_deformation_overlaps(world_xz, world_xz))
    {
        return 0.0f;
    }
    // the storage wraps, so the far edge of the window aliases the near one, the last metre fades out
    float window  = 1.0f / field.z;
    float2 inside = min(world_xz - field.xy, field.xy + window - world_xz);
    float edge    = saturate(min(inside.x, inside.y) - 0.5f);

    // frac keeps the coordinate small, a few km from the origin a raw uv runs out of sampler precision
    float2 uv = frac(world_xz * field.z);
    return tex_terrain_deformation.SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), uv, 0.0f) * edge;
}

// d offset / d xz, central differences over one cell
float2 terrain_deformation_gradient(float2 world_xz)
{
    float e  = terrain_deformation_cell;
    float dx = terrain_deformation_offset(world_xz + float2(e, 0.0f)) - terrain_deformation_offset(world_xz - float2(e, 0.0f));
    float dz = terrain_deformation_offset(world_xz + float2(0.0f, e)) - terrain_deformation_offset(world_xz - float2(0.0f, e));
    return float2(dx, dz) / (2.0f * e);
}

// the direction across the track, the field bends hardest across a rut and not at all along it, so it is the
// axis of the largest curvature, sampled about half a tire wide so the flat floor still sees the walls
float2 terrain_deformation_across(float2 world_xz)
{
    float r   = 0.12f;
    float c   = terrain_deformation_offset(world_xz) * 2.0f;
    float fxx = terrain_deformation_offset(world_xz + float2(r, 0.0f)) + terrain_deformation_offset(world_xz - float2(r, 0.0f)) - c;
    float fzz = terrain_deformation_offset(world_xz + float2(0.0f, r)) + terrain_deformation_offset(world_xz - float2(0.0f, r)) - c;
    float fxz = (terrain_deformation_offset(world_xz + float2(r, r)) - terrain_deformation_offset(world_xz + float2(r, -r))
               - terrain_deformation_offset(world_xz + float2(-r, r)) + terrain_deformation_offset(world_xz - float2(r, r))) * 0.25f;
    float angle = 0.5f * atan2(2.0f * fxz, fxx - fzz);
    return float2(cos(angle), sin(angle));
}

// tread lugs pressed into a rut floor, 1 where a lug pushed the soil down, rows across the tire are staggered
float terrain_deformation_tread(float2 world_xz, float2 along, float2 across)
{
    float u   = dot(world_xz, along) / 0.07f;
    float v   = dot(world_xz, across) / 0.055f;
    float lug = frac(u + floor(v) * 0.5f);
    float row = frac(v);
    return smoothstep(0.0f, 0.12f, lug) * (1.0f - smoothstep(0.45f, 0.57f, lug)) * smoothstep(0.08f, 0.2f, row) * (1.0f - smoothstep(0.8f, 0.92f, row));
}

// The scrolling physical field and fine, projected material heights use the same
// ray crossing. Texture zero selects the physical field. Heights are in metres.
struct DeformationField
{
    uint texture_index;
    float depth;
    float2 dx, dy;

    float height_at(float2 p)
    {
        if (texture_index == 0)
            return terrain_deformation_offset(p) * terrain_deformation_visual_scale;
        float h = material_textures[NonUniformResourceIndex(texture_index)].SampleGrad(GET_SAMPLER(sampler_bilinear_clamp), p, dx, dy).a;
        return (h - 1.0f) * depth;
    }
};

float2 deformation_intersect(DeformationField field, float2 origin, float2 slope, float top, out float offset)
{
    static const int steps = 24;
    float height_previous  = top;
    float2 previous        = origin - slope * top;
    float field_previous   = field.height_at(previous);
    // Untouched texels cover most of a projected print.
    if (top == 0.0f && field_previous >= 0.0f)
    {
        offset = 0.0f;
        return origin;
    }
    for (int i = 1; i <= steps; i++)
    {
        float t      = (float)i / (float)steps;
        float height = lerp(top, -field.depth, t);
        float2 p     = origin - slope * height;
        float sample_height = field.height_at(p);
        if (height <= sample_height)
        {
            // the crossing between the last two samples
            float above = height_previous - field_previous;
            float below = sample_height - height;
            float w     = above / max(above + below, 1e-5f);
            float2 hit  = lerp(previous, p, w);
            offset      = field.height_at(hit);
            return hit;
        }
        height_previous = height;
        field_previous  = sample_height;
        previous        = p;
    }

    offset = field.height_at(origin);
    return origin;
}

// view_dir points from the camera to the pixel. Return the visible xz and
// the physical (unamplified) offset used by the tire and vegetation shaders.
float2 terrain_deformation_parallax(float3 position, float3 view_dir, out float offset)
{
    offset = 0.0f;
    float top = terrain_deformation_berm_max * terrain_deformation_visual_scale;
    DeformationField field = (DeformationField)0;
    field.depth = terrain_deformation_depth_max * terrain_deformation_visual_scale;
    float2 slope = view_dir.xz / max(-view_dir.y, 0.2f);
    float2 start = position.xz - slope * top;
    float2 end   = position.xz + slope * field.depth;
    if (!terrain_deformation_overlaps(min(start, end), max(start, end)))
        return position.xz;
    float2 hit = deformation_intersect(field, position.xz, slope, top, offset);
    offset /= terrain_deformation_visual_scale;
    return hit;
}

#endif
