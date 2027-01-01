// Copyright(c) 2015-2027 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#ifndef COMMON_ROAD_H
#define COMMON_ROAD_H

float road_hash(float2 p)
{
    float3 q = frac(float3(p.xyx) * float3(0.1031f, 0.1030f, 0.0973f));
    q += dot(q, q.yzx + 33.33f);
    return frac((q.x + q.y) * q.z);
}

float2 road_hash2(float2 p)
{
    float3 q = frac(float3(p.xyx) * float3(0.1031f, 0.1030f, 0.0973f));
    q += dot(q, q.yzx + 33.33f);
    return frac((q.xx + q.yz) * q.zy);
}

// The lattice wraps every 289 cells, the hash streaks at island coordinates times high frequencies.
float road_noise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);
    i -= floor(i / 289.0f) * 289.0f;
    float2 j = i + 1.0f;
    j -= select(j >= 289.0f, 289.0f, 0.0f);
    return lerp(lerp(road_hash(i), road_hash(float2(j.x, i.y)), f.x),
                lerp(road_hash(float2(i.x, j.y)), road_hash(j), f.x), f.y);
}

float road_noise_soft(float2 p)
{
    float2 r = float2(p.x * 0.8f - p.y * 0.6f, p.x * 0.6f + p.y * 0.8f);
    return road_noise(p) * 0.55f + road_noise(r * 1.73f + float2(31.0f, 7.0f)) * 0.45f;
}

float road_band(float d, float w, float footprint)
{
    float h = max(footprint, 1e-4f) * 0.5f;
    return saturate((min(w, d + h) - max(-w, d - h)) / (2.0f * h));
}

// Voronoi edge distance and unit direction pointing away from the crack fissure.
float road_cell_border(float2 p, out float2 away)
{
    float2 n = floor(p);
    float2 f = frac(p);
    n -= floor(n / 289.0f) * 289.0f;
    float2 nearest_cell = 0.0f;
    float2 nearest = 0.0f;
    float best = 8.0f;
    [loop]
    for (int j = -1; j <= 1; j++)
    {
        [unroll]
        for (int i = -1; i <= 1; i++)
        {
            float2 g = float2(i, j);
            float2 cell = n + g;
            cell -= floor(cell / 289.0f) * 289.0f;
            float2 r = g + road_hash2(cell) * 0.8f + 0.1f - f;
            float d = dot(r, r);
            if (d < best)
            {
                best = d;
                nearest = r;
                nearest_cell = g;
            }
        }
    }

    best = 8.0f;
    away = float2(1.0f, 0.0f);
    [loop]
    for (int y = -1; y <= 1; y++)
    {
        [unroll]
        for (int x = -1; x <= 1; x++)
        {
            float2 g = nearest_cell + float2(x, y);
            float2 cell = n + g;
            cell -= floor(cell / 289.0f) * 289.0f;
            float2 r = g + road_hash2(cell) * 0.8f + 0.1f - f;
            float2 delta = r - nearest;
            float d2 = dot(delta, delta);
            if (d2 > 1e-5f)
            {
                float2 dir = delta * rsqrt(d2);
                float d = dot(0.5f * (nearest + r), dir);
                if (d < best)
                {
                    best = d;
                    away = -dir;
                }
            }
        }
    }
    return best;
}

float road_blobs(float2 p, float density, float2 radius, float2 seed)
{
    float2 n = floor(p);
    float2 f = frac(p);
    n -= floor(n / 289.0f) * 289.0f;
    // Centers lie in [0.1, 0.9] and the largest radius is 0.32. The
    // neighbor across the farther edge is at least 0.6 away on that axis.
    float2 first = float2(f.x < 0.5f ? -1.0f : 0.0f, f.y < 0.5f ? -1.0f : 0.0f);
    float best = 0.0f;
    [loop]
    for (int j = 0; j <= 1; j++)
    {
        [unroll]
        for (int i = 0; i <= 1; i++)
        {
            float2 g = first + float2(i, j);
            float2 cell = n + g + seed;
            cell -= floor(cell / 289.0f) * 289.0f;
            if (road_hash(cell + float2(5.3f, 1.7f)) > density)
                continue;
            float2 c = g + road_hash2(cell) * 0.8f + 0.1f - f;
            float r = lerp(radius.x, radius.y, road_hash(cell + float2(0.7f, 9.1f)));
            float strength = lerp(0.35f, 1.0f, road_hash(cell + float2(3.9f, 4.4f)));
            best = max(best, (1.0f - smoothstep(0.45f, 1.0f, length(c) / r)) * strength);
        }
    }
    return best;
}

