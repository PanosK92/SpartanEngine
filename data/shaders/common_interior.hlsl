/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_INTERIOR
#define SPARTAN_COMMON_INTERIOR

// Opaque window materials opt in with an sRGB room atlas in emission slot 1.
// Slot 2 optionally selects glazing on a shared facade UV sheet. Each tile
// contains a 128x128 eligibility mask indexed by pane size in 2 cm steps.
// Its last texel lets the wide panes of the tile look into shops.
static const uint interior_atlas = material_texture_index_emission + 1;
static const uint interior_mask  = material_texture_index_emission + 2;

// Both triangles of an upright rectangular pane span the whole opening. Project
// their edges in metres, independent of winding, UV orientation and lot rotation.
// xy is the hit relative to the centre, zw is the full opening size.
float4 interior_pane(float3 right, float3 e1, float3 e2, float2 bary)
{
    float2 a = float2(dot(e1, right), e1.y);
    float2 b = float2(dot(e2, right), e2.y);
    float2 lo = min(0.0f, min(a, b));
    float2 hi = max(0.0f, max(a, b));
    return float4(a * bary.x + b * bary.y - 0.5f * (lo + hi), hi - lo);
}

float2 interior_uv_center(float2 a, float2 b, float2 c)
{
    return 0.5f * (min(a, min(b, c)) + max(a, max(b, c)));
}

// Eight cells per row with a gutter of a 32nd. Four rows of homes, four rows
// of shops. Cap the mip before
// neighbouring faces bleed together. The cutouts carry straight alpha.
float4 interior_sample(uint atlas, float row, float face, float2 uv, float mip)
{
    float2 tile_uv = (float2(face, row) + (8.0f + saturate(uv) * 240.0f) / 256.0f) / float2(8, 8);
    float4 value = material_textures[NonUniformResourceIndex(atlas)].SampleLevel(
        GET_SAMPLER(sampler_trilinear_clamp), tile_uv, max(mip, 0.0f));
    return float4(srgb_to_linear(value.rgb), value.a);
}

