/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the dirt on the occupied car, deposited grain by grain on the cpu (CarDirt.cpp) into the texels of its rain atlas
// a texel is a few millimetres of paint holding a deposit, the pixel resolves it into grains finer than the texel, so the
// dirt reads as overspray: a few specks where little landed, a speckled haze, and a crust once enough has built up
// requires common_rain.hlsl, the atlas mapping is the one the car's water uses
#ifndef SPARTAN_CAR_DIRT
#define SPARTAN_CAR_DIRT

Texture2D<uint> tex_car_dirt_color : register(t90); // rgb sqrt encoded albedo and coverage, 8 bits each
Texture2D<uint> tex_car_dirt_state : register(t91); // wet until in 1/16 s of the dirt clock << 8 | coarseness
Texture2D<uint> tex_car_dirt_wear  : register(t93); // paint cut depth | groove direction << 8 | strands << 16 | rust << 24

// the last stretch of drying, where the dark wet sheen fades into the pale crust
static const float car_dirt_dry_seconds = 50.0f;
// metres between the strands of a scuff, each strand a groove the grit or the edge that did it ploughed
static const float car_wear_pitch = 0.00055f;

bool car_dirt_active()
{
    return buffer_frame.car_dirt.y > 0.0f && buffer_frame.rain_car_atlas.w > 0.0f;
}

float4 car_dirt_unpack(uint packed)
{
    float4 c = float4(packed & 0xffu, (packed >> 8) & 0xffu, (packed >> 16) & 0xffu, packed >> 24) / 255.0f;
    c.rgb *= c.rgb;
    return c;
}

// one octave of grains, every cell holds at most one, density decides how many cells have one and how big they are
// slope is the tilt of the grain cap the pixel sits on, in cell units of the projection plane
float car_dirt_grains(float2 q, float cell, float density, uint salt, inout float2 slope)
{
    float2 g     = q / cell;
    int2 base    = int2(floor(g));
    float cover  = 0.0f;
    float chance = saturate(density * 1.6f);
    [unroll]
    for (int y = -1; y <= 1; y++)
    {
        [unroll]
        for (int x = -1; x <= 1; x++)
        {
            int2 c   = base + int2(x, y);
            uint h   = rain_hash_u(uint2(c) + uint2(salt * 7919u, salt * 104729u));
            float4 r = float4(h & 0xffu, (h >> 8) & 0xffu, (h >> 16) & 0xffu, h >> 24) / 255.0f;
            if (r.w >= chance)
                continue;

            float2 centre = float2(c) + 0.5f + (r.xy - 0.5f) * 0.9f;
            float radius  = (0.26f + 0.44f * r.z) * (0.7f + 0.65f * density);
            float2 d      = (g - centre) / radius;
            float grain   = saturate((1.0f - dot(d, d)) * 3.0f);
            if (grain > cover)
            {
                cover = grain;
                slope = d * grain;
            }
        }
    }
    return cover;
}

// the strands of a scrape, parallel grooves along dir in the projection plane, strands is the share of lanes that hold one
// returns how deep into its groove the pixel sits, slope is the rate the groove deepens across, per lane width
float car_wear_strands(float2 q, float2 dir, float strands, out float slope)
{
    slope        = 0.0f;
    float2 perp  = float2(-dir.y, dir.x);
    float along  = dot(q, dir);
    float across = dot(q, perp) / car_wear_pitch;
    float lane   = floor(across);
    uint h       = rain_hash_u(uint2(int2(lane, 0)) + uint2(7919u, 104729u));
    float4 r     = float4(h & 0xffu, (h >> 8) & 0xffu, (h >> 16) & 0xffu, h >> 24) / 255.0f;
    if (r.w >= strands)
        return 0.0f;

    // a v shaped groove off the lane centre, broken where the edge that cut it skipped over the paint
    float x      = frac(across) - 0.5f - (r.x - 0.5f) * 0.4f;
    float w      = 0.1f + 0.3f * r.y;
    float groove = saturate(1.0f - (x / w) * (x / w));
    float run    = sin(along * (700.0f + 1500.0f * r.z) + r.x * 40.0f) * 0.5f + 0.5f;
    float broken = smoothstep(0.1f, 0.35f, run + r.y * 0.4f);
    float scale  = broken * (0.45f + 0.55f * r.z);
    slope        = abs(x) < w ? -2.0f * x / (w * w) * scale : 0.0f;
    return groove * scale;
}