// The stone faces in the scan span about 8-24 texels. At roughly 1.1 mm
// per texel the coarse aggregate survives the driver's grazing view.
static const float ROAD_DETAIL_REPEAT_PRIMARY   = 4.50f;
static const float ROAD_DETAIL_REPEAT_SECONDARY = 6.73f;
static const float ROAD_POM_MAX_STEPS           = 8.0f;
static const float ROAD_POM_MIN_STEPS           = 3.0f;
static const uint  ROAD_POM_REFINE_STEPS        = 2;
static const float ROAD_POM_FADE_START          = 6.0f;
static const float ROAD_POM_FADE_END            = 15.0f;
static const float ROAD_POM_MIN_COSINE          = 0.16f;
static const float ROAD_POM_RELIEF_METRES       = 0.010f; // height sampler spans 56% of this range, about 5.6 mm of aggregate
static const uint  ROAD_POM_SHADOW_STEPS        = 2;
static const float ROAD_POM_SHADOW_HARDNESS     = 4.0f;

struct RoadImperfections
{
    float  crack;       // open deep thermal/fatigue fissure
    float  tar_snake;   // raised glossy bitumen crack sealant overband
    float  grime;       // damp/dirty halo along crack lips
    float2 slope;       // world XZ height slope from fissures & divots
    float  repair;      // saw-cut relaid asphalt patch
    float  repair_seam; // tar-overbanded patch saw-cut seam
    float  divot;       // spalled shallow raveling chip-out / mini-pothole
    float  bleach;      // sun-bleached oxidized dry stone patches
    float  stain;       // damp mineral / oil / tire wear blotches
    float  oil;         // dark glossy oil drips & spills
    float  grit;        // loose millimeter limestone/basalt grit pebbles (signed)
    float  age;         // local pavement age (0 fresh, 1 weathered Mediterranean stone)
};

// Rotated 37 deg transform for dual-octave anti-tiling world-space sampling
float2 road_rot37(float2 p)
{
    return float2(p.x * 0.7986355f - p.y * 0.6018150f, p.x * 0.6018150f + p.y * 0.7986355f);
}

// Fast procedural multi-scale crushed aggregate heightfield (fallback & micro-chisel boost)
float road_procedural_aggregate(float2 xz)
{
    float2 p1 = xz * 58.0f; // ~1.7 cm coarse crushed granite/limestone chips
    float2 p2 = road_rot37(xz) * 142.0f; // ~7 mm medium mineral aggregate
    float a1 = road_noise(p1);
    float a2 = road_noise(p2 + float2(19.3f, 7.1f));
    float a3 = road_noise(xz * 310.0f + float2(5.7f, 23.4f));
    // Crisp stone tops separated by recessed bitumen voids
    float stones = smoothstep(0.24f, 0.78f, a1 * 0.52f + a2 * 0.34f + a3 * 0.14f);
    return stones;
}

