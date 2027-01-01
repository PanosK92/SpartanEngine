// Copyright(c) 2015-2027 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
#ifndef SPARTAN_COMMON_CAR_CABIN
#define SPARTAN_COMMON_CAR_CABIN

// The inside of the watched car: the fitted chassis hulls, limited to the part people sit in.
// Needs grass_bodies bound, see SubmitCarRendering for where both come from.
#include "common_vegetation.hlsl"
#include "grass_body.hlsl"

bool near_car_cabin(float3 p, float reach)
{
    VegetationBlocker box = buffer_frame.car_cabin;
    return box.center.w > 0.0f && all(abs(vegetation_box_position(box, p)) < float3(box.right.w, box.up.w, box.forward.w) + reach);
}

// skin is how deep a point has to be before it counts, push is the shortest way out through a side, the roof or the floor
bool car_cabin_contains(float3 p, float skin, out float3 push)
{
    push = 0.0f;
    if (!near_car_cabin(p, 0.0f))
        return false;

    GrassBody body = grass_body_load(0u);
    float3 local   = grass_body_local(p - body.center.xyz, body);
    [loop] for (uint hull = 0; hull < (uint)body.center.w; ++hull)
    {
        float4 descriptor = grass_bodies[body.offset + 4 + hull];
        uint first        = (uint)descriptor.x;
        uint count        = (uint)descriptor.y;
        float nearest     = -1000.0f;
        float3 normal     = float3(0.0f, 1.0f, 0.0f);
        bool inside       = count > 0u;
        [loop] for (uint face = 0; face < count; ++face)
        {
            float4 plane   = grass_bodies[body.offset + 4 + GRASS_BODY_HULLS + first + face];
            float distance = dot(plane.xyz, local) + plane.w;
            if (distance > -skin)
            {
                inside = false;
                break;
            }
            // the faces between two hulls lead further into the car
            if (distance > nearest && abs(plane.z) < 0.8f)
            {
                nearest = distance;
                normal  = plane.xyz;
            }
        }
        if (inside)
        {
            push = grass_body_world(normal, body) * -nearest;
            return true;
        }
    }
    return false;
}

bool car_cabin_contains(float3 p, float skin)
{
    float3 push;
    return car_cabin_contains(p, skin, push);
}

// the stretch of a ray that runs through the cabin, x >= y when it misses
float2 car_cabin_interval(float3 origin, float3 direction)
{
    VegetationBlocker box = buffer_frame.car_cabin;
    if (box.center.w <= 0.0f)
        return 0.0f;

    float3 start  = vegetation_box_position(box, origin);
    float3 along  = float3(dot(direction, box.right.xyz), dot(direction, box.up.xyz), dot(direction, box.forward.xyz));
    along         = select(abs(along) < 1e-5f, 1e-5f, along);
    float3 extent = float3(box.right.w, box.up.w, box.forward.w);
    float3 a      = (-extent - start) / along;
    float3 b      = ( extent - start) / along;
    float3 lo     = min(a, b);
    float3 hi     = max(a, b);
    float2 limits = float2(max(max(lo.x, lo.y), max(lo.z, 0.0f)), min(hi.x, min(hi.y, hi.z)));
    if (limits.x >= limits.y)
        return 0.0f;

    GrassBody body = grass_body_load(0u);
    float3 o       = grass_body_local(origin - body.center.xyz, body);
    float3 d       = grass_body_local(direction, body);
    float2 result  = 0.0f;
    // twice, the hulls are not sorted along the ray
    [loop] for (uint i = 0; i < 2u * (uint)body.center.w; ++i)
    {
        float4 descriptor = grass_bodies[body.offset + 4 + i % (uint)body.center.w];
        uint first        = (uint)descriptor.x;
        uint count        = (uint)descriptor.y;
        float2 span       = limits;
        [loop] for (uint face = 0; face < count && span.x < span.y; ++face)
        {
            float4 plane = grass_bodies[body.offset + 4 + GRASS_BODY_HULLS + first + face];
            float facing = dot(plane.xyz, d);
            float height = dot(plane.xyz, o) + plane.w;
            if (abs(facing) < 1e-5f)
                span.y = height > 0.0f ? span.x : span.y;
            else if (facing > 0.0f)
                span.y = min(span.y, -height / facing);
            else
                span.x = max(span.x, -height / facing);
        }
        if (count == 0u || span.x >= span.y)
            continue;
        if (result.x >= result.y)
            result = span;
        else if (span.x <= result.y + 0.12f && span.y >= result.x - 0.12f)
            result = float2(min(result.x, span.x), max(result.y, span.y));
        else if (span.y - span.x > result.y - result.x)
            result = span;
    }
    return result;
}
#endif