float car_dirt_layers(float2 atlas, float2 q, float3 n, uint axis, float3x3 r, float footprint, float rinsed,
    inout float3 albedo, inout float3 normal, inout float roughness, inout float metalness, inout float occlusion, inout float3 emission)
{
    // the deposit and the damage, bilinear so the fields follow the spray and the strokes instead of the texel grid
    int2 texel = int2(floor(atlas));
    float2 f   = atlas - 0.5f;
    int2 t0    = int2(floor(f));
    float2 w   = f - floor(f);
    float4 wt  = float4((1.0f - w.x) * (1.0f - w.y), w.x * (1.0f - w.y), (1.0f - w.x) * w.y, w.x * w.y);
    uint4 wear = uint4(tex_car_dirt_wear.Load(int3(t0, 0)), tex_car_dirt_wear.Load(int3(t0 + int2(1, 0), 0)), tex_car_dirt_wear.Load(int3(t0 + int2(0, 1), 0)), tex_car_dirt_wear.Load(int3(t0 + int2(1, 1), 0)));
    float4 cuts = float4(wear & 0xffu) / 255.0f;
    float cut   = dot(wt, cuts);

    // the paint the scrape cut into, the clearcoat hazes, the basecoat shows chalky, then the grey primer and the steel
    float lines    = 0.0f;
    float stripped = 0.0f;
    if (cut > 0.004f)
    {
        // the grain of the texel cut deepest, so a stroke keeps its direction up to its edge
        float4 weighted = cuts * wt;
        uint pick       = weighted.x >= max(weighted.y, max(weighted.z, weighted.w)) ? 0u : (weighted.y >= max(weighted.z, weighted.w) ? 1u : (weighted.z >= weighted.w ? 2u : 3u));
        float angle     = float((wear[pick] >> 8) & 0xffu) / 256.0f * 3.14159265f;
        float2 dir      = float2(cos(angle), sin(angle));
        float strands   = dot(wt, float4((wear >> 16) & 0xffu) / 255.0f);
        float rust      = dot(wt, float4(wear >> 24) / 255.0f);

        float slope      = 0.0f;
        float strand     = car_wear_strands(q, dir, saturate(strands), slope);
        float resolved_w = saturate(car_wear_pitch / max(footprint, 1e-6f) * 0.8f - 0.3f);
        lines            = lerp(saturate(strands) * 0.35f, strand, resolved_w);
        float haze       = saturate(cut * 3.0f) * (0.3f + 0.7f * saturate(strands));
        // a groove reaches its full depth at its bottom, strands finer than the pixel expose the layers by the share of it they cover
        float groove     = saturate(cut * 1.25f + cut * cut * 0.35f);
        float depth      = groove * lerp(1.0f, strand, resolved_w);
        float exposed    = lerp(saturate(strands) * 0.6f, 1.0f, resolved_w);
        float basecoat   = smoothstep(0.2f, 0.35f, depth) * exposed;
        float primer     = smoothstep(0.5f, 0.65f, depth) * exposed;
        float steel      = smoothstep(0.78f, 0.9f, depth) * exposed;

        // the clearcoat a scrape roughens scatters the light, it reads pale over any colour
        float lum        = dot(albedo, float3(0.2126f, 0.7152f, 0.0722f));
        float3 chalk     = albedo * 0.55f + lum * 0.25f + 0.06f;
        float3 cut_color = lerp(lerp(chalk, float3(0.42f, 0.42f, 0.4f), primer), float3(0.62f, 0.62f, 0.63f), steel);
        float rusted     = rust * saturate(steel + haze * 0.25f);
        float3 rust_tint = lerp(float3(0.2f, 0.07f, 0.025f), float3(0.42f, 0.17f, 0.06f), rain_hash(int2(floor(q / 0.0012f)), 31u));

        albedo    = lerp(albedo, lerp(albedo, lum.xxx, 0.5f) * 0.8f + 0.14f, haze * 0.5f);
        albedo    = lerp(albedo, cut_color, basecoat);
        albedo    = lerp(albedo, rust_tint, rusted);
        roughness = lerp(roughness, 0.45f, haze * 0.6f);
        roughness = lerp(roughness, lerp(0.65f, 0.3f, steel), basecoat);
        roughness = lerp(roughness, 0.9f, rusted);
        metalness = lerp(metalness, 0.0f, basecoat * (1.0f - steel));
        metalness = lerp(metalness, 1.0f, steel * (1.0f - rusted));
        metalness = lerp(metalness, 0.0f, rusted);

        // the grooves tilt the normal across the stroke, they read as fine lines in the highlight
        float2 perp  = float2(-dir.y, dir.x);
        float3 tilt  = mul(rain_lift(perp * (slope * 0.03f * saturate(cut * 2.0f) * resolved_w), axis, n), r);
        normal       = normalize(normal + tilt);
        occlusion   *= 1.0f - 0.15f * lines * cut;
        stripped     = saturate(haze * 0.5f + lines * saturate(cut * 4.0f) + basecoat);
    }

    float4 d00 = car_dirt_unpack(tex_car_dirt_color.Load(int3(t0, 0)));
    float4 d10 = car_dirt_unpack(tex_car_dirt_color.Load(int3(t0 + int2(1, 0), 0)));
    float4 d01 = car_dirt_unpack(tex_car_dirt_color.Load(int3(t0 + int2(0, 1), 0)));
    float4 d11 = car_dirt_unpack(tex_car_dirt_color.Load(int3(t0 + int2(1, 1), 0)));
    float mass = dot(wt, float4(d00.a, d10.a, d01.a, d11.a));
    if (mass < 0.004f)
        return stripped;

    float3 color = (d00.rgb * (wt.x * d00.a) + d10.rgb * (wt.y * d10.a) + d01.rgb * (wt.z * d01.a) + d11.rgb * (wt.w * d11.a)) / mass;
    uint state   = tex_car_dirt_state.Load(int3(texel, 0));
    float coarse = float(state & 0xffu) / 255.0f;
    float wet    = saturate((float(state >> 8) / 16.0f - buffer_frame.car_dirt.x) / car_dirt_dry_seconds);

    // grains, a fine powder octave and a coarser one of crumbs and droplets, both finer than a texel
    // powder scatters far more light than the paint it hides, a thin layer already greys the paint out
    float density   = 1.0f - exp(-mass * 2.6f);
    float cell_fine = lerp(0.0007f, 0.0013f, coarse);
    float cell_big  = lerp(0.0015f, 0.0036f, coarse);
    float2 slope_fine = 0.0f;
    float2 slope_big  = 0.0f;
    float fine = car_dirt_grains(q, cell_fine, density, 3u, slope_fine);
    float big  = car_dirt_grains(q, cell_big, density * lerp(0.35f, 0.85f, coarse), 11u, slope_big);
    float grains = 1.0f - (1.0f - fine) * (1.0f - big);

    // grains smaller than the pixel average out to the share of the paint they hide
    float expected  = saturate(density * 1.15f);
    float resolved  = saturate(cell_fine / max(footprint, 1e-6f) * 0.8f - 0.3f);
    float film      = smoothstep(0.6f, 1.0f, mass);
    float coverage  = max(lerp(expected, grains, resolved), film);
    // a thin powder is a haze, it takes a thick layer to hide the paint completely
    coverage       *= lerp(0.78f, 1.0f, saturate(coarse * 2.0f + mass));
    // mud settles into the grooves first, a scratch reads as a dark line through a light film
    coverage        = max(coverage, lines * saturate(mass * 3.0f) * saturate(cut * 2.0f));
    // The script commits the wash after the last panel is rinsed. Reveal each
    // cleaned panel as the jets pass it, leaving the underlying scratches intact.
    coverage       *= 1.0f - rinsed;

    // dry crumbs stand proud of the paint, wet slurry levels into a smooth skin
    float resolved_big = saturate(cell_big / max(footprint, 1e-6f) * 0.8f - 0.3f);
    float2 relief      = (slope_big * resolved_big * coarse + slope_fine * resolved * 0.4f) * lerp(0.45f, 0.12f, wet);
    float3 tilt        = mul(rain_lift(relief, axis, n), r);
    normal             = normalize(normal - tilt * coverage);

    // every crumb its own shade, water fills the pores so wet dirt is darker and glossy until it dries pale and matte
    float variation      = rain_hash(int2(floor(q / cell_big)), 23u);
    float3 dry           = color * lerp(0.82f, 1.16f, variation);
    float3 dirt          = dry * lerp(1.0f, 0.42f, wet);
    float dirt_roughness = lerp(lerp(0.7f, 0.95f, coarse), 0.2f, wet);
    albedo     = lerp(albedo, dirt, coverage);
    roughness  = lerp(roughness, dirt_roughness, coverage);
    metalness  = lerp(metalness, 0.0f, coverage);
    occlusion *= 1.0f - 0.2f * coverage * coarse * (1.0f - wet);
    emission  *= 1.0f - coverage;
    return max(coverage, stripped);
}