// Evaluates world-space imperfections (cracks, tar-snakes, repair patches, divots, oil, grit)
RoadImperfections road_eval_imperfections(float2 xz, float footprint, float2 across)
{
    RoadImperfections w;
    w.crack       = 0.0f;
    w.tar_snake   = 0.0f;
    w.grime       = 0.0f;
    w.slope       = 0.0f;
    w.repair      = 0.0f;
    w.repair_seam = 0.0f;
    w.divot       = 0.0f;
    w.bleach      = 0.0f;
    w.stain       = 0.0f;
    w.oil         = 0.0f;
    w.grit        = 0.0f;

    float fp = max(footprint, 1e-4f);

    // Macro pavement age & distress zones (25-60 m wavelength, completely breaks 27 m atlas repeat)
    float age_n    = road_noise_soft(xz * 0.022f + float2(11.0f, 47.0f));
    float distress = smoothstep(0.26f, 0.76f, age_n * 0.65f + road_noise_soft(xz * 0.065f + float2(73.0f, 19.0f)) * 0.35f);
    w.age          = saturate(0.32f + 0.68f * age_n);

    // Orient saw cuts along the spline. Keep the diagonal plus jitter inside each cell.
    {
        float2 patch_cell_sz = float2(10.0f, 10.0f);
        float2 pc = floor(xz / patch_cell_sz);
        float2 pf = frac(xz / patch_cell_sz) - 0.5f;
        float2 pc_wrap = pc - floor(pc / 289.0f) * 289.0f;
        float pick = road_hash(pc_wrap + float2(41.7f, 13.3f));
        if (pick > 0.90f)
        {
            float2 jitter = (road_hash2(pc_wrap + float2(3.1f, 8.9f)) - 0.5f) * 0.28f;
            float2 half_ext = lerp(float2(0.48f, 0.78f), float2(1.60f, 2.75f), road_hash2(pc_wrap + float2(17.5f, 29.1f)));
            float2 offset = (pf - jitter) * patch_cell_sz;
            float2 q = abs(float2(dot(offset, across), dot(offset, float2(-across.y, across.x)))) - half_ext;
            float sdf = max(q.x, q.y) + (road_noise(xz * 13.0f) - 0.5f) * 0.036f;
            // Positive inside patch
            float inside = saturate(-sdf / max(fp, 0.008f) + 0.5f);
            float seam   = road_band(abs(sdf), 0.026f, fp) * 0.85f + road_band(abs(sdf), 0.048f, fp) * 0.25f;
            w.repair      = inside;
            w.repair_seam = saturate(seam);
            w.age         = lerp(w.age, 0.16f + 0.18f * road_hash(pc_wrap + float2(9.0f, 5.0f)), inside);
            w.tar_snake   = max(w.tar_snake, w.repair_seam * 0.92f);
        }
    }

    // Open only short lengths of a thermal crack and fade it as it
    // recedes. A second regular cell network read as paving stones.
    if (fp < 0.08f)
    {
        float burst = smoothstep(0.46f, 0.68f, road_noise_soft(xz * 0.15f + float2(17.0f, 53.0f))) * smoothstep(0.32f, 0.62f, road_noise(xz * 0.65f + float2(7.0f, 13.0f)));
        float presence = burst * smoothstep(0.31f, 0.72f, distress) * (1.0f - w.repair);
        presence *= 1.0f - smoothstep(0.035f, 0.08f, fp);
        if (presence > 0.01f)
        {
            float2 p = xz / 3.40f;
            p += (float2(road_noise_soft(p * 0.90f + float2(4.0f, 19.0f)), road_noise_soft(p * 0.90f + float2(37.0f, 11.0f))) - 0.5f) * 1.15f;
            p += (float2(road_noise(p * 4.8f + float2(2.0f, 8.0f)), road_noise(p * 4.8f + float2(61.0f, 3.0f))) - 0.5f) * 0.22f;
            p += (float2(road_noise(p * 15.0f + float2(11.0f, 5.0f)), road_noise(p * 15.0f + float2(3.0f, 29.0f))) - 0.5f) * 0.05f;
            float2 away;
            float d = road_cell_border(p, away) * 3.40f;
            float sealed_zone = smoothstep(0.56f, 0.72f, road_noise_soft(xz * 0.028f + float2(9.0f, 61.0f)));
            float half_w = 0.0013f + 0.0026f * road_noise(xz * 7.3f);
            float is_sealed = saturate(sealed_zone + step(0.74f, road_noise(floor(p) + float2(5.0f, 13.0f))) * 0.65f);
            float seal_w = 0.006f + half_w * 2.4f;
            float seal = (road_band(d, seal_w, fp) * 0.80f + road_band(d, seal_w * 1.45f, fp) * 0.20f) * is_sealed * presence;
            float open_c = road_band(d, half_w, fp) * (1.0f - is_sealed * 0.90f) * presence;
            float halo = (road_band(d, 0.012f + half_w * 3.2f, fp) * 0.65f + road_band(d, 0.028f, fp) * 0.35f) * presence;
            float groove = open_c * saturate(half_w * 6.0f / fp);
            w.tar_snake = max(w.tar_snake, seal);
            w.crack     = max(w.crack, open_c);
            w.grime     = max(w.grime, halo * (1.0f - is_sealed * 0.55f));
            w.slope    += away * groove * 1.45f;
        }
    }

    // 4. Spalled shallow mini-potholes / raveled stone divots (skip beyond sub-pixel footprint)
    if (fp < 0.08f)
    {
        float2 dp = xz / 1.85f + (float2(road_noise(xz * 1.9f), road_noise(xz * 1.9f + float2(7.0f, 23.0f))) - 0.5f) * 0.28f;
        float d_raw = road_blobs(dp, 0.018f + 0.06f * distress, float2(0.06f, 0.18f), float2(27.0f, 63.0f));
        w.divot = smoothstep(0.18f, 0.68f, d_raw) * (1.0f - w.repair * 0.85f) * (1.0f - w.tar_snake);
    }

    // 5. Macro sun-bleaching, damp mineral stains, oil drips & loose grit pebbles
    float2 warp = (float2(road_noise_soft(xz * 0.21f + float2(5.0f, 17.0f)), road_noise_soft(xz * 0.21f + float2(41.0f, 3.0f))) - 0.5f) * 2.2f;
    float ragged = road_noise(xz * 2.1f) * 0.14f + road_noise(xz * 7.5f + float2(9.0f, 2.0f)) * 0.08f;
    w.bleach = smoothstep(0.56f, 0.74f, road_noise_soft((xz + warp) * 0.14f + float2(13.0f, 71.0f)) + ragged) * (1.0f - w.repair * 0.7f);
    w.stain  = smoothstep(0.58f, 0.75f, road_noise_soft((xz + warp) * 0.19f + float2(59.0f, 11.0f)) + ragged) * (1.0f - w.bleach * 0.7f);

    if (fp < 0.06f)
    {
        float2 ow = (float2(road_noise_soft(xz * 1.6f), road_noise_soft(xz * 1.6f + float2(11.0f, 5.0f))) - 0.5f) * 0.35f;
        float drips  = road_blobs(xz / 0.85f + ow, 0.09f, float2(0.10f, 0.26f), float2(17.0f, 3.0f)) * 0.55f;
        float spills = road_blobs(xz / 4.2f + ow * 0.3f, 0.025f, float2(0.08f, 0.18f), float2(61.0f, 29.0f)) * 0.65f;
        w.oil = saturate(max(drips, spills));
    }

    // Fine millimeter mineral grit & loose gravel specks (subtle, realistic scale, never round white confetti)
    float grit_res = 1.0f - smoothstep(0.0018f, 0.0055f, fp);
    if (grit_res > 0.0f)
    {
        float density = 0.05f + 0.14f * w.divot;
        float light_g = road_blobs(xz / 0.0075f, density, float2(0.14f, 0.30f), float2(3.0f, 11.0f));
        float dark_g  = road_blobs(xz / 0.0065f, density * 0.9f, float2(0.16f, 0.32f), float2(37.0f, 5.0f));
        w.grit = (light_g * 0.45f - dark_g * 0.65f) * grit_res;
    }

    return w;
}

