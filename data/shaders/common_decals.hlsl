/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// Receiver-scoped projection: no depth bias, floating polygons, UV seams or opposite-side bleed.
#ifndef SPARTAN_DECALS
#define SPARTAN_DECALS
#include "terrain_deformation.hlsl"

float decal_height(float2 p, float seed, float grass, uint kind)
{
    if (kind == 1)
    {
        // Broken parallel gouges along projector Y, with tapered, uneven ends.
        float lane = floor(p.x * 9.0f);
        float random = frac(sin(lane * 127.1f + seed * 17.7f) * 43758.5453f);
        float streak_distance = abs(frac(p.x * 9.0f + 0.06f * sin(p.y * 11.0f + seed)) - 0.5f);
        float ends = 1.0f - smoothstep(0.35f + random * 0.35f, 0.95f, abs(p.y));
        float edges = 1.0f - smoothstep(0.65f, 1.0f, abs(p.x));
        float broken = smoothstep(-0.65f, 0.1f, sin(p.y * (17.0f + random * 20.0f) + lane + seed));
        return (1.0f - smoothstep(0.06f, 0.19f, streak_distance)) * ends * edges * lerp(0.3f, 1.0f, broken);
    }
    float angle = atan2(p.y, p.x);
    float rim = 0.69f + 0.10f * sin(angle * 7.0f + seed) + 0.06f * sin(angle * 13.0f - seed);
    float blob = saturate((rim - length(p)) * 7.0f);
    float grain = 0.65f + 0.20f * sin(p.x * 43.0f + seed) * sin(p.y * 37.0f - seed);
    float fibers = pow(saturate(sin(p.x * 55.0f + sin(p.y * 9.0f + seed) * 2.0f)), 4.0f);
    return blob * lerp(grain, 0.35f + fibers * 0.65f, grass);
}