float2 car_wash_noise(float2 p)
{
    int2 c   = int2(floor(p));
    float2 f = smoothstep(0.0f, 1.0f, frac(p));
    return lerp(lerp(rain_hash2(c, 71u), rain_hash2(c + int2(1, 0), 71u), f.x),
                lerp(rain_hash2(c + int2(0, 1), 71u), rain_hash2(c + int2(1, 1), 71u), f.x), f.y);
}

// A passing gantry leaves a clear film or a layer of soap. Only soap masks the clearcoat
// and blocks light through glass. Neither changes the stored rain, dirt or paint damage.
float car_wash_apply(float front, float2 bed, float2 q, float3 n, uint axis, float3x3 r, float footprint,
    inout float3 albedo, inout float3 normal, inout float roughness, inout float metalness, inout float3 emission)
{
    uint mode  = uint(buffer_frame.rain_car_micro.w);
    float2 uv  = axis == 0u ? q.yx : q;
    // Prewash and dryer leave water on the tail side. The foamer and rinse leave
    // soap on the nose side. Between them the brushes work a fully soaped body.
    float water = buffer_frame.car_dirt.w * ((mode == 1u || mode == 5u) ? 1.0f - front : 1.0f);
    float soap  = buffer_frame.car_dirt.z * (mode == 3u ? 1.0f : ((mode == 2u || mode == 4u) ? front : 0.0f));
    if (max(water, soap) <= 0.0f)
        return 0.0f;

    // The film pools on horizontal panels and drains in long irregular runs down the sides.
    float side = 1.0f - smoothstep(0.4f, 0.95f, abs(n.y));
    float2 flow = uv;
    flow.x += (bed.y - 0.5f) * 0.016f;
    flow.y += axis == 1u ? 0.0f : buffer_frame.car_dirt.x * 0.024f;
    float2 runs = car_wash_noise(flow * float2(37.0f, lerp(37.0f, 4.5f, side)));
    float2 fine = car_wash_noise(flow * float2(104.0f, lerp(104.0f, 12.0f, side)));
    float depth = 0.35f * bed.x + 0.45f * runs.x + 0.20f * fine.x;
    float foam  = soap * smoothstep(0.085f + 0.09f * side, 0.46f, depth);

    // Resolve individual little caps up close, averaging their highlights into
    // the milky surface when the projected pixel grows larger than a bubble.
    float resolved = saturate(0.008f / max(footprint, 1e-5f) - 0.45f);
    float2 caps = 0.0f;
    float bubbles = car_dirt_grains(q, 0.008f, 0.52f, 41u, caps);
    float2 ripple = (runs - 0.5f) * float2(0.065f, 0.025f);
    float2 slope = (axis == 0u ? ripple.yx : ripple) + caps * (0.17f * resolved);
    normal = normalize(normal - mul(rain_lift(slope, axis, n), r) * max(water, foam));
    albedo *= 1.0f - 0.12f * water;
    roughness = lerp(roughness, min(roughness, 0.045f), water);
    float light = 0.82f + 0.25f * depth + (bubbles - 0.5f) * 0.10f * resolved;
    albedo = lerp(albedo, float3(0.77f, 0.85f, 0.89f) * light, foam);
    roughness = lerp(roughness, 0.32f + 0.24f * fine.y, foam);
    metalness *= 1.0f - foam;
    emission  *= 1.0f - foam;
    return foam;
}

