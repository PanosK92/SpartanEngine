// Copyright(c) 2015-2027 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
#ifndef SPARTAN_COMMON_VEGETATION
#define SPARTAN_COMMON_VEGETATION

// Building volumes rise from their base. A low branch bends around a wall,
// a high one can ride over the roof. Test the final wind-displaced position.
static const float vegetation_contact_band = 0.32f;

bool near_vegetation_blockers(float3 p, float radius)
{
    float reach = radius + vegetation_contact_band * 1.733f;
    return buffer_frame.vegetation_blocker_count != 0u &&
        all(p >= buffer_frame.vegetation_blocker_min - reach) &&
        all(p <= buffer_frame.vegetation_blocker_max + reach);
}

float3 vegetation_box_position(VegetationBlocker box, float3 p)
{
    float3 d = p - box.center.xyz;
    return float3(dot(d, box.right.xyz), dot(d, box.up.xyz), dot(d, box.forward.xyz));
}

float3 vegetation_face_distances(VegetationBlocker box, float3 p)
{
    return float3(abs(p.x) - box.right.w, p.y - box.up.w, abs(p.z) - box.forward.w);
}

// A leaf that reaches into the watched car goes under its floor, a plant cannot grow through a door.
void clear_car_cabin(inout float3 position_world)
{
    VegetationBlocker box = buffer_frame.car_cabin;
    if (box.center.w <= 0.0f)
        return;

    float3 p = vegetation_box_position(box, position_world);
    if (all(abs(p) < float3(box.right.w, box.up.w, box.forward.w)))
        position_world -= box.up.xyz * (p.y + box.up.w + 0.02f);
}

void bend_around_buildings(inout float3 position_world)
{
    clear_car_cabin(position_world);
    if (!near_vegetation_blockers(position_world, 0.0f))
        return;

    for (uint i = 0; i < buffer_frame.vegetation_blocker_count; ++i)
    {
        VegetationBlocker box = buffer_frame.vegetation_blockers[i];
        float3 p = vegetation_box_position(box, position_world);
        float3 face = vegetation_face_distances(box, p);
        float nearest = max(face.x, max(face.y, face.z));
        if (nearest >= vegetation_contact_band || p.y < -box.up.w)
            continue;

        // Compress the canopy into a narrow layer outside the surface. Retain
        // depth between leaves and blend adjacent faces at eaves and corners
        // so neighbouring vertices of a leaf card move together.
        float depth = vegetation_contact_band - nearest;
        float push = depth * depth / (depth + 0.20f);
        float3 weights = smoothstep(nearest - 0.72f, nearest, face);
        float3 direction = (p.x < 0.0f ? -weights.x : weights.x) * box.right.xyz
                         + weights.y * box.up.xyz
                         + (p.z < 0.0f ? -weights.z : weights.z) * box.forward.xyz;
        position_world += direction * push * box.center.w * saturate((p.y + box.up.w) * 4.0f);
    }
}

// A meshlet behind the wall at rest can emerge above it after contact. Bound
// each correction by the deepest point of the wind-expanded sphere.
float vegetation_blocker_padding(float3 center, float radius)
{
    if (!near_vegetation_blockers(center, radius))
        return 0.0f;

    float padding = 0.0f;
    for (uint i = 0; i < buffer_frame.vegetation_blocker_count; ++i)
    {
        VegetationBlocker box = buffer_frame.vegetation_blockers[i];
        float3 p = vegetation_box_position(box, center);
        float3 face = vegetation_face_distances(box, p);
        float nearest = max(face.x, max(face.y, face.z));
        float limit = min(box.right.w, min(box.forward.w, 2.0f * box.up.w));
        float depth = vegetation_contact_band - max(nearest - radius - padding, -limit);
        padding += 1.733f * max(depth, 0.0f) * box.center.w;
    }
    return padding;
}
#endif