// Fast crushed-stone height sampler for POM marching: single bilinear tap (zero per-step Voronoi/aniso).
// Macro cracks, tar-snakes, divots, and dual-rotated 4K micro-detail are applied in full at the POM hit point.
float road_sample_relief_height(
    uint   detail_packed_idx,
    float2 xz,
    float2 dxz_dx,
    float2 dxz_dy,
    float  footprint,
    float  macro_crack_bias
)
{
    if (detail_packed_idx > 0u)
    {
        float2 uv1 = xz / ROAD_DETAIL_REPEAT_PRIMARY;
        float2 dx1 = dxz_dx / ROAD_DETAIL_REPEAT_PRIMARY;
        float2 dy1 = dxz_dy / ROAD_DETAIL_REPEAT_PRIMARY;
        float  h1  = material_textures[NonUniformResourceIndex(detail_packed_idx)].SampleGrad(GET_SAMPLER(sampler_bilinear_wrap), uv1, dx1, dy1).a;
        return saturate(0.36f + saturate((h1 - 0.20f) * 1.85f) * 0.56f);
    }

    return saturate(0.36f + road_procedural_aggregate(xz) * 0.56f);
}

// Contact-Refinement Parallax Occlusion Mapping + Directional Relief Self-Shadowing in World XZ
float2 road_parallax_march(
    uint      detail_packed_idx,
    float2    xz,
    float2    dxz_dx,
    float2    dxz_dy,
    float3    view_ray,
    float3    light_ray,
    float     depth_metres,
    float     footprint,
    float2    screen_pos,
    out float hit_height,
    out float relief_shadow
)
{
    relief_shadow = 0.0f;
    hit_height    = 0.65f;

    float n_dot_v = saturate(view_ray.z);
    if (depth_metres <= 1e-5f || n_dot_v <= 0.02f)
    {
        return xz;
    }

    float crack_bias = 0.0f;

    uint   num_steps  = (uint)lerp(ROAD_POM_MAX_STEPS, ROAD_POM_MIN_STEPS, n_dot_v);
    float  layer_step = 1.0f / (float)num_steps;
    float2 delta_xz   = view_ray.xy / max(view_ray.z, ROAD_POM_MIN_COSINE) * depth_metres / (float)num_steps;

    float dither = noise_blue(screen_pos);
    float2 prev_xz    = xz;
    float  prev_layer = 1.0f;
    float  prev_samp  = road_sample_relief_height(detail_packed_idx, prev_xz, dxz_dx, dxz_dy, footprint, crack_bias);

    float2 cur_xz    = xz - delta_xz * dither;
    float  cur_layer = 1.0f - layer_step * dither;
    float  cur_samp  = road_sample_relief_height(detail_packed_idx, cur_xz, dxz_dx, dxz_dy, footprint, crack_bias);

    bool hit = cur_samp >= cur_layer;
    for (uint s = 1; s < num_steps && !hit; s++)
    {
        prev_xz    = cur_xz;
        prev_layer = cur_layer;
        prev_samp  = cur_samp;
        cur_xz    -= delta_xz;
        cur_layer -= layer_step;
        cur_samp   = road_sample_relief_height(detail_packed_idx, cur_xz, dxz_dx, dxz_dy, footprint, crack_bias);
        hit        = cur_samp >= cur_layer;
    }

    // Contact refinement walk inside the straddled interval
    if (hit)
    {
        float2 fine_xz    = (cur_xz - prev_xz) / (float)ROAD_POM_REFINE_STEPS;
        float  fine_layer = (cur_layer - prev_layer) / (float)ROAD_POM_REFINE_STEPS;
        for (uint r = 1; r < ROAD_POM_REFINE_STEPS; r++)
        {
            float2 step_xz    = prev_xz + fine_xz * (float)r;
            float  step_layer = prev_layer + fine_layer * (float)r;
            float  step_samp  = road_sample_relief_height(detail_packed_idx, step_xz, dxz_dx, dxz_dy, footprint, crack_bias);
            if (step_samp >= step_layer)
            {
                cur_xz    = step_xz;
                cur_layer = step_layer;
                cur_samp  = step_samp;
                break;
            }
            prev_xz    = step_xz;
            prev_layer = step_layer;
            prev_samp  = step_samp;
        }
    }

    float prev_diff = prev_layer - prev_samp;
    float cur_diff  = cur_samp - cur_layer;
    float t         = (prev_diff + cur_diff) > 1e-5f ? saturate(prev_diff / (prev_diff + cur_diff)) : 0.5f;
    float2 hit_xz   = lerp(prev_xz, cur_xz, t);
    hit_height      = lerp(prev_samp, cur_samp, t);

    // Directional sun relief self-shadowing (stones, crack edges, divots cast crisp micro-shadows)
    if (light_ray.z > 0.02f)
    {
        float2 light_xz = light_ray.xy / max(light_ray.z, ROAD_POM_MIN_COSINE) * depth_metres * (1.0f - hit_height);
        float shadow = 0.0f;
        [unroll(ROAD_POM_SHADOW_STEPS)]
        for (uint i = 0; i < ROAD_POM_SHADOW_STEPS; i++)
        {
            float s_t    = ((float)i + 0.25f + 0.75f * dither) / (float)ROAD_POM_SHADOW_STEPS;
            float ray_h  = lerp(hit_height, 1.0f, s_t);
            float samp_h = road_sample_relief_height(detail_packed_idx, hit_xz + light_xz * s_t, dxz_dx, dxz_dy, footprint, crack_bias);
            shadow       = max(shadow, (samp_h - ray_h) / s_t);
        }
        relief_shadow = saturate(shadow * ROAD_POM_SHADOW_HARDNESS) * saturate(light_ray.z * 8.0f);
    }

    return hit_xz;
}