// Returns the share of the clearcoat hidden by deposits or damage, zero off the car's exterior.
float car_dirt_apply(float3 position, float3 geometric_normal, float footprint, inout float3 albedo, inout float3 normal, inout float roughness, inout float metalness, inout float occlusion, inout float3 emission, bool film_only = false)
{
    // the same mapping as rain_car(), car local, the face the normal looks along
    float3x3 r = float3x3(buffer_frame.rain_vehicle_axis[0].xyz, buffer_frame.rain_vehicle_axis[1].xyz, buffer_frame.rain_vehicle_axis[2].xyz);
    float3 p   = mul(r, position - buffer_frame.rain_car_origin.xyz);
    float3 n   = mul(r, geometric_normal);
    float3 a   = abs(n);
    uint axis  = a.x > a.y ? (a.x > a.z ? 0u : 2u) : (a.y > a.z ? 1u : 2u);
    float nd   = axis == 0u ? n.x : (axis == 1u ? n.y : n.z);
    float pd   = axis == 0u ? p.x : (axis == 1u ? p.y : p.z);
    uint face  = axis * 2u + (nd < 0.0f ? 1u : 0u);

    float s     = buffer_frame.rain_car_box.w;
    float4 rect = buffer_frame.rain_car_faces[face];
    float2 q    = rain_plane(p, axis);
    float2 uv   = (q - rain_plane(buffer_frame.rain_car_box.xyz, axis)) / s + 1.0f;
    if (any(uv < 1.0f) || any(uv >= rect.zw - 1.0f))
        return 0.0f;

    float2 atlas = rect.xy + uv;
    int2 texel   = int2(floor(atlas));
    if (abs(pd - tex_car_rain_surface.Load(int3(texel, 0))) > 0.015f)
        return 0.0f;

    uint mode = uint(buffer_frame.rain_car_micro.w);
    float2 bed = 0.0f;
    float front = 0.0f;
    [branch]
    if (mode != 0u)
    {
        // Same horizontal heading as the body profile, even when the suspension pitches the car.
        float z = dot((position - buffer_frame.rain_car_origin.xyz).xz, r[2].xz) / max(length(r[2].xz), 0.001f);
        bed = car_wash_noise((axis == 0u ? q.yx : q) * 8.5f);
        front = smoothstep(-0.08f, 0.08f, z - buffer_frame.rain_car_micro.z + (bed.x - 0.5f) * 0.16f);
    }
    float rinsed = mode == 4u ? 1.0f - front : 0.0f;
    // Forward glass shares the exterior atlas but does not bind the paint or scuff textures.
    float dirt = 0.0f;
    if (!film_only)
        dirt = car_dirt_layers(atlas, q, n, axis, r, footprint, rinsed, albedo, normal, roughness, metalness, occlusion, emission);
    [branch]
    if (mode != 0u)
    {
        float foam = car_wash_apply(front, bed, q, n, axis, r, footprint, albedo, normal, roughness, metalness, emission);
        dirt = lerp(dirt, 1.0f, foam);
    }
    return dirt;
}
#endif