// The glass keeps its own depth, specular response and weather. Only the
// diffuse view through it and the radiance from lamps belong to the room.
void interior_shade(uint atlas, uint mask, float2 uv_center, float4 pane, float scale, float3 position, float3 normal, float3 direction,
    float footprint, float distance, inout float3 albedo, inout float3 radiance)
{
    // Use asset dimensions so a scaled instance keeps the same windows.
    float3 right = float3(-normal.z, 0, normal.x);
    float3 center = position - right * pane.x - float3(0, pane.y, 0);
    pane /= max(scale, 1e-4f);
    // a shop front is one wide pane behind its mullions
    bool shop = mask != 0u && pane.w > 1.2f && pane.w < 4.6f && pane.z > 1.0f && (pane.z >= pane.w || any(pane.zw > 2.5f));
    if (!shop && (any(pane.zw < 0.5f) || any(pane.zw > 2.5f) || pane.z >= pane.w))
        return;
    if (mask != 0u)
    {
        // A fan triangle from an arch can span the size of a window but has
        // a different UV centre. Reject it before projecting any room layers.
        // The facade layout is fixed. Streaming can replace the texture with
        // a smaller mip chain, but the UVs still address the same 8 x 4 tiles.
        const float2 grid = float2(8.0f, 4.0f);
        float2 tile = uv_center * grid;
        if (any(abs(frac(tile) - 0.5f) > 0.004f))
            return;
        float2 chart  = shop ? float2(127.0f, 127.0f) : round(pane.zw * 50.0f);
        float2 lookup = (floor(tile) + (chart + 0.5f) / 128.0f) / grid;
        if (material_textures[NonUniformResourceIndex(mask)].SampleLevel(
            GET_SAMPLER(sampler_point_clamp), lookup, 0.0f).r < 0.5f)
            return;
    }

    float3 ray = float3(dot(direction, right), direction.y, -dot(direction, normal));
    float fade = (1.0f - smoothstep(55.0f, 95.0f, distance)) * smoothstep(0.08f, 0.36f, ray.z);
    if (fade <= 0.0f)
        return;

    uint3 cell = asuint(int3(floor(center + 0.413f)));
    uint seed  = hash_mix(cell.x * 73856093u ^ cell.y * 19349663u ^ cell.z * 83492791u);
    float row  = float(seed & 3u);
    float flip = (seed & 4u) != 0u ? -1.0f : 1.0f;
    float bays = 1.0f;
    if (shop)
    {
        // the height of the pane in whole centimetres tells the trade
        row  = 4.0f + float(uint(round(pane.w * 100.0f)) & 3u);
        flip = 1.0f;
        bays = max(1.0f, round(pane.z / 4.2f));
    }
    float2 slope = ray.xy / ray.z;
    float2 p = pane.xy + float2(0.0f, shop ? 0.5f * pane.w + 0.12f : max(2.32f, pane.w + 0.04f) - 0.5f * pane.w);
    p.x *= flip;
    slope.x *= flip;

    // Intersect the camera ray with the first of the back, side and horizontal
    // planes. Distances are measured along the inward normal, in metres.
    // A shop is as wide as its front, the pictures repeat from bay to bay.
    const float2 size = shop ? float2(pane.z, max(2.9f, pane.w + 0.3f)) : float2(4.2f, 2.9f);
    const float depth = 3.8f;
    float2 origin = p / size + float2(0.5f, 0.0f);
    float2 delta  = slope / size;
    float2 exits  = abs(step(0.0f, delta) - origin) / max(abs(delta), 1e-6f);
    float z       = min(depth, min(exits.x, exits.y));
    float2 hit    = origin + delta * z;
    float bay     = min(floor(saturate(hit.x) * bays), bays - 1.0f);
    float face    = fmod(bay, 2.0f) > 0.5f ? 7.0f : 0.0f;
    float2 st     = float2(hit.x * bays - bay, 1.0f - hit.y);
    if (z < depth && exits.x < exits.y)
    {
        face = delta.x < 0.0f ? 1.0f : 2.0f;
        st.x = delta.x < 0.0f ? z / depth : 1.0f - z / depth;
    }
    else if (z < depth)
    {
        face = delta.y < 0.0f ? 3.0f : 4.0f;
        st.y = delta.y < 0.0f ? 1.0f - z / depth : z / depth;
    }

    // SampleLevel is relative to the first resident mip. Compute the footprint
    // in the original 2048-wide atlas, then remove the levels already skipped.
    uint width, height, levels;
    material_textures[NonUniformResourceIndex(atlas)].GetDimensions(0, width, height, levels);
    float base_mip = log2(2048.0f / float(width));
    float mip = log2(max(footprint * (240.0f / size.y) / max(scale, 1e-4f), 1e-4f));
    float room_mip = min(mip, 4.0f) - base_mip;
    float3 room = interior_sample(atlas, row, face, st, room_mip).rgb;
    [unroll]
    for (uint i = 0; i < 2; i++)
    {
        float layer_z = depth * (i == 0 ? 0.65f : 0.25f);
        if (layer_z < z)
        {
            float2 xy = origin + delta * layer_z;
            float stand  = min(floor(saturate(xy.x) * bays), bays - 1.0f);
            float across = xy.x * bays - stand;
            across       = fmod(stand, 2.0f) > 0.5f ? 1.0f - across : across;
            float4 layer = interior_sample(atlas, row, 5.0f + i, float2(across, 1.0f - xy.y), room_mip);
            room = lerp(room, layer.rgb, layer.a);
        }
    }

    float2 curtain_uv = (pane.xy + 0.12f * ray.xy / ray.z) / (pane.zw * float2(1.25f, -1.0f)) + 0.5f;
    float4 curtain = interior_sample(atlas, float((seed >> 3u) & 3u), 7.0f, curtain_uv, min(mip + 1.2f, 4.0f) - base_mip);
    room = lerp(room * (1.0f - 0.45f * z / depth), curtain.rgb, shop ? 0.0f : curtain.a);

    float brightness = shop ? 1.35f : lerp(0.65f, 1.0f, hash_unit_high24(seed));
    albedo = lerp(albedo, albedo * 0.10f + room * (0.38f * brightness), fade);
    if (buffer_frame.cluster_light_count > 0u && (light_parameters[0].flags & 1u) != 0u)
    {
        // A little indirect sky light reaches the back wall even when the
        // shutters shade the pane. Some rooms switch on warm lamps at dusk.
        float elevation = -light_parameters[0].direction.y;
        float3 fill = get_sun_radiance() * saturate(elevation) * 0.021f;
        if (shop || (seed & 32u) != 0u)
        {
            float dusk = 1.0f - smoothstep(-0.08f, 0.15f, elevation);
            fill += (shop ? float3(1.6f, 1.2f, 0.8f) : float3(1.0f, 0.58f, 0.28f)) * photometric_to_radiometric(5.0f) * dusk;
        }
        radiance += room * fill * (brightness * fade);
    }
}
#endif