// Use world height for vertical runoff across the corrugations. Project
// horizontally along both axes so opposite sides of the road age independently.
void road_weather_zinc(float3 p, float3 n, float footprint, inout float3 albedo, inout float roughness, inout float metalness)
{
    float2 uv = float2(abs(n.x) > abs(n.z) ? p.z : p.x, p.y);
    float exposure = road_noise_soft(p.xz * 0.17f);
    float streak = road_noise(uv * float2(31.0f, 1.9f)) - 0.5f;
    streak *= 1.0f - smoothstep(0.012f, 0.06f, footprint);
    // Road spray settles in down-facing folds, with fine runoff streaks
    // through the oxidised zinc. Bare high points retain their reflection.
    float spray = road_noise(uv * float2(1.6f, 11.0f));
    float dirt = smoothstep(0.19f, 0.89f, 0.59f * exposure + 0.41f * spray - 0.29f * n.y + 0.46f * streak);
    float corrosion = smoothstep(0.72f, 0.86f, 0.41f * exposure + 0.44f * road_noise_soft(uv * 5.2f) + 0.15f * dirt + 0.28f * streak);
    albedo = lerp(albedo, float3(0.105f, 0.091f, 0.073f), dirt * 0.82f);
    albedo = lerp(albedo, float3(0.15f, 0.056f, 0.021f), corrosion);
    roughness = lerp(roughness, 0.87f, saturate(0.76f * dirt + corrosion));
    metalness *= (1.0f - corrosion) * (1.0f - 0.73f * dirt);
}