float apply_decals(uint2 range, float3 position, float3 geometric_normal, float3 ray_dir, float3 dpdx, float3 dpdy,
    inout float3 albedo, inout float3 normal, inout float roughness, inout float metalness,
    inout float occlusion, inout float3 emission)
{
    float coverage_total = 0.0f;
    [loop] for (uint i = 0; i < min(range.y, (uint)decal_max_per_receiver); ++i)
    {
        DecalParameters d = decals[range.x + i];
        float3 q = mul(float4(position, 1.0f), d.world_to_decal).xyz;
        float3 gx = float3(d.world_to_decal[0][0], d.world_to_decal[1][0], d.world_to_decal[2][0]);
        float3 gy = float3(d.world_to_decal[0][1], d.world_to_decal[1][1], d.world_to_decal[2][1]);
        float3 gz = float3(d.world_to_decal[0][2], d.world_to_decal[1][2], d.world_to_decal[2][2]);
        float facing = smoothstep(0.15f, 0.65f, dot(geometric_normal, normalize(gz)));
        if (any(abs(q) > 1.0f) || facing == 0.0f) continue;
        if (d.kind == 2)
        {
            if (d.source_material == 0xffffffffu) continue;
            DeformationField field;
            field.texture_index = get_material_texture_index(d.source_material, material_texture_index_packed);
            if (field.texture_index == 0u || !material_parameters[d.source_material].has_texture_height()) continue;
            field.depth = d.surface.y;
            field.dx = float2(dot(dpdx, gx), dot(dpdx, gy)) * 0.5f;
            field.dy = float2(dot(dpdy, gx), dot(dpdy, gy)) * 0.5f;
            float2 slope = float2(dot(ray_dir, gx), dot(ray_dir, gy)) * (0.5f / max(-dot(ray_dir, geometric_normal), 0.2f));
            float offset;
            float2 uv = deformation_intersect(field, q.xy * 0.5f + 0.5f, slope, 0.0f, offset);
            if (offset >= 0.0f) continue;

            // Convert UV derivatives of the displaced height back to a world-space slope.
            uint width, height;
            material_textures[NonUniformResourceIndex(field.texture_index)].GetDimensions(width, height);
            float2 e = max(1.0f / float2(width, height), max(abs(field.dx), abs(field.dy)));
            float du = field.height_at(uv + float2(e.x,0)) - field.height_at(uv - float2(e.x,0));
            float dv = field.height_at(uv + float2(0,e.y)) - field.height_at(uv - float2(0,e.y));
            float3 grad = (du * gx / e.x + dv * gy / e.y) * 0.25f;
            grad -= geometric_normal * dot(grad, geometric_normal);
            float pressure = saturate(-offset / field.depth);
            float blend = smoothstep(0.0f, 0.18f, pressure) * facing * d.color.a * (1.0f - smoothstep(0.65f, 1.0f, abs(q.z)));
            normal = normalize(normal - grad * blend);
            albedo = lerp(albedo, d.color.rgb * (1.0f - 0.45f * pressure), blend);
            roughness = lerp(roughness, d.surface.x, blend * pressure);
            occlusion *= 1.0f - 0.48f * blend * pressure;
            coverage_total += (1.0f - coverage_total) * blend;
            continue;
        }
        // Evaluate footprint explicitly: derivatives inside divergent decal bounds are undefined.
        float footprint = max(length(float2(dot(dpdx, gx), dot(dpdx, gy))),
                              length(float2(dot(dpdy, gx), dot(dpdy, gy))));
        // four taps around the point for the slope, the height itself last
        const float e = 0.006f;
        float h = 0.0f;
        float2 slope = 0.0f;
        [loop] for (uint tap = 0; tap < 5; ++tap)
        {
            float side = tap == 4 ? 0.0f : ((tap & 1u) != 0u ? -e : e);
            h = decal_height(q.xy + (tap < 2 ? float2(side, 0) : float2(0, side)), d.surface.z, d.surface.w, d.kind);
            slope += tap == 4 ? float2(0, 0) : (tap < 2 ? float2(sign(side) * h, 0) : float2(0, sign(side) * h));
        }
        slope /= 2.0f * e;
        float coverage = smoothstep(0.0f, max(0.08f, footprint * 5.0f), h);
        float alpha = saturate(d.color.a * coverage * facing * (1.0f - smoothstep(0.65f, 1.0f, abs(q.z))));
        float3 gradient = (slope.x * gx + slope.y * gy) * d.surface.y;
        gradient -= geometric_normal * dot(gradient, geometric_normal);
        float3 deposit_color = d.color.rgb;
        float deposit_roughness = d.surface.x;
        if (d.source_material != 0xffffffffu)
        {
            MaterialParameters source = material_parameters[d.source_material];
            float2 uv = q.xy * 0.5f + (d.use_texture_alpha != 0u ? float2(0.5f, 0.5f) : frac(d.surface.z * float2(0.37f, 0.73f)));
            float2 dx = float2(dot(dpdx, gx), dot(dpdx, gy)) * 0.5f;
            float2 dy = float2(dot(dpdy, gx), dot(dpdy, gy)) * 0.5f;
            if (source.has_texture_albedo())
            {
                float4 texel = material_textures[NonUniformResourceIndex(get_material_texture_index(d.source_material, material_texture_index_albedo))].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv, dx, dy);
                if (source.is_albedo_srgb()) texel.rgb = srgb_to_linear(texel.rgb);
                deposit_color = lerp(deposit_color, texel.rgb * source.color.rgb, 0.65f);
                // Authored alpha textures can supply arbitrary decal shapes (impacts, logos, etc.).
                if (d.use_texture_alpha != 0u)
                {
                    alpha = saturate(d.color.a * texel.a * source.color.a * facing * (1.0f - smoothstep(0.65f, 1.0f, abs(q.z))));
                    deposit_color = texel.rgb * source.color.rgb * d.color.rgb;
                }
            }
            if (source.has_texture_normal())
            {
                float2 xy = material_textures[NonUniformResourceIndex(get_material_texture_index(d.source_material, material_texture_index_normal))].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv, dx, dy).xy * 2.0f - 1.0f;
                float3 grain = normalize(gx) * xy.x + normalize(gy) * xy.y;
                gradient -= (grain - geometric_normal * dot(grain, geometric_normal)) * 0.25f;
            }
        }
        coverage_total += (1.0f - coverage_total) * alpha;
        float detail_fade = 1.0f - smoothstep(0.03f, 0.15f, footprint);
        normal = normalize(normal - gradient * alpha * detail_fade);
        albedo = lerp(albedo, deposit_color * lerp(0.72f, 1.12f, h), alpha);
        roughness = lerp(roughness, deposit_roughness, alpha);
        metalness = lerp(metalness, d.kind == 1 ? 0.65f : 0.0f, alpha);
        occlusion *= 1.0f - alpha * h * 0.12f;
        emission *= 1.0f - alpha;
    }
    return coverage_total;
}
#endif