// The deck atlas carries the wheel tracks and markings together. Separate
// the two before weathering so that exposed binder has the same reflectance
// in the g-buffer and in a reflection, including under a worn marking.
float3 road_substrate(float3 atlas, out float marking)
{
    float value = dot(atlas, float3(0.2126f, 0.7152f, 0.0722f));
    marking = smoothstep(0.145f, 0.39f, value);
    // The same large dry patches repeat every 27 m in the atlas and
    // appear in both colour and roughness. Keep some variation, leave
    // deep cuts intact, and let the world-space weathering set the wear.
    float blend = max(0.60f * smoothstep(0.016f, 0.036f, value), smoothstep(0.10f, 0.21f, value));
    float3 deck = lerp(atlas, float3(0.067f, 0.066f, 0.064f), blend);
    // Mid-grey asphalt texels in the atlas decode to ~0.07 linear. Keep
    // the dry binder at ~0.04 and leave the warm dust to the road margins.
    return deck * float3(0.55f, 0.57f, 0.61f);
}

float3 road_marking(float3 atlas)
{
    return min(atlas * 0.91f, 0.65f);
}

float road_dry_roughness(float atlas)
{
    return lerp(0.81f, atlas, 0.55f);
}

void road_apply_aaa_detail(
    uint         material_index,
    bool         is_paint,
    float2       road_xz,
    float2       dxz_dx,
    float2       dxz_dy,
    float3       geometric_normal,
    float2       atlas_uv,
    float2       across,
    float        distance,
    float        footprint,
    float        hit_height,
    float        relief_shadow,
    inout float3 albedo,
    inout float3 normal,
    inout float  roughness,
    inout float  occlusion,
    inout float  height_map
)
{
    uint detail_albedo_idx = get_material_texture_index(material_index, material_texture_index_albedo + 1);
    uint detail_normal_idx = get_material_texture_index(material_index, material_texture_index_normal + 1);
    uint detail_packed_idx = get_material_texture_index(material_index, material_texture_index_packed + 1);

    float detail_fade = saturate((110.0f - distance) / 85.0f);
    float micro_fade = 1.0f - smoothstep(0.008f, 0.045f, footprint);

    float  grain = 0.0f;
    float3 det_normal_ws = geometric_normal;
    float  det_ao     = 1.0f;
    float  det_rough  = 0.84f;
    float  det_height = hit_height;

    if (detail_fade <= 0.0f)
    {
        det_height = 0.5f;
    }
    else if (detail_albedo_idx > 0u && detail_normal_idx > 0u && detail_packed_idx > 0u)
    {
        float2 uv1 = road_xz / ROAD_DETAIL_REPEAT_PRIMARY;
        float2 dx1 = dxz_dx / ROAD_DETAIL_REPEAT_PRIMARY;
        float2 dy1 = dxz_dy / ROAD_DETAIL_REPEAT_PRIMARY;

        // Match the footprints of the stone, slope and cavity maps. A long
        // footprint down the road still resolves detail across the lane.
        float3 stone = material_textures[NonUniformResourceIndex(detail_albedo_idx)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv1, dx1, dy1).rgb;
        float4 packed = material_textures[NonUniformResourceIndex(detail_packed_idx)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv1, dx1, dy1);
        float2 slope = material_textures[NonUniformResourceIndex(detail_normal_idx)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv1, dx1, dy1).xy * 2.0f - 1.0f;
        float dual_fade = saturate((34.0f - distance) / 14.0f);
        if (dual_fade > 0.0f)
        {
            float2 uv2 = road_rot37(road_xz) / ROAD_DETAIL_REPEAT_SECONDARY;
            float2 dx2 = road_rot37(dxz_dx) / ROAD_DETAIL_REPEAT_SECONDARY;
            float2 dy2 = road_rot37(dxz_dy) / ROAD_DETAIL_REPEAT_SECONDARY;
            float3 c2 = material_textures[NonUniformResourceIndex(detail_albedo_idx)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv2, dx2, dy2).rgb;
            float4 p2 = material_textures[NonUniformResourceIndex(detail_packed_idx)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv2, dx2, dy2);
            float2 n2 = material_textures[NonUniformResourceIndex(detail_normal_idx)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv2, dx2, dy2).xy * 2.0f - 1.0f;
            float weight = 0.24f * dual_fade;
            stone = lerp(stone, c2, weight);
            packed = lerp(packed, p2, weight);
            // GL green points along -V. Reflecting the UV rotation in
            // that axis reverses its sign in the tangent basis.
            slope = lerp(slope, road_rot37(n2), weight);
        }

        det_ao = packed.r;
        det_rough = packed.g;
        det_height = saturate((packed.a - 0.18f) * 1.55f);
        // The scan is a signed detail mask around its measured encoded
        // mean (29/255). The deck supplies the linear diffuse colour.
        float contrast = dot(stone, float3(0.2126f, 0.7152f, 0.0722f)) - 0.115f;
        grain = clamp(contrast * 11.0f + (det_height - 0.61f) * 0.38f, -0.62f, 1.60f);

        float3 t_x = normalize(float3(1.0f, 0.0f, 0.0f) - geometric_normal * geometric_normal.x);
        float3 t_z = normalize(cross(geometric_normal, t_x));
        det_normal_ws = normalize(geometric_normal + (t_x * slope.x + t_z * slope.y) * (1.75f * detail_fade));
    }
    else
    {
        det_height = road_procedural_aggregate(road_xz);
        float eps = max(footprint * 0.6f, 0.0025f);
        float hx = road_procedural_aggregate(road_xz + float2(eps, 0.0f)) - det_height;
        float hz = road_procedural_aggregate(road_xz + float2(0.0f, eps)) - det_height;
        float3 slope_agg = float3(hx, 0.0f, hz) / eps * (0.012f * detail_fade);
        slope_agg -= geometric_normal * dot(slope_agg, geometric_normal);
        det_normal_ws = normalize(geometric_normal - slope_agg);
        det_ao = lerp(0.76f, 1.0f, det_height);
        grain = (det_height - 0.5f) * (1.0f - smoothstep(0.006f, 0.028f, footprint));
    }

    // Both the deck atlas and the separate junction ribbons contain worn paint.
    float paint_raw;
    float3 substrate = road_substrate(albedo, paint_raw);
    across = dot(across, across) > 0.01f ? normalize(across) : float2(1, 0);
    RoadImperfections w = road_eval_imperfections(road_xz, footprint, across);

    // Decode the lateral profile from DeckU. The first eight metres are
    // junction fill, with no longitudinal wheel paths or shoulder deposits.
    float u = atlas_uv.x * 36.0f;
    bool deck = !is_paint && u >= 8.0f;
    float half_width = u < 13.0f ? 2.5f : (u < 21.0f ? 4.0f : 7.5f);
    float offset = u - (u < 13.0f ? 10.5f : (u < 21.0f ? 17.0f : 28.5f));
    float lateral = abs(offset);
    float lane = u < 13.0f ? 1.0f : (u < 21.0f ? 1.75f : (lateral < 3.5f ? 1.75f : 5.25f));
    float drift = road_noise_soft(road_xz * 0.085f) - 0.5f;
    float tire = abs(abs(lateral - lane + drift * 0.32f) - 0.79f);
    float traffic = deck ? (1.0f - smoothstep(0.08f, 0.53f, tire)) * (1.0f - w.repair) : 0.0f;
    float deposit = road_noise(road_xz * 1.7f);
    float margin = half_width - lateral;
    float verge = deck ? 1.0f - smoothstep(0.04f, 0.76f, margin + (deposit - 0.5f) * 0.29f) : 0.0f;

    substrate *= 1.0f + grain * detail_fade;
    substrate *= lerp(0.76f, 1.12f, w.age);
    substrate *= (1.0f + 0.11f * w.bleach - 0.16f * w.stain) * (1.0f - 0.10f * traffic);
    substrate *= 1.0f - 0.21f * w.repair;
    substrate = lerp(substrate, float3(0.104f, 0.091f, 0.067f), verge * (0.04f + 0.26f * deposit));
    substrate *= 1.0f - w.divot * (0.46f - 0.35f * grain);

    float paint_mask = 0.0f;
    if (paint_raw > 0.0f)
    {
        // Abrasion follows world-space wear and exposed stone, independent
        // of the 27 m pattern baked into the markings.
        float scuff = road_noise_soft(road_xz * 1.45f + float2(17, 9));
        float wear = smoothstep(0.48f, 0.81f, scuff + 0.10f * w.stain + 0.12f * traffic);
        float chip = smoothstep(0.14f, 0.52f, (0.61f - det_height) + 0.38f * grain + 0.27f * wear);
        float abrasion = saturate((0.09f + 0.35f * wear + chip * (0.30f + 0.60f * wear) * micro_fade) * w.age);
        paint_mask = paint_raw * (1.0f - abrasion) * (1.0f - 0.86f * w.repair);
    }
    albedo = lerp(substrate, road_marking(albedo), paint_mask);

    // Keep the baked wheel polish. Exposed stone, dusty margins and
    // thermoplastic each scatter light differently at grazing angles.
    roughness = lerp(road_dry_roughness(roughness), det_rough, 0.27f * detail_fade);
    roughness = clamp(roughness - 0.045f * traffic + 0.08f * verge - 0.075f * grain * detail_fade, 0.56f, 0.93f);
    roughness = lerp(roughness, 0.68f, w.repair * 0.65f);
    roughness = lerp(roughness, 0.94f, w.divot * 0.70f);
    roughness = lerp(roughness, 0.53f + 0.17f * w.age, paint_mask);

    // 7. Apply damage on top of BOTH asphalt & paint (cracks, tar-snakes, oil, loose grit)
    // Oil stains
    albedo    = lerp(albedo, albedo * float3(0.32f, 0.30f, 0.28f), w.oil * 0.75f);
    roughness = lerp(roughness, 0.36f, w.oil * 0.65f);

    // Crack grime halo
    albedo    *= 1.0f - 0.30f * w.grime;
    roughness  = lerp(roughness, 0.95f, w.grime * 0.35f);

    // Glossy dark bitumen tar-snakes & repair overbands (iconic racing-game road sheen!)
    float3 bitumen = lerp(float3(0.022f, 0.022f, 0.024f), float3(0.042f, 0.040f, 0.038f), w.age * 0.6f);
    albedo    = lerp(albedo, bitumen, saturate(w.tar_snake * 0.92f));
    roughness = lerp(roughness, lerp(0.22f, 0.36f, w.age), saturate(w.tar_snake * 0.92f));

    // Deep open cracks hold dark shadow & trapped grit
    albedo    = lerp(albedo, albedo * 0.18f, w.crack);
    roughness = lerp(roughness, 0.98f, w.crack);

    // Fine mineral dust/grit flecks
    albedo    = lerp(albedo, float3(0.20f, 0.19f, 0.175f), saturate(w.grit) * 0.55f);
    albedo    = lerp(albedo, float3(0.03f, 0.03f, 0.032f), saturate(-w.grit) * 0.55f);
    roughness = lerp(roughness, 0.88f, abs(w.grit) * 0.4f);

    // 8. Normal composition: blend macro road normal + crisp 4K scanned aggregate normal + crack/divot slopes
    float3 combined_normal = normalize(normal + (det_normal_ws - geometric_normal) * (1.0f - paint_mask * 0.42f));
    // Tar-snakes & oil smooth over the underlying rough stone texture
    float smooth_fill = saturate(w.tar_snake * 0.82f + w.oil * 0.35f + w.repair * 0.15f);
    combined_normal = normalize(lerp(combined_normal, geometric_normal, smooth_fill));
    // Crack groove wall tilt
    float3 crack_slope = float3(w.slope.x, 0.0f, w.slope.y);
    crack_slope -= geometric_normal * dot(crack_slope, geometric_normal);
    normal = normalize(combined_normal - crack_slope);

    // 9. Occlusion & final height_map for puddles/rain
    float agg_ao = lerp(1.0f, det_ao, 0.80f * detail_fade);
    occlusion *= agg_ao;
    occlusion *= 1.0f - 0.68f * w.crack - 0.28f * w.divot - 0.14f * saturate(-w.grit);
    occlusion *= 1.0f - relief_shadow * 0.70f;
    occlusion  = saturate(occlusion);

    height_map = saturate(height_map + (det_height - 0.62f) * 0.12f * detail_fade - 0.065f * traffic - 0.22f * w.divot);
    roughness  = clamp(roughness, 0.18f, 0.98f);

    // Gravel carried onto the edge of the pavement. Match the shoulder's
    // 2.25 m repeat, including when the atlas wraps after 12 gravel tiles.
    // The centre line and junction fill never receive this edge treatment.
    if (deck && margin < 0.42f)
    {
        float fine = (road_noise(road_xz * 12.0f) - 0.5f) * micro_fade;
        float reach = 0.055f + 0.19f * deposit * deposit + 0.095f * fine + 0.045f * grain * micro_fade;
        reach = clamp(reach, 0.025f, 0.30f);
        float filter_width = clamp(footprint * 0.5f, 0.018f, 0.10f);
        float gravel = 1.0f - smoothstep(max(0.0f, reach - filter_width), reach + filter_width, margin);
        uint gravel_index = get_material_texture_index(material_index, material_texture_index_albedo + 2);
        if (gravel > 0.0f && gravel_index != 0u)
        {
            float2 along = float2(-across.y, across.x);
            float2 gravel_uv = float2(-sign(offset) * margin / 2.25f, atlas_uv.y * 12.0f);
            float2 gx = float2(dot(dxz_dx, across), dot(dxz_dx, along)) / 2.25f;
            float2 gy = float2(dot(dxz_dy, across), dot(dxz_dy, along)) / 2.25f;
            float3 sample_rgb = material_textures[NonUniformResourceIndex(gravel_index)].SampleGrad(
                GET_SAMPLER(sampler_anisotropic_wrap), gravel_uv, gx, gy).rgb;
            // Same mineral tint as the gravel material in road_surface_layers.h.
            albedo = lerp(albedo, srgb_to_linear(sample_rgb) * float3(0.43f, 0.68f, 0.98f), gravel);
            roughness = lerp(roughness, 0.96f, gravel);
            occlusion = lerp(occlusion, 0.945f, gravel);
        }
    }
}

#endif
