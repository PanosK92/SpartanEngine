/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ======================
#include "common_vertex_processing.hlsl"
#include "common_terrain.hlsl"
#include "common_decals.hlsl"
#include "common_puddles.hlsl"
#include "common_rain.hlsl"
#include "common_car_dirt.hlsl"
#include "grass_patch.hlsl"
#include "common_interior.hlsl"
//=================================

#if defined(INDIRECT_DRAW) && !defined(GRASS_SPECIALIZED) && !defined(IMPOSTOR_SPECIALIZED) && !defined(ALPHA_SPECIALIZED) && !defined(MATERIAL_BIN_TERRAIN) && !defined(MATERIAL_BIN_ROAD)
#define RESOLVE_INTERIORS
#ifdef VISIBILITY_RESOLVE
static float4 vis_pane;
static float2 vis_pane_uv;
static float vis_pane_scale;
#else
// For either axis with endpoints a,b the interpolated second moment is
// q = (a+b)*x - a*b. Its slope gives the centre, its variance the span.
float4 raster_pane(float2 xy, float2 q, float2 uv, out float2 uv_center)
{
    float2 dx = ddx(xy);
    float2 dy = ddy(xy);
    float2 center = 0.5f * (dx * ddx(q) + dy * ddy(q)) / max(dx * dx + dy * dy, 1e-12f);
    float2 offset = xy - center;
    float det = dx.x * dy.y - dx.y * dy.x;
    float2 shift = (offset.x * float2(dy.y, -dx.y) + offset.y * float2(-dy.x, dx.x)) / (abs(det) > 1e-12f ? det : 1.0f);
    uv_center = uv - ddx(uv) * shift.x - ddy(uv) * shift.y;
    return float4(offset, 2.0f * sqrt(max(0.0f, q - xy * xy + offset * offset)));
}
#endif
#endif

struct gbuffer
{
    float4 albedo   : SV_Target0;
    uint2  normal   : SV_Target1; // shading normal/material index, geometric normal
    uint   material : SV_Target2; // see gbuffer_pack_material
    float4 velocity : SV_Target3; // xy = ndc velocity, z = signed object mask (positive radial), w = previous linear depth
    float3 emissive : SV_Target4; // scene-linear emitted radiance, independent of reflectance
};

// constants
// Linear albedo of real grass. Green stays within about 1.5x of red and blue holds a quarter of
// green, a purer green turns neon in direct sun whatever the grade does.
static const float3 grass_base          = float3(0.036f, 0.060f, 0.017f);
static const float3 grass_mature         = float3(0.096f, 0.142f, 0.036f);
static const float3 grass_fresh          = float3(0.142f, 0.186f, 0.048f);
static const float3 grass_olive          = float3(0.162f, 0.178f, 0.050f);
static const float3 grass_straw          = float3(0.285f, 0.236f, 0.098f);
static const float  grass_normal_lean    = 0.42f;
static const float3 flower_stem_base    = float3(0.046f, 0.096f, 0.018f);
static const float3 flower_stem_tip     = float3(0.106f, 0.192f, 0.028f);
// curvature-aware contact refinement parallax mapping with directional relief self-shadowing:
// a coarse march bends along local surface curvature to find the first slice entering the relief,
// a fine contact-refinement march resolves that slice analytically, and a short sun-ray march casts
// soft self-shadows from raised relief into recessed cavities
static const uint  POM_MAX_STEPS       = 24;
static const uint  POM_MIN_STEPS       = 6;
static const uint  POM_REFINE_STEPS    = 4;
static const float POM_FADE_START      = 12.0f;
static const float POM_FADE_END        = 25.0f;
static const float POM_MIN_COSINE      = 0.16f;
static const float POM_HEIGHT_SCALE    = 0.065f;
static const uint  POM_SHADOW_STEPS    = 4;
static const float POM_SHADOW_HARDNESS = 3.2f;
static const float POM_RELIEF_SHADOW   = 0.70f;

// Spend the extra intersections only when the ray spans many screen pixels.
static const uint  TERRAIN_POM_MAX_STEPS       = 18;
static const float TERRAIN_POM_GRAZING_STEPS   = 10.0f;
static const float TERRAIN_POM_MIN_STEPS       = 3.0f;
static const uint  TERRAIN_POM_REFINE_STEPS    = 2;
static const float TERRAIN_POM_MIN_COSINE      = 0.14f; // bound ray travel at the horizon
static const uint  TERRAIN_POM_SHADOW_STEPS    = 2;
static const float TERRAIN_POM_SHADOW_HARDNESS = 3.0f;
static const float TERRAIN_RELIEF_SHADOW       = 0.75f; // how much occlusion a fully buried texel loses

// A bead travels with the animated surface. Work in the same UV frame as
// the pores, with roughly 5 mm between candidate sites on each atlas.
void rain_skin_beads(float2 uv, float3x3 frame, float handedness, bool face, float wet, float footprint,
    inout float3 albedo, inout float3 normal, inout float roughness)
{
    float resolved = 1.0f - smoothstep(0.00035f, 0.0014f, footprint);
    if (resolved * wet <= 0.0f)
        return;

    float2 grid = uv * (face ? 84.0f : 288.0f);
    int2 cell = int2(floor(grid));
    float2 seed = rain_hash2(cell, 47u);
    float density = 0.18f * wet * wet;
    if (seed.x >= density)
        return;

    // Stagger growth and runoff. Fade through zero before starting a new bead.
    float age = frac((float)buffer_frame.time * lerp(0.12f, 0.32f, seed.y) + rain_hash(cell, 51u));
    float life = smoothstep(0.0f, 0.18f, age) * (1.0f - smoothstep(0.82f, 1.0f, age));
    float2 offset = frac(grid) - (0.32f + 0.36f * rain_hash2(cell, 53u));
    float3 down = float3(0.0f, -1.0f, 0.0f);
    float3 gravity = down - frame[2] * dot(down, frame[2]);
    float3 delta = frame[0] * offset.x + frame[1] * (offset.y * handedness);
    delta -= gravity * (0.10f * smoothstep(0.55f, 1.0f, age));
    float radius = lerp(0.09f, 0.19f, rain_hash(cell, 59u)) * lerp(0.45f, 1.0f, life);
    // Rounded cap with a slightly longer downhill side. Filter the contact
    // line across a pixel and leave pores intact outside the footprint.
    float3 q = delta / radius;
    q -= gravity * (0.20f * max(0.0f, dot(q, gravity)));
    float r2 = dot(q, q);
    float edge = clamp(footprint / (0.005f * radius), 0.08f, 0.55f);
    float coverage = resolved * life * saturate((density - seed.x) * 40.0f) * (1.0f - smoothstep(1.0f - edge, 1.0f + edge, r2));
    float3 cap = normalize(frame[2] * sqrt(max(0.15f, 1.0f - r2)) + q * 0.65f);
    normal = normalize(lerp(normal, cap, coverage));
    roughness = lerp(roughness, 0.19f, coverage);
    albedo *= 1.0f - 0.14f * coverage * smoothstep(0.48f, 0.95f, r2);
}

static float4 sample_texture(gbuffer_vertex vertex, uint texture_index)
{
#ifdef VISIBILITY_RESOLVE
    return GET_TEXTURE(texture_index).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), vertex.uv_misc.xy, vis_duv_dx, vis_duv_dy);
#else
    return GET_TEXTURE(texture_index).Sample(GET_SAMPLER(sampler_anisotropic_wrap), vertex.uv_misc.xy);
#endif
}

uint paint_hash(int2 cell, uint seed)
{
    uint h = (uint)cell.x * 0x8da6b343u ^ (uint)cell.y * 0xd8163841u ^ seed * 0xcb1ab31fu;
    return hash_mix(h);
}

// gradient of smooth value noise
float2 paint_peel_slope(float2 p)
{
    int2   i  = int2(floor(p));
    float2 f  = p - float2(i);
    float2 u  = f * f * (3.0f - 2.0f * f);
    float2 du = 6.0f * f * (1.0f - f);
    float  a  = (float)(paint_hash(i, 3u) & 0xffffu) / 65535.0f;
    float  b  = (float)(paint_hash(i + int2(1, 0), 3u) & 0xffffu) / 65535.0f;
    float  c  = (float)(paint_hash(i + int2(0, 1), 3u) & 0xffffu) / 65535.0f;
    float  d  = (float)(paint_hash(i + int2(1, 1), 3u) & 0xffffu) / 65535.0f;
    float  k  = a - b - c + d;
    return du * float2((b - a) + k * u.y, (c - a) + k * u.x);
}

// Only taper the last few degrees at the silhouette. The capped ray slope keeps shallow views stable.
float parallax_fade(float distance, float n_dot_v)
{
    float distance_fade = saturate((POM_FADE_END - distance) / (POM_FADE_END - POM_FADE_START));
    float grazing_fade  = smoothstep(0.0f, 0.08f, n_dot_v);
    return distance_fade * grazing_fade;
}

float parallax_sample_height(uint texture_index, float2 uv, float2 dx, float2 dy)
{
    return material_textures[NonUniformResourceIndex(texture_index)].SampleGrad(GET_SAMPLER(sampler_bilinear_wrap), uv, dx, dy).a;
}

// local normal curvature along the projected view direction expressed as the quadratic bend factor c
// in h_ray(u) = 1 - u + 0.5 * c * u^2; flat surfaces give 0, convex cylinders/spheres bend upward (+),
// and concave arches bend downward (-), automatically capturing anisotropic principal curvature
float parallax_curvature_bend(
    float3 n_raw,
    float3 dndx,
    float3 dndy,
    float3 dpdx,
    float3 dpdy,
    float2 duvdx,
    float2 duvdy,
    float3 view_dir,
    float  n_dot_v,
    float  max_disp
)
{
    float n_len = length(n_raw);
    if (n_len < 1e-4f || max_disp <= 1e-5f)
    {
        return 0.0f;
    }
    float3 n = n_raw / n_len;

    float3 v_tan    = view_dir - n * dot(view_dir, n);
    float  v_tan_sq = dot(v_tan, v_tan);
    if (v_tan_sq < 1e-5f)
    {
        return 0.0f;
    }
    float3 u = v_tan * rsqrt(v_tan_sq);

    // solve alpha * px + beta * py = u in the tangent plane to map screen deltas to metres along u
    float3 px    = dpdx - n * dot(dpdx, n);
    float3 py    = dpdy - n * dot(dpdy, n);
    float  g_xx  = dot(px, px);
    float  g_xy  = dot(px, py);
    float  g_yy  = dot(py, py);
    float  det_g = g_xx * g_yy - g_xy * g_xy;
    if (det_g <= 1e-12f)
    {
        return 0.0f;
    }

    float ux    = dot(px, u);
    float uy    = dot(py, u);
    float inv_g = 1.0f / det_g;
    float alpha = (g_yy * ux - g_xy * uy) * inv_g;
    float beta  = (g_xx * uy - g_xy * ux) * inv_g;

    float3 dn_du = (alpha * dndx + beta * dndy) / n_len;
    float  kappa = dot(u, dn_du);

    float2 duv_ds = alpha * duvdx + beta * duvdy;
    float  rho    = length(duv_ds);
    if (rho <= 1e-4f)
    {
        return 0.0f;
    }

    // physical bound: relief depth cannot exceed half the local radius of curvature
    float h_world = max_disp / rho;
    float kappa_h = clamp(kappa * h_world, -0.45f, 0.45f);
    float eff_cos = max(n_dot_v, POM_MIN_COSINE);
    return clamp(kappa_h * (v_tan_sq / (eff_cos * eff_cos)), -2.5f, 3.5f);
}

// curvature-aware contact refinement parallax march with an analytic final intersection and
// directional relief self-shadowing; texture_index is the bindless packed map whose alpha holds height
float2 parallax_occlusion_uv(
    uint   texture_index,
    float2 uv,
    float2 dx,
    float2 dy,
    float3 v_tangent,
    float3 l_tangent,
    float  n_dot_v,
    float  max_disp,
    float  curvature_bend,
    float  distance_lod,
    float2 position_screen,
    out float relief_shadow
)
{
    relief_shadow = 0.0f;
    terrain_limit_aniso(dx, dy);

    // weight step budget toward grazing angles where ray travel is longest, and scale down with distance
    float grazing      = 1.0f - n_dot_v;
    float angle_weight = grazing * (0.35f + 0.65f * grazing);
    float max_steps    = lerp((float)POM_MAX_STEPS, (float)POM_MIN_STEPS, saturate(distance_lod) * 0.65f);
    uint  num_steps    = clamp((uint)round(lerp((float)POM_MIN_STEPS, max_steps, angle_weight)), POM_MIN_STEPS, POM_MAX_STEPS);

    // concentrate all steps inside the active curved arc [0, u_max]:
    // convex rays exit back above h = 1 at u = 2 / c, concave rays hit h = 0 at u = 2 / (1 + sqrt(1 - 2c))
    float u_max = 1.0f;
    if (curvature_bend > 1.0f)
    {
        u_max = min(1.0f, 2.0f / curvature_bend);
    }
    else if (curvature_bend < -1e-4f)
    {
        u_max = 2.0f / (1.0f + sqrt(1.0f - 2.0f * curvature_bend));
    }

    float2 total_uv = v_tangent.xy / max(n_dot_v, POM_MIN_COSINE) * max_disp;
    float  du       = u_max / (float)num_steps;

    float prev_u     = 0.0f;
    float prev_layer = 1.0f;
    float prev_samp  = parallax_sample_height(texture_index, uv, dx, dy);

    float hit_u      = 0.0f;
    float hit_height = prev_samp;

    if (prev_samp < 1.0f)
    {
        float best_gap  = prev_layer - prev_samp;
        float best_u    = 0.0f;
        float best_samp = prev_samp;

        // shift the layer grid by a fraction of a step when taa is active to dissolve slice banding
        float dither    = is_taa_enabled() ? noise_blue(position_screen, false) : 1.0f;
        float cur_u     = min(du * dither, u_max);
        float cur_layer = 1.0f - cur_u + 0.5f * curvature_bend * cur_u * cur_u;
        float cur_samp  = parallax_sample_height(texture_index, uv - total_uv * cur_u, dx, dy);

        bool hit = cur_layer <= cur_samp;
        if (!hit)
        {
            float gap = cur_layer - cur_samp;
            if (gap < best_gap)
            {
                best_gap  = gap;
                best_u    = cur_u;
                best_samp = cur_samp;
            }

            // coarse search along the curved ray, stopping at the first slice that enters the relief
            [loop]
            for (uint step = 1; step <= num_steps; step++)
            {
                if (cur_u >= u_max)
                {
                    break;
                }

                prev_u     = cur_u;
                prev_layer = cur_layer;
                prev_samp  = cur_samp;

                cur_u      = min(cur_u + du, u_max);
                cur_layer  = 1.0f - cur_u + 0.5f * curvature_bend * cur_u * cur_u;
                cur_samp   = parallax_sample_height(texture_index, uv - total_uv * cur_u, dx, dy);

                if (cur_layer <= cur_samp)
                {
                    hit = true;
                    break;
                }

                float step_gap = cur_layer - cur_samp;
                if (step_gap < best_gap)
                {
                    best_gap  = step_gap;
                    best_u    = cur_u;
                    best_samp = cur_samp;
                }
            }
        }

        if (hit)
        {
            // contact refinement along the curved ray inside the straddled coarse interval
            if (cur_u > prev_u)
            {
                float fine_du = (cur_u - prev_u) / (float)POM_REFINE_STEPS;
                [loop]
                for (uint r = 1; r < POM_REFINE_STEPS; r++)
                {
                    float step_u     = prev_u + fine_du;
                    float step_layer = 1.0f - step_u + 0.5f * curvature_bend * step_u * step_u;
                    float step_samp  = parallax_sample_height(texture_index, uv - total_uv * step_u, dx, dy);
                    if (step_layer <= step_samp)
                    {
                        cur_u     = step_u;
                        cur_layer = step_layer;
                        cur_samp  = step_samp;
                        break;
                    }

                    prev_u     = step_u;
                    prev_layer = step_layer;
                    prev_samp  = step_samp;
                }
            }

            // analytical intersection between the ray and the linear segment connecting the two samples
            float h_above_prev = max(prev_layer - prev_samp, 0.0f);
            float h_below_cur  = max(cur_samp   - cur_layer, 0.0f);
            float t            = h_above_prev / max(h_above_prev + h_below_cur, 1e-5f);
            hit_u              = lerp(prev_u, cur_u, t);
            hit_height         = lerp(prev_samp, cur_samp, t);
        }
        else
        {
            // ray grazed past a convex horizon without hitting; anchor at the closest grazed relief point
            hit_u      = best_u;
            hit_height = best_samp;
        }
    }

    float2 hit_uv = uv - total_uv * hit_u;

    // directional sun relief self-shadowing: walk from the displaced hit toward the sun and accumulate
    // the steepest blocker angle for soft, depth-accurate micro-shadows in crevices and mortar joints
    if (l_tangent.z > 0.02f && hit_height < 0.99f)
    {
        float2 light_uv = l_tangent.xy / max(l_tangent.z, POM_MIN_COSINE) * max_disp * (1.0f - hit_height);
        float  s_dither = is_taa_enabled() ? noise_blue(position_screen, true) : 0.5f;
        float  shadow   = 0.0f;
        [unroll(POM_SHADOW_STEPS)]
        for (uint i = 0; i < POM_SHADOW_STEPS; i++)
        {
            float s      = ((float)i + 0.25f + 0.75f * s_dither) / (float)POM_SHADOW_STEPS;
            float ray_h  = lerp(hit_height, 1.0f, s);
            float samp_h = parallax_sample_height(texture_index, hit_uv + light_uv * s, dx, dy);
            shadow       = max(shadow, (samp_h - ray_h) / s);
        }
        relief_shadow = saturate(shadow * POM_SHADOW_HARDNESS) * saturate(l_tangent.z * 8.0f);
    }

    return hit_uv;
}

// terrain relief dies off a little later at grazing angles than a wall does, the ground is nearly always seen
// at a shallow angle and a fade tuned for facing surfaces would leave it flat past a few metres
float terrain_parallax_fade(float distance, float n_dot_v)
{
    float distance_fade = saturate((terrain_parallax_fade_end - distance) / (terrain_parallax_fade_end - terrain_parallax_fade_start));
    float grazing_fade  = smoothstep(0.0f, 0.06f, n_dot_v);
    return distance_fade * grazing_fade;
}

// Return the fraction of the relief traversed so each projection can follow
// the same world-space hit, even on a cliff sampled from two directions.
// shadow comes back as how much of the sun the relief around the hit hides, 0 lit to 1 buried
float terrain_parallax_travel(
    TerrainParallax parallax,
    float2 uv,
    float2 duvdx,
    float2 duvdy,
    float3 v_tangent,
    float3 l_tangent,
    float2 depth_uv,
    float2 position_screen,
    out float shadow
)
{
    shadow = 0.0f;
    terrain_limit_aniso(duvdx, duvdy);

    float n_dot_v = saturate(v_tangent.z);
    float2 ray_uv = v_tangent.xy / max(n_dot_v, TERRAIN_POM_MIN_COSINE) * depth_uv;
    // Solve the UV Jacobian for the screen length of this ray. A fixed
    // angle budget missed thin ridges in the first few metres on foot.
    float det = duvdx.x * duvdy.y - duvdx.y * duvdy.x;
    float2 ray_pixels = float2(ray_uv.x * duvdy.y - ray_uv.y * duvdy.x,
                               ray_uv.y * duvdx.x - ray_uv.x * duvdx.y) / max(abs(det), 1e-12f);
    float base_steps = lerp(TERRAIN_POM_GRAZING_STEPS, TERRAIN_POM_MIN_STEPS, n_dot_v);
    float extra = smoothstep(5.0f, 36.0f, length(ray_pixels));
    uint num_steps = (uint)round(lerp(base_steps, (float)TERRAIN_POM_MAX_STEPS, extra));
    // March local offsets. At island coordinates an entire refinement
    // step can otherwise round away when added to a world-space UV.
    float4 origin    = frac(float4(uv * parallax.tiling[0], uv * parallax.tiling[1]));
    float2 delta_uv  = ray_uv / num_steps;
    float  layer_h   = 1.0f / num_steps;
    float2 cur_uv    = 0.0f;
    float  cur_layer = 1.0f;

    // the bracket opens at the undisplaced surface, so a texel that is already a peak resolves between
    // there and the first slice instead of snapping to the slice
    float2 prev_uv    = cur_uv;
    float  prev_layer = cur_layer;

    // shift the layer grid by a fraction of a step, taa averages the moving slices away
    if (is_taa_enabled())
    {
        float dither = lerp(noise_blue(position_screen, false), 0.5f, extra);
        cur_uv      -= delta_uv * dither;
        cur_layer   -= layer_h * dither;
    }
    float cur_samp  = terrain_parallax_height(parallax, origin, cur_uv, duvdx, duvdy);
    float prev_samp = cur_samp;

    // The dithered layer starts at or below one. Allow one extra step for rounding.
    [loop]
    for (uint step = 0; step <= (uint)TERRAIN_POM_MAX_STEPS && cur_layer > cur_samp && cur_layer > 0.0f; ++step)
    {
        prev_uv    = cur_uv;
        prev_layer = cur_layer;
        prev_samp  = cur_samp;

        cur_uv    -= delta_uv;
        cur_layer -= layer_h;
        cur_samp   = terrain_parallax_height(parallax, origin, cur_uv, duvdx, duvdy);
    }

    // contact refinement, the coarse march only says which slice the ray enters the relief in, walking that
    // slice again in finer steps from its near side finds the first crossing inside it, so a pebble thinner
    // than a coarse slice keeps its near edge and the field is resolved at coarse times refine slices
    float2 fine_uv    = (cur_uv - prev_uv) / (float)TERRAIN_POM_REFINE_STEPS;
    float  fine_layer = (cur_layer - prev_layer) / (float)TERRAIN_POM_REFINE_STEPS;
    if (fine_layer < 0.0f)
    {
        [loop]
        for (uint i = 1; i < TERRAIN_POM_REFINE_STEPS; i++)
        {
            float2 step_uv    = prev_uv + fine_uv;
            float  step_layer = prev_layer + fine_layer;
            float  step_samp  = terrain_parallax_height(parallax, origin, step_uv, duvdx, duvdy);
            if (step_layer <= step_samp)
            {
                cur_uv    = step_uv;
                cur_layer = step_layer;
                cur_samp  = step_samp;
                break;
            }

            prev_uv    = step_uv;
            prev_layer = step_layer;
            prev_samp  = step_samp;
        }
    }

    // the ray crossed the surface between the last two samples, intersect it with the segment joining them
    float h_above_prev = max(prev_layer - prev_samp, 0.0f);
    float h_below_cur  = max(cur_samp   - cur_layer, 0.0f);
    float t            = h_above_prev / max(h_above_prev + h_below_cur, 1e-5f);
    float2 hit_uv      = lerp(prev_uv, cur_uv, t);
    float  hit_height  = lerp(prev_samp, cur_samp, t);

    // walk from the hit toward the sun until the ray clears the top of the relief, anything standing above
    // it on the way is a blocker, how far it stands above over how far away it is gives the penumbra
    if (l_tangent.z > 0.02f)
    {
        float2 light_uv = l_tangent.xy / max(l_tangent.z, TERRAIN_POM_MIN_COSINE) * depth_uv * (1.0f - hit_height);
        float  dither   = is_taa_enabled() ? lerp(noise_blue(position_screen, true), 0.5f, extra) : 0.5f;
        [unroll(TERRAIN_POM_SHADOW_STEPS)]
        for (uint i = 0; i < TERRAIN_POM_SHADOW_STEPS; i++)
        {
            float s      = ((float)i + 0.25f + 0.75f * dither) / (float)TERRAIN_POM_SHADOW_STEPS;
            float ray    = lerp(hit_height, 1.0f, s);
            float height = terrain_parallax_height(parallax, origin, hit_uv + light_uv * s, duvdx, duvdy);
            shadow       = max(shadow, (height - ray) / s);
        }
        shadow = saturate(shadow * TERRAIN_POM_SHADOW_HARDNESS) * saturate(l_tangent.z * 8.0f);
    }

    return saturate(1.0f - lerp(prev_layer, cur_layer, t));
}

// compute grass blade color with variation
float3 compute_grass_color(float height_percent, float variation)
{
    float t = smoothstep(0.2f, 1.0f, height_percent);
    float3 leaf_tint = lerp(grass_mature, grass_fresh, smoothstep(0.0f, 0.45f, variation));
    leaf_tint = lerp(leaf_tint, grass_olive, smoothstep(0.45f, 0.82f, variation));
    float straw = smoothstep(0.82f, 1.0f, variation);
    leaf_tint = lerp(leaf_tint, grass_straw, straw * lerp(0.7f, 1.0f, buffer_frame.grass_dryness));
    float3 root_tint = grass_base * lerp(0.85f, 1.15f, variation);
    root_tint = lerp(root_tint, grass_straw * 0.34f, straw * buffer_frame.grass_dryness);
    return lerp(root_tint, leaf_tint, t);
}

// grass seen from near root thatch all the way to the horizon: the terrain under a meadow carries a
// dark mossy root-thatch undercoat beneath the near blades and ramps smoothly into a multi-scale
// populated grass & low-scrub carpet as the real blades thin out, gated by the same biome, altitude,
// ground, slope and patch rules the populate pass uses so meadows never turn bald
static const float grass_far_near_undercoat = 0.21f; // retain the scanned leaves and stones between close blades
static const float grass_far_mid_cover      = 0.76f;
static const float grass_far_top_cover      = 0.82f;
static const float grass_far_brightness     = 1.0f;  // opaque ground has no transmission, this stands in for the light blades let through
static const float grass_far_slope_reach    = 0.21f; // radians past the blade slope limit over which the far carpet thins out
static const float grass_far_straw          = 0.8f;  // share of the dry patches the carpet shows, a flat average reads drier than the blades do
static const float grass_far_undergrowth    = 0.36f; // how thick the carpet stands on woodland soil that grows no blades

// 0 where the blades carry the meadow, 1 before the last ring fades, so the soil between thinning blades closes up first
float grass_far_solid(float distance)
{
    float4 fade = buffer_frame.grass_far_fade;
    // short blade rings must not pull it closer, up to here the scanned ground still shows its own detail
    float start = min(fade.x * 2.0f, fade.y * 0.3f);
    return buffer_frame.grass_far_tint.w > 0.0f ? smoothstep(start, max(fade.y * 0.65f, 110.0f), distance) : 0.0f;
}

// the clearing is the heart of the bare ground between pockets, as fractions of the pocket threshold in the
// uniform patch space, fully bare below inner and gone by outer, the ground between outer and the pocket edge
// keeps its own layer, the layer scoring is not linear in this so the share of soil on screen has to be looked at
static const float grass_clearing_inner = 0.16f;
static const float grass_clearing_outer = 0.76f;

struct GrassGround
{
    float density;  // how thick the grass slot stands here, biome, altitude, slope and pocket together
    float clearing; // 1 in the heart of the bare ground between pockets, 0 under a pocket and where no grass could grow anyway
};

// where the grass slot grows and where it leaves the ground open, the same gates the populate pass runs
// far is grass_far_solid, distant scrub and tussocks hold on to slopes that are too steep for the blades
GrassGround grass_ground_evaluate(float3 position_world, float3 normal_world, float footprint, float far)
{
    GrassGround ground;
    ground.density  = 0.0f;
    ground.clearing = 0.0f;

    if (buffer_frame.grass_far_tint.w <= 0.0f)
    {
        return ground;
    }

    float4 fade = buffer_frame.grass_far_fade;
    float4 gate = buffer_frame.grass_far_gate;

    float h_min      = buffer_frame.grass_far_patch.z;
    float h_max      = buffer_frame.grass_far_patch.w;
    float height_fit = 1.0f;
    if (h_max > h_min)
    {
        height_fit = smoothstep(h_min - 1.0f, h_min + 2.5f, position_world.y)
                   * (1.0f - smoothstep(h_max - 28.0f, h_max + 6.0f, position_world.y));
        if (height_fit <= 0.0f)
        {
            return ground;
        }
    }

    float slope_reach = grass_far_slope_reach * far;
    float slope_fit   = saturate((acos(saturate(gate.y)) + slope_reach - acos(saturate(normal_world.y))) / max(grass_slope_fade, slope_reach));
    if (slope_fit <= 0.0f)
    {
        return ground;
    }

    float2 normalized = (position_world.xz - buffer_frame.terrain_height_mapping.xy) * buffer_frame.terrain_height_mapping.zw;
    if (any(normalized < 0.0f) || any(normalized > 1.0f))
    {
        return ground;
    }

    uint mask_w;
    uint mask_h;
    tex_terrain_prop_mask.GetDimensions(mask_w, mask_h);
    float2 mask_size = float2(mask_w, mask_h);
    float2 mask_uv   = (normalized * (mask_size - 1.0f) + 0.5f) / mask_size;

    uint ground_mask = (uint)gate.z;
    if (ground_mask != 0u)
    {
        float index_a = tex_terrain_prop_mask.SampleLevel(GET_SAMPLER(sampler_point_clamp), mask_uv, 0).a;
        uint dominant = min((uint)(index_a * 255.0f + 0.5f), grass_ground_layer_max - 1u);
        if ((ground_mask & (1u << dominant)) == 0u)
        {
            return ground;
        }
    }

    float biome = 1.0f;
    if (gate.x >= 0.0f)
    {
        float4 mask   = tex_terrain_prop_mask.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), mask_uv, 0);
        uint channel  = (uint)gate.w;
        float grass_w = channel == 0u ? mask.r : (channel == 1u ? mask.g : mask.b);
        biome         = saturate((grass_w - gate.x) / grass_biome_gain);
        // soil that only carries trees and shrubs still greens over from afar, the litter between them is too small to see
        // and even bare hills carry a thin, broken cover of weeds
        [branch]
        if (channel == 0u && far > 0.0f && biome < grass_far_undergrowth)
        {
            float weeds = 0.6f + 0.35f * grass_value_noise(position_world.xz * 0.021f, 0x2d9u);
            biome       = max(biome, grass_far_undergrowth * far * max(smoothstep(0.12f, 0.45f, mask.g), weeds));
        }
        // Both density and clearing are zero outside the biome. Skip the patch noise there.
        [branch]
        if (biome == 0.0f)
            return ground;
        if (channel == 0u)
            biome *= grass_understory(position_world.xz, mask.g);
    }

    // once a pocket spans only a few pixels its outline can only alias, so it settles into the share of
    // ground the patches take on average
    float patch_size     = abs(fade.w);
    float patch_coverage = saturate(buffer_frame.grass_far_patch.x);
    bool  invert         = fade.w < 0.0f;
    float patch          = 1.0f;
    float patch_mean     = 1.0f;
    float clearing       = 0.0f;
    if (patch_size > 0.0f && patch_coverage < 1.0f)
    {
        float u    = grass_patch_field(position_world.xz, patch_size);
        patch      = grass_patch_threshold(u, patch_coverage, buffer_frame.grass_far_patch.y, invert);
        patch_mean = patch_coverage;

        // an inverted slot grows on the bare ground itself, it leaves no clearing behind
        if (!invert)
        {
            float threshold = 1.0f - patch_coverage;
            clearing        = 1.0f - smoothstep(threshold * grass_clearing_inner, threshold * grass_clearing_outer, u);
        }
    }
    // the pocket settles into its mean, the clearing settles into nothing, a constant share of soil over every
    // far hillside would tint the whole meadow instead of marking where the blades stop
    float settle = saturate(footprint * 6.0f / max(patch_size, 0.01f));
    patch        = lerp(patch, patch_mean, settle);
    clearing    *= 1.0f - settle;

    ground.density  = biome * height_fit * slope_fit * patch;
    ground.clearing = biome * height_fit * slope_fit * clearing;
    return ground;
}

float grass_far_cover(float3 normal_world, float3 view_direction, float distance, float density, out float ring_blend)
{
    ring_blend = 0.0f;
    if (buffer_frame.grass_far_tint.w <= 0.0f || density <= 0.0f)
    {
        return 0.0f;
    }

    float4 fade      = buffer_frame.grass_far_fade;
    float  mid_t     = smoothstep(fade.x, fade.y, distance);
    float  far_t     = smoothstep(fade.y, fade.z, distance);
    ring_blend       = saturate(mid_t * 0.80f + far_t * 0.20f);
    float  ring      = lerp(lerp(grass_far_near_undercoat, grass_far_mid_cover, mid_t), 1.0f, far_t);

    // a meadow hides more of the ground the flatter it is seen, beer lambert through the blade layer
    float n_dot_v = saturate(abs(dot(normal_world, view_direction)));
    float opacity = 1.0f - pow(saturate(1.0f - grass_far_top_cover * density), 1.0f / max(n_dot_v, 0.18f));
    return opacity * ring;
}

float3 grass_far_color(float3 position_world, float n_dot_v, float ring_blend)
{
    // Near the feet the carpet sits beneath real 3D blades so it should read as shaded root thatch;
    // farther out, grazing angles see warm sunlit blade tips while overhead views look deeper into the sward.
    float height_view   = lerp(0.76f, 0.48f, saturate(n_dot_v));
    float height_sample = lerp(0.42f, height_view, ring_blend);
    float3 leaf = (
        compute_grass_color(height_sample, 0.125f) +
        compute_grass_color(height_sample, 0.375f) +
        compute_grass_color(height_sample, 0.625f) +
        compute_grass_color(height_sample, 0.875f)
    ) * 0.25f;

    if (buffer_frame.grass_dryness > 0.0f)
    {
        float dry = grass_dry_patch(grass_meadow_field(position_world.xz));
        // Most blades only reach straw near the end of the variation ramp.
        leaf = lerp(leaf, compute_grass_color(height_sample, 1.0f), dry * dry * grass_far_straw);
    }

    // Match the warm chlorophyll tip tint applied in GRASS_SPECIALIZED so the handoff has no colour step
    float tip_warmth = smoothstep(0.54f, 0.95f, height_sample) * 0.24f;
    leaf             = lerp(leaf, leaf * float3(1.18f, 1.12f, 0.72f), tip_warmth);

    // Multi-scale meadow colour rhythm: hillside swales (~34m) + broad sun/moisture drift (~115m)
    float drift_mid   = grass_value_noise(position_world.xz * (1.0f / 29.0f), 0x3c1u) * 0.5f + 0.5f;
    float drift_macro = grass_value_noise(position_world.xz * (1.0f / 112.0f), 0x5a7u) * 0.5f + 0.5f;
    float3 warm_shift = lerp(float3(0.88f, 0.98f, 0.90f), float3(1.16f, 1.08f, 0.78f), drift_macro);
    return leaf * buffer_frame.grass_far_tint.rgb * warm_shift * lerp(0.88f, 1.16f, drift_mid) * grass_far_brightness;
}

// Gaussian color variation around a species' ideal linear RGB color:
// rotates hue around the achromatic axis, varies saturation (rich vs soft pastel),
// and modulates lightness via zero-mean N(0, 1) draws so most blooms stay close to their ideal color.
float3 apply_gaussian_flower_variation(float3 col, float g_hue, float g_sat, float g_val, float hue_sigma, float sat_sigma, float val_sigma)
{
    float angle    = g_hue * hue_sigma;
    float c        = cos(angle);
    float s        = sin(angle);
    const float3 k = float3(0.57735027f, 0.57735027f, 0.57735027f);
    col            = col * c + cross(k, col) * s + k * dot(k, col) * (1.0f - c);
    col            = max(col, 0.0f);

    float luma = luminance(col);
    col        = max(lerp(luma.xxx, col, 1.0f + g_sat * sat_sigma), 0.0f);
    col       *= 1.0f + g_val * val_sigma;
    return saturate(col);
}

// Physically calibrated Greek Mediterranean wildflower shading using uv.y part encoding:
// [0, 1) stem/leaves/calyx, [1, 2) cupped petals, [2, 3) domed pollen/stamen disc.
float3 compute_flower_color(float2 uv, float packed_variant)
{
    int   species = clamp((int)floor(packed_variant), 0, 4);
    float plant   = frac(packed_variant);

    // Quantize per-plant seed to a 10-bit integer id so barycentric interpolation stays identical across every pixel of a bloom.
    uint plant_id = (uint)round(saturate(plant) * 1023.0f);
    uint h0       = hash_mix(plant_id * 747796405u + (uint)species * 2891336453u + 0x9e3779b9u);
    uint h1       = hash_mix(h0 ^ 0x85ebca6bu);
    uint h2       = hash_mix(h1 ^ 0xc2b2ae35u);
    uint h3       = hash_mix(h2 ^ 0x27d4eb2du);

    // Box-Muller transform -> 3 independent zero-mean Gaussian N(0, 1) draws, clamped at +/-2.5 sigma so species stay unmistakable.
    float u0    = max(hash_unit(h0), 1e-4f);
    float u1    = hash_unit(h1);
    float u2    = max(hash_unit(h2), 1e-4f);
    float u3    = hash_unit(h3);
    float r0    = sqrt(-2.0f * log(u0));
    float r1    = sqrt(-2.0f * log(u2));
    float g_hue = clamp(r0 * cos(PI2 * u1), -2.5f, 2.5f);
    float g_sat = clamp(r0 * sin(PI2 * u1), -2.5f, 2.5f);
    float g_val = clamp(r1 * cos(PI2 * u3), -2.5f, 2.5f);

    if (uv.y < 1.0f)
    {
        float stem_t = saturate(uv.y);
        float3 green = lerp(flower_stem_base, flower_stem_tip, smoothstep(0.05f, 0.92f, stem_t));
        // Gentle Gaussian olive/fresh variation along the stem
        green        = apply_gaussian_flower_variation(green, g_hue, g_sat, g_val, 0.05f, 0.10f, 0.08f);
        return green * lerp(0.80f, 1.05f, stem_t);
    }

    float3 petal_main  = float3(0.56f, 0.54f, 0.46f);
    float3 petal_base  = float3(0.32f, 0.28f, 0.14f);
    float3 petal_tip   = float3(0.64f, 0.62f, 0.56f);
    float3 disc_center = float3(0.46f, 0.30f, 0.03f);
    float3 disc_rim    = float3(0.28f, 0.16f, 0.02f);
    float  hue_sigma   = 0.09f;
    float  sat_sigma   = 0.18f;
    float  val_sigma   = 0.12f;

    if (species == 0)
    {
        // Greek Field Poppy (Papaver rhoeas): photographic desaturated crimson with velvety black basal heart
        petal_main  = float3(0.28f, 0.038f, 0.026f);
        petal_base  = float3(0.014f, 0.010f, 0.012f);
        petal_tip   = float3(0.36f, 0.058f, 0.034f);
        disc_center = float3(0.040f, 0.048f, 0.020f);
        disc_rim    = float3(0.012f, 0.010f, 0.014f);
        hue_sigma   = 0.06f;
        sat_sigma   = 0.12f;
        val_sigma   = 0.12f;
    }
    else if (species == 1)
    {
        // Wild Chamomile / Daisy (Anthemis): warm muted ivory-cream petals + earthy ochre pollen dome
        petal_main  = float3(0.38f, 0.365f, 0.315f);
        petal_base  = float3(0.25f, 0.235f, 0.165f);
        petal_tip   = float3(0.45f, 0.435f, 0.385f);
        disc_center = float3(0.34f, 0.23f, 0.036f);
        disc_rim    = float3(0.21f, 0.135f, 0.022f);
        hue_sigma   = 0.05f;
        sat_sigma   = 0.14f;
        val_sigma   = 0.10f;
    }
    else if (species == 2)
    {
        // Mediterranean Wild Sage / Lavender: muted dusty lavender-grey (never neon purple)
        petal_main  = float3(0.145f, 0.132f, 0.225f);
        petal_base  = float3(0.075f, 0.068f, 0.130f);
        petal_tip   = float3(0.205f, 0.188f, 0.285f);
        disc_center = float3(0.26f, 0.22f, 0.115f);
        disc_rim    = float3(0.105f, 0.090f, 0.165f);
        hue_sigma   = 0.09f;
        sat_sigma   = 0.14f;
        val_sigma   = 0.12f;
    }
    else if (species == 3)
    {
        // Crown Daisy / Buttercup (Glebionis coronaria): luminous sunlit meadow buttercup gold
        petal_main  = float3(0.62f, 0.48f, 0.045f);
        petal_base  = float3(0.42f, 0.28f, 0.024f);
        petal_tip   = float3(0.76f, 0.62f, 0.068f);
        disc_center = float3(0.36f, 0.22f, 0.028f);
        disc_rim    = float3(0.22f, 0.13f, 0.018f);
        hue_sigma   = 0.06f;
        sat_sigma   = 0.12f;
        val_sigma   = 0.10f;
    }
    else
    {
        // Ionian Pink Rockrose (Cistus creticus): papery muted dusty rose-blush
        petal_main  = float3(0.275f, 0.125f, 0.165f);
        petal_base  = float3(0.225f, 0.165f, 0.075f);
        petal_tip   = float3(0.345f, 0.185f, 0.225f);
        disc_center = float3(0.38f, 0.27f, 0.048f);
        disc_rim    = float3(0.26f, 0.165f, 0.030f);
        hue_sigma   = 0.08f;
        sat_sigma   = 0.14f;
        val_sigma   = 0.12f;
    }

    if (uv.y >= 2.0f)
    {
        float  r     = saturate(uv.y - 2.0f);
        float  grain = 0.88f + 0.20f * foliage_value_noise(float2(uv.x * 16.0f + plant * 19.0f, r * 12.0f));
        float3 disc  = lerp(disc_center, disc_rim, smoothstep(0.15f, 0.95f, r)) * grain;
        return apply_gaussian_flower_variation(disc, g_hue, g_sat, g_val, hue_sigma * 0.5f, sat_sigma * 0.5f, val_sigma * 0.75f);
    }

    float  t      = saturate(uv.y - 1.0f);
    float  edge   = abs(uv.x * 2.0f - 1.0f);
    // Organic papery mottling + subtle petal-cup depth instead of synthetic cosine stripes
    float  mottle = 0.92f + 0.16f * foliage_value_noise(float2(uv.x * 7.5f + plant * 23.0f, t * 5.5f + species * 3.1f));
    float  cup_ao = lerp(0.68f, 1.0f, smoothstep(0.0f, 0.42f, t));
    float3 col    = lerp(petal_base, petal_main, smoothstep(0.04f, species == 0 ? 0.34f : 0.24f, t));
    col           = lerp(col, petal_tip, smoothstep(0.55f, 1.0f, t));
    col           = apply_gaussian_flower_variation(col, g_hue, g_sat, g_val, hue_sigma, sat_sigma, val_sigma);
    col          *= mottle * cup_ao * lerp(1.0f, 0.92f, edge * edge);
    return col;
}

// The geometry supplies the outline of each blade, stem, petal and disc.
// Reproject the scan only within its padded strip. The original UVs still
// select the flower part, and bending, depth and coverage are unchanged.
void shade_meadow_scan(gbuffer_vertex vertex, MaterialParameters material, bool blade,
    float3 camera_to_pixel, float distance, inout float3 albedo, inout float3 normal,
    inout float roughness, inout float occlusion)
{
    float2 native_uv = vertex.uv_misc.xy;
    float part = blade ? 0.0f : min(floor(native_uv.y), 2.0f);
    float2 local_uv = saturate(native_uv - float2(0.0f, part));
    float2 size = blade ? float2(0.25f, 1.0f) : float2(0.5f, part == 0.0f ? 0.5f : 0.25f);
    float variant = floor(frac(vertex.uv_misc.w * 13.0f + 0.17f) / size.x);
    float2 origin = float2(variant * size.x, part == 0.0f ? 0.0f : 0.25f * (part + 1.0f));
    float2 inset = blade ? float2(0.125f, 0.03125f) : 0.0625f;
    float2 scale = size * (1.0f - 2.0f * inset);
#ifdef VISIBILITY_RESOLVE
    float2 dx = vis_duv_dx * scale;
    float2 dy = vis_duv_dy * scale;
#else
    float2 dx = ddx(native_uv) * scale;
    float2 dy = ddy(native_uv) * scale;
#endif
    float weight = 1.0f - smoothstep(5.0f, 15.0f, distance);
    if (weight <= 0.0f)
        return;

    float2 uv = origin + size * inset + scale * local_uv;
    // A tilted petal can be several texels deep along one axis but still
    // magnified across its veins. Preserve that detail in all five samples.
    const uint scan_sampler = blade ? sampler_bilinear_wrap : sampler_anisotropic_wrap;
    float3 t = normalize(vertex.tangent - normal * dot(vertex.tangent, normal));
    float3 b = cross(normal, t);
    // A short, bounded height search only for close-ups. At most 2 px across
    // the grass strip, or 4 px across the wider petal, well inside the gutter.
    if (distance < 3.0f && material.height > 0.0f)
    {
        float3 v = -camera_to_pixel / max(distance, 1e-4f);
        float2 slope = float2(dot(t, v), dot(b, v)) / max(abs(dot(normal, v)), 0.28f);
        float fade = 1.0f - smoothstep(1.0f, 3.0f, distance);
        float2 ray = clamp(slope, -3.0f, 3.0f) * (material.height * POM_HEIGHT_SCALE * fade);
        ray *= scale * float2(1.0f, blade || part == 0.0f ? 0.07f : 0.80f);
        // Intersect the ray with the line between the two measured heights.
        // Continuous interpolation avoids snapping between discrete UV steps.
        float h0 = GET_TEXTURE(material_texture_index_packed).SampleGrad(GET_SAMPLER(scan_sampler), uv + ray * 0.5f, dx, dy).a;
        float h1 = GET_TEXTURE(material_texture_index_packed).SampleGrad(GET_SAMPLER(scan_sampler), uv - ray * 0.5f, dx, dy).a;
        float hit = (1.0f - h0) / max(1.0f - h0 + h1, 1e-4f);
        uv += ray * (0.5f - hit);
    }

    float3 pigment = GET_TEXTURE(material_texture_index_albedo).SampleGrad(GET_SAMPLER(scan_sampler), uv, dx, dy).rgb;
    float2 xy = GET_TEXTURE(material_texture_index_normal).SampleGrad(GET_SAMPLER(scan_sampler), uv, dx, dy).xy * 2.0f - 1.0f;
    float4 orm = GET_TEXTURE(material_texture_index_packed).SampleGrad(GET_SAMPLER(scan_sampler), uv, dx, dy);
    if (material.is_albedo_srgb())
        pigment = srgb_to_linear(pigment);
    // The scan carries relative pigment around 1/3 linear. Preserve the
    // per-plant dry season, species palette, root shade and petal cup.
    albedo = saturate(albedo * lerp(1.0f, pigment * 3.0f, weight));
    occlusion *= lerp(1.0f, orm.r, weight);
    float dry = blade ? smoothstep(0.45f, 0.95f, vertex.uv_misc.w) : 0.0f;
    roughness = lerp(roughness, orm.g, weight * (0.84f - 0.65f * dry));
    normal = normalize(normal + (t * xy.x + b * xy.y) * (weight * saturate(material.normal)));
}

// Gravity-capillary waves from a small impact area around the mesh pivot.
// Stagger the origins within the spray and filter each band by pixel size.
float2 pool_slope(float2 p, float footprint, out float bubbles, out float curvature)
{
    const float4 waves[4] = // source xz (m), angular wavenumber (rad/m), peak slope
    {
        float4( 0.021f, -0.013f,  39.0f, 0.117f),
        float4(-0.056f,  0.044f,  66.0f, 0.087f),
        float4( 0.078f,  0.068f, 118.0f, 0.056f),
        float4(-0.042f, -0.093f, 202.0f, 0.040f)
    };
    float time = (float)buffer_frame.time;
    float2 slope = 0.0f;
    curvature = 0.0f;
    [unroll] for (uint i = 0u; i < 4u; ++i)
    {
        float2 radial = p - waves[i].xy;
        float r = length(radial);
        float k = waves[i].z;
        float omega = sqrt(k * (9.81f + 0.000072f * k * k));
        float phase = k * r - omega * time;
        float response = waves[i].w * (1.0f - smoothstep(0.9f, PI, k * footprint)) * rsqrt(1.0f + 4.0f * r);
        slope += radial / max(r, 0.012f) * (response * cos(phase));
        // The shortest bands are blurred out by the finite solar disk.
        curvature += k * response * sin(phase) / (1.0f + 0.00010f * k * k);
    }
    // Broad return waves break the symmetry of the outgoing rings.
    float2 echo = cos(float2(dot(p, float2(22,-17)), dot(p, float2(9,40))) + time * float2(16.5f,20.1f));
    slope += (float2(0.79,-0.61) * echo.x + float2(0.22,0.98) * echo.y) * (0.014f * saturate(1.0f - footprint * 16.0f));
    float impact = 1.0f - smoothstep(0.10f, 0.24f, length(p));
    bubbles = impact * (0.055f + 0.45f * smoothstep(0.12f, 0.23f, length(slope)));
    return slope;
}

// Keep directional detail on baked crowns beyond the nearby shadow casters.
// Both raster and visibility-buffer draws use the same depth atlas and fade.
float canopy_sun_shadow(gbuffer_vertex vertex, float3 bitangent, float2 uv_frames, float depth_z, float camera_distance)
{
    const float fade_end = 700.0f;
    [branch] if (camera_distance >= fade_end || buffer_frame.cluster_light_count == 0u)
        return 0.0f;

    float3 sun = normalize(-light_parameters[0].direction);
    float3 direction = float3(dot(sun, vertex.tangent), dot(sun, bitangent), dot(sun, vertex.normal));
    float weight = 1.0f - smoothstep(420.0f, fade_end, camera_distance);
    return impostor_raymarch_sun_shadow(uv_frames, depth_z, direction, noise_blue(vertex.position.xy)) * weight;
}

// value noise in x with its gradient in yz
float3 river_noise(float2 p, uint seed)
{
    int2 i    = int2(floor(p));
    float2 f  = frac(p);
    float2 u  = f * f * f * (f * (f * 6.0f - 15.0f) + 10.0f);
    float2 du = 30.0f * f * f * (f * (f - 2.0f) + 1.0f);
    float a   = hash_unit(hash_u32((uint)i.x,      (uint)i.y,      seed));
    float b   = hash_unit(hash_u32((uint)i.x + 1u, (uint)i.y,      seed));
    float c   = hash_unit(hash_u32((uint)i.x,      (uint)i.y + 1u, seed));
    float d   = hash_unit(hash_u32((uint)i.x + 1u, (uint)i.y + 1u, seed));
    float k   = a - b - c + d;
    return float3(a + (b - a) * u.x + (c - a) * u.y + k * u.x * u.y, du * float2(b - a + k * u.y, c - a + k * u.x));
}

// the surface of running water, two copies of the ripples drift with the current and cross fade before
// either has stretched, xy the slope along and across the flow, z and w a coarse and a fine froth pattern
float4 river_flow(float2 position, float2 along, float speed, float amplitude)
{
    const float period = 2.4f;
    const float time   = (float)buffer_frame.time;
    float2 slope       = 0.0f;
    float2 froth       = 0.0f;
    [unroll]
    for (uint copy = 0; copy < 2; copy++)
    {
        float cycle  = time / period + copy * 0.5f + river_noise(position * 0.07f, 0x91u).x;
        float phase  = frac(cycle);
        float weight = 1.0f - abs(phase * 2.0f - 1.0f);
        // every restart lands elsewhere in the pattern, so no patch is seen twice
        float2 p     = position - along * speed * period * (phase - 0.5f) + floor(cycle) * float2(3.17f, 7.71f) + copy * 19.3f;
        float3 broad = river_noise(p * 1.1f, 0x21u);
        float3 mid   = river_noise(p * 2.9f + broad.x, 0x22u);
        float3 fine  = river_noise(p * 7.3f + mid.x, 0x23u);
        slope       += weight * (broad.yz * 0.045f + mid.yz * 0.060f + fine.yz * 0.050f);
        froth       += weight * float2(broad.x * 0.4f + mid.x * 0.6f, fine.x);
    }
    slope *= amplitude;
    return float4(dot(slope, along), dot(slope, float2(-along.y, along.x)), froth);
}

#ifdef VISIBILITY_RESOLVE
gbuffer evaluate_gbuffer(gbuffer_vertex vertex, bool is_front_face, float3 dpdx_world, float3 dpdy_world, float3 face_normal_in, float3 dndx_normal, float3 dndy_normal)
{
#elif defined(GRASS_SPECIALIZED)
#if !defined(API_WEBGPU)
[earlydepthstencil]
#endif
gbuffer main_ps(gbuffer_scatter_vertex packed, bool is_front_face : SV_IsFrontFace)
{
    gbuffer_vertex vertex = unpack_gbuffer_scatter(packed);
#elif defined(INDIRECT_DRAW)
#if !defined(API_WEBGPU)
[earlydepthstencil]
#endif
gbuffer main_ps(gbuffer_indirect_vertex packed, bool is_front_face : SV_IsFrontFace)
{
    gbuffer_vertex vertex = unpack_gbuffer_indirect(packed);
#else
gbuffer main_ps(gbuffer_vertex vertex, bool is_front_face : SV_IsFrontFace)
{
#endif
    // restore material index from vertex output (works for both indirect and cpu-driven draws)
    pass_load_draw_data_from_vertex(vertex.material_index);

    // material setup
    MaterialParameters material = GetMaterial();
    bool has_terrain_layers = material.terrain_layer_count > 0u;
#if defined(MATERIAL_BIN_STANDARD)
    // the classify pass only routes materials without these paths here, clearing them lets the compiler drop the code
    material.flags          &= ~(VIS_MATERIAL_FULL_FLAGS | VIS_MATERIAL_FLAG_TERRAIN | VIS_MATERIAL_FLAG_HEIGHT);
    material.flake_strength  = 0.0f;
    material.terrain_coating = 0.0f;
#elif defined(MATERIAL_BIN_ROAD)
    // These conditions were checked once per meshlet. Keep the same asphalt,
    // decals, shoulder blend, wetness and motion as the full opaque kernel.
    material.flags           = (material.flags & VIS_ROAD_MATERIAL_FLAGS) | VIS_ROAD_SURFACE;
    material.flake_strength  = 0.0f;
    material.terrain_coating = 0.0f;
    vertex.draw_flags       &= ~VIS_ROAD_EXCLUDED_DRAW_FLAGS;
#elif defined(MATERIAL_BIN_TERRAIN)
    // material_resolve_bin routes layerless terrain to the full kernel, so the fallback is dead here.
    material.flags           = (material.flags & ~VIS_MATERIAL_FULL_FLAGS) | VIS_MATERIAL_FLAG_TERRAIN;
    material.flake_strength  = 0.0f;
    has_terrain_layers       = true;
#endif
    Surface surface;
#ifdef GRASS_SPECIALIZED
    // Grass cannot enter the terrain, water or prop-coating paths. Keep authored
    // texture flags; eliminating those unrelated branches also reduces registers.
    surface.flags = (material.flags & (0xFFu | (1u << 21))) | (1u << 11);
#else
    surface.flags               = material.flags;
#endif
    surface.thickness = material.thickness;

    // two sided surfaces render with cull none, so the back of the shell is rasterized
    // when the camera is on the other side. the geometric normal still points outward,
    // which lights that face away from the viewer. flipping normal and tangent keeps the
    // shading frame towards the camera. opaque shells such as the car body use draw flag
    // bit 3, the same two-sided bit the meshlet cull reads. procedural blades flip later.
#ifdef INDIRECT_DRAW
    const bool is_impostor = (vertex.draw_flags & draw_flag_impostor) != 0u;
#else
    const bool is_impostor = false;
#endif
    // Preserve root-to-tip strand direction before any double-sided backface flip so Marschner cuticle tilt stays consistent
    const float3 strand_tangent_world = vertex.tangent;
    if (!is_front_face && !is_impostor && !surface.is_grass_blade() && !surface.is_flower() &&
        (pass_is_transparent() || material.is_alpha_tested() || surface.is_foliage() || surface.is_hair() || material.subsurface_scattering > 0.0f || (vertex.draw_flags & 8u) != 0u))
    {
        vertex.normal  = -vertex.normal;
        vertex.tangent = -vertex.tangent;
#ifdef VISIBILITY_RESOLVE
        dndx_normal    = -dndx_normal;
        dndy_normal    = -dndy_normal;
#endif
    }

    float4 albedo   = material.color;
    float3 normal   = vertex.normal.xyz;
    float roughness = material.roughness;
    float metalness = material.metalness;
    float occlusion = 1.0f;
    float3 emission = 0.0f;

    // velocity computation
    float2 position_ndc          = uv_to_ndc(vertex.position.xy / get_render_resolution_active());
    float2 position_ndc_previous = vertex.position_previous.xy / vertex.position_previous.w;
    float2 position_ndc_jittered = position_ndc;
    position_ndc                -= buffer_frame.taa_jitter_current;
    position_ndc_previous       -= buffer_frame.taa_jitter_previous;
    float2 velocity              = position_ndc - position_ndc_previous;
    
    // world position and distance
    // in multiview the g-buffer is drawn in a single call for both eyes, so buffer_pass.eye_index
    // is static and cannot be used to pick the right eye's inverse vp. drive the per-fragment
    // eye from the interpolated SV_ViewID (vertex.view_id) instead.
    float3 position_world  = get_position_for_view(vertex.position.z, ndc_to_uv(position_ndc_jittered), vertex.view_id);
    float3 camera_to_pixel = position_world - get_camera_position_for_view(vertex.view_id);
    float distance         = fast_sqrt(dot(camera_to_pixel, camera_to_pixel));

#ifdef VISIBILITY_RESOLVE
    float3 face_normal = face_normal_in;
    face_normal *= dot(face_normal, camera_to_pixel) > 0.0f ? -1.0f : 1.0f;
#else
    // taken at top level, the terrain paths below sit behind branches where a derivative is undefined
    float3 dpdx_world = ddx(position_world);
    float3 dpdy_world = ddy(position_world);
    float3 face_normal = cross(dpdx_world, dpdy_world);
    float face_normal_length_sq = dot(face_normal, face_normal);
    face_normal = face_normal_length_sq > 0.0f ? face_normal * rsqrt(face_normal_length_sq) : normalize(vertex.normal);
    face_normal *= dot(face_normal, camera_to_pixel) > 0.0f ? -1.0f : 1.0f;
#ifdef RESOLVE_INTERIORS
    float2 pane_uv;
    float4 pane = raster_pane(vertex.ocean_world_xz, float2(vertex.uv_misc.z, vertex.width_percent), vertex.uv_misc.xy, pane_uv);
#endif
#endif

    const bool meadow_scan = (surface.is_grass_blade() || surface.is_flower()) &&
        surface.has_texture_albedo() && surface.has_texture_normal() && surface.has_texture_height() &&
        get_material_texture_index(pass_get_material_index(), material_texture_index_packed) > 0u;

#ifdef GRASS_SPECIALIZED
    // Dedicated slim pixel path for GPU-scattered grass blades: eliminates road POM, ocean FFT,
    // terrain, rain, decals, clearcoat, and impostor register pressure from grass_gbuffer_p.
    {
        float height_percent = vertex.uv_misc.z;
        float variation      = vertex.uv_misc.w;
        float3 blade_albedo  = compute_grass_color(height_percent, variation);
        float tip_warmth     = smoothstep(0.56f, 1.0f, height_percent) * (0.16f + 0.18f * variation);
        blade_albedo         = lerp(blade_albedo, blade_albedo * float3(1.18f, 1.12f, 0.72f), tip_warmth);
        albedo.rgb           = saturate(albedo.rgb * blade_albedo);
        albedo.a             = 1.0f;

        occlusion            = lerp(0.34f, 1.0f, smoothstep(0.0f, 0.62f, height_percent));
        float dry_blend      = smoothstep(0.48f, 0.92f, variation);
        float tip_gloss      = lerp(0.74f, 0.60f, smoothstep(0.15f, 0.85f, height_percent));
        roughness            = lerp(tip_gloss, 0.88f, dry_blend);

        // Analytic curved V-fold blade normal (direct sin/cos rotation in the normal-tangent plane)
        float centered       = vertex.width_percent - 0.5f;
        float v_fold         = (centered >= 0.0f ? 1.0f : -1.0f) * 0.18f;
        float curve_angle    = clamp((centered * 72.0f + v_fold * 55.0f) * DEG_TO_RAD, -PI * 0.42f, PI * 0.42f);
        float s_curve, c_curve;
        sincos(curve_angle, s_curve, c_curve);
        float3 n_unit        = normalize(vertex.normal);
        float3 t_unit        = normalize(vertex.tangent);
        normal               = normalize(n_unit * c_curve + t_unit * s_curve);
        if (meadow_scan)
            shade_meadow_scan(vertex, material, true, camera_to_pixel, distance, albedo.rgb, normal, roughness, occlusion);
        if (dot(normal, camera_to_pixel) > 0.0f)
        {
            normal = -normal;
        }
        normal               = normalize(lerp(normal, float3(0.0f, 1.0f, 0.0f), grass_normal_lean));
        face_normal          = normalize(lerp(face_normal, float3(0.0f, 1.0f, 0.0f), grass_normal_lean));

        // Light wetness sheen when raining without compiling full rain_apply ubershader
        float wetness        = rain_weather_wetness();
        if (wetness > 0.0f)
        {
            roughness = lerp(roughness, roughness * 0.55f, wetness);
            albedo.rgb *= lerp(1.0f, 0.82f, wetness);
        }

        gbuffer g_buffer;
        uint material_index  = pass_get_material_index();
        g_buffer.albedo      = albedo;
        g_buffer.normal      = uint2(gbuffer_pack_normal(normal, material_index), gbuffer_pack_normal(face_normal, 0u));
        g_buffer.material    = gbuffer_pack_material(roughness, 0.0f, 0.0f, occlusion, material_index, noise_blue(vertex.position.xy));
        float previous_depth = vertex.position_previous.w > 0.0f ?
            min(linearize_depth(vertex.position_previous.z / vertex.position_previous.w), FLT_MAX_16U) : 0.0f;
        g_buffer.velocity    = float4(velocity, 0.0f, -previous_depth);
        g_buffer.emissive    = 0.0f;
        return g_buffer;
    }
#endif

#ifndef VISIBILITY_RESOLVE
    // geometric normal derivatives for curvature-aware POM (taken at top level outside dynamic branches)
    float3 dndx_normal_geom = ddx(vertex.normal);
    float3 dndy_normal_geom = ddy(vertex.normal);
#endif

    // impostor texels carry pre-baked srgb rgb + volumetric cavity ao + micro-normal + depth_z
    float4 impostor_albedo      = 1.0f;
    bool   impostor_is_bark     = false;
    float  impostor_cavity_ao   = 1.0f;
    float  foliage_sun_shadow   = 0.0f;
#ifdef IMPOSTOR_SPECIALIZED
    {
        float3 bitangent        = cross(vertex.normal, vertex.tangent);
        float3 view_dir_world   = -camera_to_pixel / max(distance, 1e-4f);
        float3 view_dir_frame   = float3(dot(view_dir_world, vertex.tangent), dot(view_dir_world, bitangent), dot(view_dir_world, vertex.normal));
        float3 normal_frame;
        float  depth_z;
        float2 resolved_uv_frames;
        impostor_resolve(
            vertex.uv_misc.xy,
            view_dir_frame,
            GET_TEXTURE(material_texture_index_albedo),
            get_alpha_threshold(position_world, material.alpha_cutoff),
            impostor_albedo,
            normal_frame,
            impostor_is_bark,
            impostor_cavity_ao,
            depth_z,
            resolved_uv_frames
        );
        normal = normalize(normal_frame.x * vertex.tangent + normal_frame.y * bitangent + normal_frame.z * vertex.normal);

        foliage_sun_shadow = canopy_sun_shadow(vertex, bitangent, resolved_uv_frames, depth_z, distance);

        float4 albedo_sample = impostor_albedo;
        if (material.is_albedo_srgb())
        {
            albedo_sample.rgb = srgb_to_linear(albedo_sample.rgb);
        }
        albedo *= albedo_sample;
        if (surface.color_variation_from_instance() && !impostor_is_bark)
        {
            albedo.rgb *= vegetation_instance_tint((uint)vertex.uv_misc.w);
        }
        if (surface.is_foliage())
        {
            albedo.rgb = saturate(albedo.rgb);
            occlusion *= lerp(1.0f, impostor_cavity_ao, 0.90f);
            roughness  = impostor_is_bark ? 0.90f : lerp(0.76f, 0.44f, impostor_cavity_ao);
        }
        albedo.a = 1.0f;

        gbuffer g_buffer;
        g_buffer.albedo       = albedo;
        uint material_index   = pass_get_material_index();
        float paint           = surface.is_foliage() ? saturate(foliage_sun_shadow) : 0.0f;
        g_buffer.normal       = uint2(gbuffer_pack_normal(normal, material_index), gbuffer_pack_normal(face_normal, 0u));
        g_buffer.material     = gbuffer_pack_material(roughness, metalness, paint, occlusion, material_index, noise_blue(vertex.position.xy));
        float previous_depth  = vertex.position_previous.w > 0.0f ?
            min(linearize_depth(vertex.position_previous.z / vertex.position_previous.w), FLT_MAX_16U) : 0.0f;
        if (material.is_alpha_tested() || surface.is_foliage())
            previous_depth = -previous_depth;
        g_buffer.velocity     = float4(velocity, 0.0f, previous_depth);
        g_buffer.emissive     = 0.0f;
        return g_buffer;
    }
#endif
    // Both foliage paths must use the same hit UV. Keep coverage at the
    // original location, as in depth and shadow rendering. The image can
    // move within a leaf, but must never sample the neighbouring cutout.
    float original_leaf_alpha = -1.0f;
    const bool thin_leaf = surface.is_foliage() && !is_impostor && !surface.is_grass_blade() && !surface.is_flower();
    if (thin_leaf && distance < 14.0f && surface.has_texture_height() && surface.has_texture_albedo() && material.height > 0.0f)
    {
#ifdef VISIBILITY_RESOLVE
        float2 leaf_dx = vis_duv_dx;
        float2 leaf_dy = vis_duv_dy;
#else
        float2 leaf_dx = ddx(vertex.uv_misc.xy);
        float2 leaf_dy = ddy(vertex.uv_misc.xy);
#endif
        float3 view_ts = mul(-camera_to_pixel / max(distance, 1e-4f), make_world_to_tangent_matrix(vertex.normal, vertex.tangent));
        view_ts.y *= uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, leaf_dx, leaf_dy);
        // A baked twig carries the depth between its leaves. Everything else is a flat leaf with raised veins.
        const float relief = min(material.height * POM_HEIGHT_SCALE, 0.014f);
        const bool twig = relief > 0.002f;
        float fade = (1.0f - (twig ? smoothstep(5.0f, 14.0f, distance) : smoothstep(2.0f, 8.0f, distance))) * smoothstep(0.12f, 0.4f, view_ts.z);
        float2 ray = view_ts.xy / max(view_ts.z, twig ? 0.6f : 0.35f) * ((twig ? relief : min(0.00065f, relief)) * fade);
        uint packed_id = get_material_texture_index(pass_get_material_index(), material_texture_index_packed);
        float2 start_uv = vertex.uv_misc.xy;
        float2 hit = start_uv;
        [branch]
        if (twig)
        {
            // March down from the top so an upper leaf hides the ones behind it.
            const uint steps = 10u;
            float level = 0.5f;
            float gap_above = 1.0f;
            float gap = 0.0f;
            [loop]
            for (uint i = 0u; i <= steps && fade > 0.0f; i++)
            {
                level = 0.5f - (float)i / (float)steps;
                gap = level + 0.5f - parallax_sample_height(packed_id, start_uv + ray * level, leaf_dx, leaf_dy);
                if (gap <= 0.0f)
                {
                    break;
                }
                gap_above = gap;
            }
            const float back = gap <= 0.0f && level < 0.5f ? -gap / max(gap_above - gap, 1e-4f) : 0.0f;
            hit = start_uv + ray * (level + back / (float)steps);
        }
        else
        {
            float h0 = parallax_sample_height(packed_id, start_uv, leaf_dx, leaf_dy) - 0.5f;
            float h1 = parallax_sample_height(packed_id, start_uv + ray * h0, leaf_dx, leaf_dy) - 0.5f;
            hit = start_uv + ray * (0.5f * (h0 + h1));
        }
        original_leaf_alpha = GET_TEXTURE(material_texture_index_albedo).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), start_uv, leaf_dx, leaf_dy).a;
        float hit_alpha = GET_TEXTURE(material_texture_index_albedo).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), hit, leaf_dx, leaf_dy).a;
        // The gaps of a twig sheet are filled with the nearest leaf, so its hits stay valid past an outline.
        vertex.uv_misc.xy = twig ? hit : lerp(start_uv, hit, smoothstep(0.5f, 0.95f, min(original_leaf_alpha, hit_alpha)));
    }
#ifdef ALPHA_SPECIALIZED
    {
        if (surface.has_texture_albedo())
        {
            float4 albedo_sample = sample_texture(vertex, material_texture_index_albedo);
            if (material.is_albedo_srgb())
            {
                albedo_sample.rgb = srgb_to_linear(albedo_sample.rgb);
            }
            albedo *= albedo_sample;
        }
        if (surface.color_variation_from_instance())
        {
            albedo.rgb *= vegetation_instance_tint((uint)vertex.uv_misc.w);
        }
        if (surface.is_foliage())
        {
            albedo.rgb = saturate(albedo.rgb);
        }
        albedo.a = 1.0f;

        if (surface.has_texture_normal())
        {
            float3 normal_sample  = sample_texture(vertex, material_texture_index_normal).xyz;
            float3 tangent_normal = unpack(normal_sample);
            if (material.is_normal_green_up())
            {
#ifdef VISIBILITY_RESOLVE
                tangent_normal.y *= -uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, vis_duv_dx, vis_duv_dy);
#else
                tangent_normal.y *= -uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, ddx(vertex.uv_misc.xy), ddy(vertex.uv_misc.xy));
#endif
            }
            tangent_normal.z          = fast_sqrt(max(0.0f, 1.0f - dot(tangent_normal.xy, tangent_normal.xy)));
            tangent_normal.xy        *= saturate(max(0.01f, material.normal));
            float3x3 tangent_to_world = make_tangent_to_world_matrix(vertex.normal, vertex.tangent);
            normal                    = normalize(mul(tangent_normal, tangent_to_world).xyz);
        }

        if (surface.is_foliage())
        {
            if (dot(normal, -camera_to_pixel) < 0.0f)
            {
                normal = -normal;
            }
        }

        if ((material.has_texture_occlusion() || material.has_texture_roughness() || material.has_texture_metalness()) && get_material_texture_index(pass_get_material_index(), material_texture_index_packed) > 0u)
        {
            float4 packed = sample_texture(vertex, material_texture_index_packed);
            occlusion     = lerp(occlusion, packed.r, (float)material.has_texture_occlusion());
            roughness    *= lerp(1.0f, packed.g, (float)material.has_texture_roughness());
            metalness    *= lerp(1.0f, packed.b, (float)material.has_texture_metalness());
        }

        if (surface.is_foliage())
        {
            float crown_ao     = clamp(vertex.width_percent, 0.18f, 1.0f);
            occlusion         *= crown_ao;
            roughness          = max(roughness, 0.30f);
            foliage_sun_shadow = max(foliage_sun_shadow, (1.0f - crown_ao) * 0.48f);
        }

        if (rain_weather_wetness() > 0.0f)
        {
            float wet  = saturate(rain_weather_wetness()) * 0.65f;
            albedo.rgb *= lerp(1.0f, 0.72f, wet);
            roughness  = lerp(roughness, min(roughness, 0.22f), wet);
        }

        // geometric specular antialiasing (yamada 2018), folds both normal-map and curved-mesh normal variance into roughness
        {
#ifdef VISIBILITY_RESOLVE
            float3 dndu    = dndx_normal;
            float3 dndv    = dndy_normal;
#else
            float3 dndu    = ddx(normal);
            float3 dndv    = ddy(normal);
#endif
            float variance = 0.25f * (dot(dndu, dndu) + dot(dndv, dndv));
            roughness      = fast_sqrt(saturate(roughness * roughness + min(2.0f * variance, 0.18f)));
        }

        if (surface.has_texture_emissive())
        {
            float3 emissive = sample_texture(vertex, material_texture_index_emission).rgb;
            if (material.is_emissive_srgb())
            {
                emissive = srgb_to_linear(emissive);
            }
            emission = emissive * material.emissive_color.rgb;
        }
        else if (material.has_emissive_color())
        {
            emission = material.emissive_color.rgb;
        }
        if (material.emissive_from_albedo())
        {
            emission = material.emissive_strength;
        }

        gbuffer g_buffer;
        g_buffer.albedo      = albedo;
        uint material_index  = pass_get_material_index();
        float paint          = surface.is_foliage() ? saturate(foliage_sun_shadow) : 0.0f;
        // Preserve the triangle normal. The spare high byte of the second word
        // identifies leaf cards for both current and previous GI guides.
        g_buffer.normal      = uint2(gbuffer_pack_normal(normal, material_index), gbuffer_pack_normal(face_normal, surface.is_foliage() ? 1u : 0u));
        g_buffer.material    = gbuffer_pack_material(roughness, metalness, paint, occlusion, material_index, noise_blue(vertex.position.xy));
        float previous_depth = vertex.position_previous.w > 0.0f ?
            min(linearize_depth(vertex.position_previous.z / vertex.position_previous.w), FLT_MAX_16U) : 0.0f;
        if (material.is_alpha_tested() || surface.is_foliage())
        {
            previous_depth = -previous_depth;
        }
        g_buffer.velocity    = float4(velocity, 0.0f, previous_depth);
        g_buffer.emissive    = material.emissive_from_albedo()
            ? emission * albedo.rgb * photometric_to_radiometric(lighting_emissive_nits_from_albedo)
            : emission * photometric_to_radiometric(lighting_emissive_nits_texture);
        return g_buffer;
    }
#endif
    if (is_impostor)
    {
        float3 bitangent        = cross(vertex.normal, vertex.tangent);
        float3 view_dir_world   = -camera_to_pixel / max(distance, 1e-4f);
        float3 view_dir_frame   = float3(dot(view_dir_world, vertex.tangent), dot(view_dir_world, bitangent), dot(view_dir_world, vertex.normal));
        float3 normal_frame;
        float  depth_z;
        float2 resolved_uv_frames;
        impostor_resolve(
            vertex.uv_misc.xy,
            view_dir_frame,
            GET_TEXTURE(material_texture_index_albedo),
            get_alpha_threshold(position_world, material.alpha_cutoff),
            impostor_albedo,
            normal_frame,
            impostor_is_bark,
            impostor_cavity_ao,
            depth_z,
            resolved_uv_frames
        );
        normal = normalize(normal_frame.x * vertex.tangent + normal_frame.y * bitangent + normal_frame.z * vertex.normal);

        foliage_sun_shadow = canopy_sun_shadow(vertex, bitangent, resolved_uv_frames, depth_z, distance);

        surface.flags &= ~((1u << 0) | (1u << 1));
    }

    // world space uv transformation
    // the full uv state is per-renderable, forwarded by the vs through uv_xform_ts/uv_xform_ir
    float  uv_world_space = vertex.uv_xform_ir.w;
    if (uv_world_space > 0.0f)
    {
        float2 uv_tiling   = vertex.uv_xform_ts.xy;
        float2 uv_offset   = vertex.uv_xform_ts.zw;
        float2 uv_invert   = vertex.uv_xform_ir.xy;
        float  uv_rotation = vertex.uv_xform_ir.z;

        float2 uv_world_raw = compute_world_space_uv(position_world, normal);
        float2 uv_world     = uv_world_raw * uv_tiling + uv_offset;
#ifdef VISIBILITY_RESOLVE
        vis_duv_dx = (compute_world_space_uv(position_world + dpdx_world, normal) - uv_world_raw) * uv_tiling;
        vis_duv_dy = (compute_world_space_uv(position_world + dpdy_world, normal) - uv_world_raw) * uv_tiling;
#endif

        // branchless inversion
        float2 invert_mask = step(0.5f, uv_invert);
        uv_world           = lerp(uv_world, 1.0f - frac(uv_world) + floor(uv_world), invert_mask);

        if (uv_rotation != 0.0f)
        {
            uv_world = rotate_uv_90(uv_world, uv_rotation);
#ifdef VISIBILITY_RESOLVE
            vis_duv_dx = rotate_uv_90(vis_duv_dx, uv_rotation);
            vis_duv_dy = rotate_uv_90(vis_duv_dy, uv_rotation);
#endif
        }

        vertex.uv_misc.xy = uv_world;
    }

    // terrain
    // one evaluator produces albedo, normal and orm from the same layer weights, the old path
    // blended three maps three separate times with the weights recomputed for each
    bool terrain_shaded = surface.is_terrain() && has_terrain_layers;
    float terrain_sand  = 0.0f;
    float puddle_relief = 0.0f;
    if (terrain_shaded)
    {
        float3 dpdx = dpdx_world;
        float3 dpdy = dpdy_world;

        // planar world xz, tiling is repeats per meter, the ray tracing passes derive the same uv
        // from the hit position so raster and gi cannot drift apart
        float2 tiling = vertex.uv_xform_ts.xy;
        float2 uv     = position_world.xz * tiling + vertex.uv_xform_ts.zw;
        vertex.uv_misc.xy = uv;

        TerrainSurface terrain;
        float2 duvdx = dpdx.xz * tiling;
        float2 duvdy = dpdy.xz * tiling;
        float analysis_lod = 0.0f;
        TerrainAnalysis analysis = terrain_sample_analysis(material, position_world, analysis_lod);
        // the fine pages along a river know their own sediment, a metre apart instead of a map texel
        const bool river_page   = vertex.uv_misc.z > 1.5f;
        const float river_above = vertex.width_percent - 10.0f;
        if (river_page)
        {
            // the current sorts what it drops, sand in the slack corners and stones where it ran fast
            float sorted        = grass_value_noise(position_world.xz * 0.21f, 0x3a7u) * 0.65f + grass_value_noise(position_world.xz * 0.83f, 0x1c5u) * 0.35f;
            float fringe        = grass_value_noise(position_world.xz * 1.9f, 0x6d1u);
            analysis.river      = saturate(vertex.uv_misc.z - 2.0f + fringe * 0.25f * saturate(4.0f * (vertex.uv_misc.z - 2.0f)));
            analysis.river      = smoothstep(0.15f, 0.75f, analysis.river);
            analysis.river_sand = lerp(0.12f, 0.80f, smoothstep(-0.10f, 0.45f, sorted + (river_above < 0.0f ? -0.12f : 0.08f)));
        }
        float slope_radians      = acos(saturate(dot(vertex.normal, float3(0.0f, 1.0f, 0.0f))));

        // the grass slot's own pocket field, the layers read it so soil shows exactly where the blades stop
        float terrain_footprint  = max(length(dpdx), length(dpdy));
        float grass_solid        = grass_far_solid(distance);
        GrassGround grass_ground = grass_ground_evaluate(position_world, vertex.normal, terrain_footprint, grass_solid);
        TerrainLayerPick pick    = terrain_pick_layers(material, analysis, position_world, vertex.normal, slope_radians, grass_ground.clearing);

        // parallax, the two leading layers are marched as one height field in metres and the offset uv then
        // feeds every pick so the layers stay registered with each other, the layers decide the relief so a
        // world with none switched on pays nothing
        float relief_shadow      = 0.0f;
        float3 position_shaded   = position_world;
        if (distance < terrain_parallax_fade_end)
        {
            TerrainParallax parallax = terrain_parallax_setup(pick, vertex.normal);
            float3 view_dir = -camera_to_pixel / max(distance, 1e-4f);
            float n_dot_v   = saturate(dot(vertex.normal, view_dir));
            float fade      = terrain_parallax_fade(distance, n_dot_v);
            if (parallax.depth * fade > 0.0f)
            {
                uint axis        = parallax.axis;
                float3 lateral   = view_dir - vertex.normal * n_dot_v;
                float3 view_ray  = float3(terrain_parallax_project(lateral, axis), n_dot_v);
                float3 light_ray = 0.0f;
                if (buffer_frame.cluster_light_count > 0u && (light_parameters[0].flags & 1u) != 0u && light_parameters[0].intensity > 0.0f)
                {
                    float3 light_dir = normalize(-light_parameters[0].direction);
                    float n_dot_l    = dot(vertex.normal, light_dir);
                    light_ray = float3(terrain_parallax_project(light_dir - vertex.normal * n_dot_l, axis), n_dot_l);
                }
                float2 plane_uv = axis == 1u ? uv : terrain_parallax_project(position_world, axis) * tiling;
                float travel = terrain_parallax_travel(
                    parallax, plane_uv, terrain_parallax_project(dpdx, axis) * tiling, terrain_parallax_project(dpdy, axis) * tiling,
                    view_ray, light_ray, parallax.depth * fade * tiling, vertex.position.xy, relief_shadow);
                float3 shift = -lateral * (travel * parallax.depth * fade / max(n_dot_v, TERRAIN_POM_MIN_COSINE));
                position_shaded  += shift;
                uv               += shift.xz * tiling;
                relief_shadow    *= fade;
                vertex.uv_misc.xy = uv;
            }
        }

        // tire ruts strip the far grass carpet, the soil itself is drawn after the terrain blend
        float rut_offset = terrain_deformation_offset(position_world.xz);
        float rut_bare   = saturate(abs(rut_offset) / 0.01f);

        // Real blades already cover the close ground. Keep the scanned soil,
        // roughness and litter visible in their gaps. Introduce the distant
        // canopy only as blade density fades, retaining some of the scan.
        float3 grass_view_dir = -camera_to_pixel / max(distance, 1e-4f);
        float  grass_ring     = 0.0f;
        float  grass_cover    = grass_far_cover(vertex.normal, grass_view_dir, distance, grass_ground.density, grass_ring) * (0.90f * sqrt(grass_ring));
        // Past the blades nothing else hides the soil, so any ground they would have
        // grown on closes up. Snow and sand still lie over it.
        [branch]
        if (grass_solid > 0.0f && grass_ground.density > 0.0f)
        {
            float buried = 0.0f;
            [loop]
            for (uint pick_index = 0; pick_index < pick.count; pick_index++)
            {
                MaterialParameters layer = material_parameters[NonUniformResourceIndex(pick.index[pick_index])];
                buried += (layer.terrain_layer_snow() || layer.terrain_layer_sand()) ? pick.weight[pick_index] : 0.0f;
            }
            grass_cover = lerp(grass_cover, smoothstep(0.02f, 0.42f, grass_ground.density) * saturate(1.0f - buried), grass_solid);
        }
        grass_cover *= 1.0f - rut_bare;

        // a closed carpet hides every layer under it, so none of their textures are read
        [branch]
        if (grass_cover > 0.995f && material.terrain_wetness <= 0.0f && material.terrain_debug_view() == terrain_debug_off)
        {
            terrain.albedo    = 0.0f;
            terrain.normal    = vertex.normal;
            terrain.roughness = 1.0f;
            terrain.metalness = 0.0f;
            terrain.occlusion = 1.0f;
            terrain.height    = 0.5f;
            terrain.wetness   = 0.0f;
            terrain.sand      = 0.0f;
        }
        else
        {
            terrain = terrain_evaluate(
                material, pick, analysis, position_shaded, vertex.normal, uv, duvdx, duvdy, dpdx, dpdy, distance
            );

            // the blend below keeps part of the soil normal and all of its occlusion, so they have to reach the
            // values of the closed carpet before it takes over or the switch draws a hard line
            [branch]
            if (material.terrain_wetness <= 0.0f && material.terrain_debug_view() == terrain_debug_off)
            {
                float closing     = smoothstep(0.4f, 0.995f, grass_cover);
                terrain.normal    = normalize(lerp(terrain.normal, vertex.normal, closing));
                terrain.occlusion = lerp(terrain.occlusion, 1.0f, closing);
                terrain.height    = lerp(terrain.height, 0.5f, closing);
                terrain.sand     *= 1.0f - closing;
            }
        }

        // the layer albedo already carries the layer colour, the path tracer does the same
        albedo.rgb      = terrain.albedo;
        normal          = terrain.normal;
        roughness       = terrain.roughness;
        metalness       = terrain.metalness;
        // the relief shades itself, the lighting pass turns low occlusion into a darker terminator on direct
        // light, which is as close to a shadow as a deferred surface gets without a channel of its own
        occlusion       = terrain.occlusion * (1.0f - relief_shadow * TERRAIN_RELIEF_SHADOW);
        terrain_sand    = terrain.sand;

        // damp stones trace the water line, below it a film of algae browns the bed
        if (river_page && analysis.river > 0.0f)
        {
            float lap   = 0.05f * grass_value_noise(position_world.xz * 2.7f, 0x2b3u);
            float damp  = (1.0f - smoothstep(0.02f, 0.26f, river_above + lap)) * saturate(analysis.river * 2.0f);
            float algae = smoothstep(0.05f, 0.7f, -river_above) * (0.65f + 0.35f * grass_value_noise(position_world.xz * 0.6f, 0x57fu));
            albedo.rgb *= lerp(1.0f, 0.52f, damp);
            albedo.rgb  = lerp(albedo.rgb, albedo.rgb * float3(0.74f, 0.80f, 0.55f), saturate(algae));
            roughness   = lerp(roughness, 0.28f, damp * 0.8f);
        }

        // The distant carpet takes over as blades thin. Under the near
        // canopy keep the scanned soil but account for the obscured sky.
        float root_cover      = saturate(grass_ground.density) * (1.0f - rut_bare) * (1.0f - grass_ring);
        occlusion            *= 1.0f - 0.30f * root_cover;
        if (grass_cover > 0.0f)
        {
            float2 p_xz         = position_world.xz;
            float  grass_ndv    = saturate(abs(dot(vertex.normal, grass_view_dir)));

            // Alias-free frequency attenuation based on world-space pixel footprint
            float  fine_atten   = 1.0f - smoothstep(0.14f, 0.55f, terrain_footprint);
            float  clump_atten  = 1.0f - smoothstep(0.65f, 2.40f, terrain_footprint);
            float  shrub_atten  = 1.0f - smoothstep(2.20f, 8.00f, terrain_footprint);

            // Scale 1 (~0.7m): fine grass tuft texture + analytic slope gradient
            float tuft_c = 0.5f, tuft_x = 0.5f, tuft_z = 0.5f;
            [branch]
            if (fine_atten != 0.0f)
            {
                tuft_c = grass_value_noise(p_xz * 1.45f, 0x71bu) * 0.5f + 0.5f;
                tuft_x = grass_value_noise((p_xz + float2(0.28f, 0.0f)) * 1.45f, 0x71bu) * 0.5f + 0.5f;
                tuft_z = grass_value_noise((p_xz + float2(0.0f, 0.28f)) * 1.45f, 0x71bu) * 0.5f + 0.5f;
            }
            float  far_tuft     = lerp(0.5f, tuft_c, fine_atten);

            // Scale 2 (~3.0m): rolling meadow hummocks & tall grass waves (matches growth_field)
            float clump_c = 0.5f, clump_x = 0.5f, clump_z = 0.5f;
            [branch]
            if (clump_atten != 0.0f)
            {
                clump_c = grass_value_noise(p_xz * 0.34f, 0x94du) * 0.5f + 0.5f;
                clump_x = grass_value_noise((p_xz + float2(0.9f, 0.0f)) * 0.34f, 0x94du) * 0.5f + 0.5f;
                clump_z = grass_value_noise((p_xz + float2(0.0f, 0.9f)) * 0.34f, 0x94du) * 0.5f + 0.5f;
            }
            float  far_clump    = lerp(0.5f, clump_c, clump_atten);

            // Scale 3 (~8.5m): distant low evergreen scrub / fern / garrigue cushions visible out to kilometres
            float  scrub_n      = grass_value_noise(p_xz * 0.12f, 0x4e9u) * 0.5f + 0.5f;
            float  scrub_mask   = smoothstep(0.58f, 0.84f, scrub_n) * grass_ring * lerp(0.35f, 1.0f, smoothstep(40.0f, 180.0f, distance));
            float scrub_nx = scrub_n, scrub_nz = scrub_n;
            [branch]
            if (scrub_mask != 0.0f && shrub_atten != 0.0f)
            {
                scrub_nx = grass_value_noise((p_xz + float2(2.2f, 0.0f)) * 0.12f, 0x4e9u) * 0.5f + 0.5f;
                scrub_nz = grass_value_noise((p_xz + float2(0.0f, 2.2f)) * 0.12f, 0x4e9u) * 0.5f + 0.5f;
            }

            // Analytic canopy normal relief (tuft roughness + hummock rolls + rounded scrub cushions)
            float2 grad_xz      = float2(tuft_x - tuft_c, tuft_z - tuft_c) * (1.15f * fine_atten)
                                + float2(clump_x - clump_c, clump_z - clump_c) * (0.95f * clump_atten)
                                + float2(scrub_nx - scrub_n, scrub_nz - scrub_n) * (1.35f * scrub_mask * shrub_atten);
            float3 canopy_n     = normalize(vertex.normal - float3(grad_xz.x, 0.0f, grad_xz.y) * (0.65f * grass_ring + 0.25f));

            // Base meadow colour + sunlit hummock tips + dark evergreen scrub cushions
            float3 far_col      = grass_far_color(position_world, grass_ndv, grass_ring);
            far_col            *= lerp(0.76f, 1.27f, far_tuft * 0.55f + far_clump * 0.45f);
            // low angles catch the lit tips instead of the shade between them, which is what makes a hill look furry
            float  tip_graze    = 1.0f - grass_ndv;
            far_col            *= 1.0f + 0.30f * grass_solid * tip_graze * tip_graze * tip_graze;
            // cushions smaller than a pixel settle into their average instead of shimmering
            scrub_mask          = lerp(0.22f * grass_ring, scrub_mask, shrub_atten);
            float3 scrub_col    = float3(0.048f, 0.094f, 0.022f) * lerp(0.85f, 1.18f, scrub_n);
            // the closed carpet shows them at full strength, so they have to stay a hint there
            scrub_mask         *= lerp(1.0f, 0.62f, grass_solid);
            far_col             = lerp(far_col, scrub_col, scrub_mask * 0.50f);

            // Subtle mid-to-far wildflower drift flecks inside lush meadows so blooms hand off softly past the flower rings
            float  flower_band  = smoothstep(30.0f, 100.0f, distance) * (1.0f - smoothstep(260.0f, 650.0f, distance));
            float  flower_core  = smoothstep(0.52f, 0.85f, grass_ground.density) * flower_band * (1.0f - scrub_mask);
            if (flower_core > 0.01f && fine_atten != 0.0f)
            {
                float fl_drift  = grass_value_noise(p_xz * 0.11f, 0x2b3u) * 0.5f + 0.5f;
                float fl_fleck  = grass_value_noise(p_xz * 0.92f, 0x617u) * 0.5f + 0.5f;
                float fl_spot   = smoothstep(0.68f, 0.90f, fl_fleck) * smoothstep(0.38f, 0.72f, fl_drift) * fine_atten;
                float3 fl_tint  = fl_drift > 0.62f ? float3(0.46f, 0.38f, 0.10f) : (fl_drift > 0.48f ? float3(0.42f, 0.40f, 0.34f) : float3(0.28f, 0.16f, 0.30f));
                far_col         = lerp(far_col, fl_tint, fl_spot * flower_core * 0.24f);
            }

            // Canopy cavity AO: deeper shadow in root thatch, tuft hollows, and beneath scrub cushions
            float  tuft_occ     = lerp(0.50f, 0.96f, saturate(far_tuft * 0.55f + far_clump * 0.45f));
            float  thatch_occ   = lerp(0.48f, tuft_occ, grass_ring);
            float  far_occ      = thatch_occ * lerp(1.0f, 0.62f, scrub_mask);
            float  far_rough    = lerp(0.62f, 0.86f, lerp(far_clump, 0.88f, scrub_mask * 0.6f));

            albedo.rgb = lerp(albedo.rgb, far_col, grass_cover);
            normal     = normalize(lerp(normal, canopy_n, grass_cover * lerp(lerp(0.35f, 0.82f, grass_ring), 0.70f, grass_solid)));
            roughness  = lerp(roughness, far_rough, grass_cover);
            metalness *= 1.0f - grass_cover;
            occlusion *= lerp(1.0f, far_occ, grass_cover);
        }

        // gullies and drainage lines fill first and ridges stay dry, the layer height lets water settle
        // between the stones, soil drains so it holds a little less than sealed asphalt
        puddle_relief = analysis.curvature * 0.06f + (analysis.flow - 0.35f) * 0.06f + (0.5f - terrain.height) * 0.05f - 0.035f;
    }

    bool is_road_material  = (material.flags & ((1u << 22) | (1u << 23))) != 0;
    float pom_relief_shadow = 0.0f;
    if (surface.has_texture_height() && material.height != 0.0f && !is_impostor && !thin_leaf && !surface.is_terrain() && !surface.is_grass_blade() && !surface.is_flower() && !surface.is_water() && !is_road_material)
    {
#ifdef VISIBILITY_RESOLVE
        float2 dx = vis_duv_dx;
        float2 dy = vis_duv_dy;
#else
        float2 dx = ddx(vertex.uv_misc.xy);
        float2 dy = ddy(vertex.uv_misc.xy);
#endif
        float3 view_dir           = -camera_to_pixel / max(distance, 1e-4f);
        float3x3 world_to_tangent = make_world_to_tangent_matrix(vertex.normal, vertex.tangent);
        float3 v_tangent          = normalize(mul(view_dir, world_to_tangent));

        float n_dot_v = saturate(v_tangent.z);
        float fade    = parallax_fade(distance, n_dot_v);
        if (fade > 0.0f)
        {
            float handedness = uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, dx, dy);
            v_tangent.y     *= handedness;

            float3 l_tangent = 0.0f;
            if (buffer_frame.cluster_light_count > 0u && (light_parameters[0].flags & (1u << 0)) != 0u && light_parameters[0].intensity > 0.0f)
            {
                float3 light_dir = normalize(-light_parameters[0].direction);
                l_tangent        = normalize(mul(light_dir, world_to_tangent));
                l_tangent.y     *= handedness;
            }

            float max_disp       = material.height * POM_HEIGHT_SCALE * fade;
            float distance_lod   = saturate(distance / POM_FADE_END);
#ifdef VISIBILITY_RESOLVE
            float curvature_bend = parallax_curvature_bend(vertex.normal, dndx_normal, dndy_normal, dpdx_world, dpdy_world, dx, dy, view_dir, n_dot_v, max_disp);
#else
            float curvature_bend = parallax_curvature_bend(vertex.normal, dndx_normal_geom, dndy_normal_geom, dpdx_world, dpdy_world, dx, dy, view_dir, n_dot_v, max_disp);
#endif

            vertex.uv_misc.xy = parallax_occlusion_uv(
                get_material_texture_index(pass_get_material_index(), material_texture_index_packed),
                vertex.uv_misc.xy,
                dx,
                dy,
                v_tangent,
                l_tangent,
                n_dot_v,
                max_disp,
                curvature_bend,
                distance_lod,
                vertex.position.xy,
                pom_relief_shadow
            );
            pom_relief_shadow *= fade;
        }
    }

    // albedo sampling
    // Corneal clearcoat over a scattering eye substrate.
    const bool is_eye_mat = material_is_eye(material);
    const bool skin_layers = material.has_skin_layers();
    float skin_bead_mask = 1.0f;
    float skin_handedness = 1.0f;
    float3 iris_radial = 0.0f;
    float4 albedo_sample = 1.0f;
    gbuffer_vertex color_vertex = vertex;
    if (is_impostor)
    {
        albedo_sample = impostor_albedo;
        if (material.is_albedo_srgb())
        {
            albedo_sample.rgb = srgb_to_linear(albedo_sample.rgb);
        }
        albedo *= albedo_sample;
    }
    else if (!terrain_shaded && !meadow_scan && surface.has_texture_albedo())
    {
        if (is_eye_mat)
        {
            // The eye atlas spans ~37 mm across the cornea. Its painted
            // limbus at UV radius 0.19 maps onto the 6.2 mm iris aperture.
            float2 offset = vertex.uv_misc.xy - 0.5f;
            float radius = length(offset);
            float2 radial = offset / max(radius, 1e-5f);
            float3 n = normalize(vertex.normal);
            float3 ray = refract(camera_to_pixel / max(distance, 1e-4f), n, 1.0f / 1.336f);
            float3 local_ray = mul(make_tangent_to_world_matrix(n, vertex.tangent), ray);
#ifdef VISIBILITY_RESOLVE
            float2 eye_dx = vis_duv_dx;
            float2 eye_dy = vis_duv_dy;
#else
            float2 eye_dx = ddx(vertex.uv_misc.xy);
            float2 eye_dy = ddy(vertex.uv_misc.xy);
#endif
            float handedness = uv_handedness(n, vertex.tangent, dpdx_world, dpdy_world, eye_dx, eye_dy);
            local_ray.y *= handedness;

            // Rotate from the curved tangent frame into the iris plane.
            // The chamber tapers to zero at the limbus, keeping the rim
            // continuous with the sclera even at an oblique viewing angle.
            float r = saturate(radius / 0.168f);
            float tilt = r * 0.64f;
            float axial = sqrt(1.0f - tilt * tilt);
            float along = dot(local_ray.xy, radial);
            float2 lateral = local_ray.xy + radial * ((axial - 1.0f) * along + tilt * local_ray.z);
            float depth = 0.069f * (1.0f - r * r);
            float2 hit = offset + lateral * depth / max(0.48f, tilt * along - axial * local_ray.z);
            float scale = lerp(1.13f, 1.0f, smoothstep(0.17f, 0.34f, radius));
            color_vertex.uv_misc.xy = 0.5f + hit * scale;
            float iris_radius = length(hit) * scale;
            if (iris_radius > 0.06f && iris_radius < 0.185f)
            {
                iris_radial = mul(float3(hit.x, hit.y * handedness, 0.0f), make_tangent_to_world_matrix(n, vertex.tangent));
            }
        }
        albedo_sample = sample_texture(color_vertex, material_texture_index_albedo);
        if (original_leaf_alpha >= 0.0f)
            albedo_sample.a = original_leaf_alpha;
#ifndef INDIRECT_DRAW
        // non-indirect opaque draws (including skinned hair and gpu-scattered foliage) own their depth write with no prepass
        if (pass_is_opaque() && material.is_alpha_tested())
        {
            float alpha_threshold = material.is_hair()
                ? get_hair_alpha_threshold(vertex.position.xy, material.alpha_cutoff, is_taa_enabled())
                : get_alpha_threshold(position_world, material.alpha_cutoff);
            if (albedo_sample.a <= alpha_threshold)
            {
                discard;
            }
        }
#endif
        if (material.is_albedo_srgb())
        {
            albedo_sample.rgb = srgb_to_linear(albedo_sample.rgb);
        }
        albedo *= albedo_sample;

        if (is_eye_mat)
        {
            float radius = length(color_vertex.uv_misc.xy - 0.5f);
            float fibers = smoothstep(0.060f, 0.079f, radius) * (1.0f - smoothstep(0.155f, 0.185f, radius));
            // Preserve the dark pupil and the authored limbal ring.
            float contrast = clamp(1.0f + (luminance(albedo.rgb) - 0.065f) * 4.0f, 0.80f, 1.35f);
            albedo.rgb *= lerp(1.0f, 1.40f * contrast, fibers);
        }
    }

    // vegetation coloring
    if (surface.is_grass_blade())
    {
        float height_percent = vertex.uv_misc.z;
        float variation      = vertex.uv_misc.w;
        float3 blade_albedo  = compute_grass_color(
            height_percent,
            variation
        );

        // sun-warmed chlorophyll tips: upper 30% of mature blades catches warm olive-gold translucency
        float tip_warmth = smoothstep(0.64f, 1.0f, height_percent) * (0.10f + 0.14f * variation);
        blade_albedo     = lerp(blade_albedo, blade_albedo * float3(1.12f, 1.08f, 0.84f), tip_warmth);
        albedo.rgb      *= blade_albedo;

        // Deep thatch self-occlusion at the soil root anchors meadow clumps and creates natural contrast
        occlusion *= lerp(0.14f, 1.0f, smoothstep(0.0f, 0.72f, height_percent));

        // Natural waxy cuticle roughness: fresh living blades ~0.44-0.62 catch grazing sun/sky glints, dry straw ~0.82-0.88 stays matte
        float dry_blend = smoothstep(0.45f, 0.92f, variation);
        float tip_gloss = lerp(0.60f, 0.44f, smoothstep(0.15f, 0.85f, height_percent));
        roughness       = lerp(tip_gloss, 0.86f, dry_blend);

        // Wind gusts naturally shift blade tilt and reveal glossy upper cuticle sheen without painting bright stripes onto albedo
        float gust  = wind_gust(position_world.xz, (float)buffer_frame.time);
        float sheen = smoothstep(0.48f, 1.0f, gust) * grass_wind_response() * smoothstep(0.20f, 0.90f, height_percent);
        roughness   = lerp(roughness, max(0.36f, roughness * 0.78f), sheen * (1.0f - dry_blend * 0.65f));
    }
    else if (surface.is_flower())
    {
        albedo.rgb = compute_flower_color(vertex.uv_misc.xy, vertex.uv_misc.w);
        // Ground wildflower stems, calyxes, and deep petal cups naturally inside surrounding grass shadow
        float stem_ao = lerp(0.22f, 1.0f, smoothstep(0.0f, 0.92f, saturate(vertex.uv_misc.y)));
        float cup_ao  = vertex.uv_misc.y >= 1.0f && vertex.uv_misc.y < 2.0f
            ? lerp(0.62f, 1.0f, smoothstep(0.0f, 0.48f, saturate(vertex.uv_misc.y - 1.0f)))
            : 1.0f;
        occlusion    *= stem_ao * cup_ao;
        roughness     = vertex.uv_misc.y >= 1.0f ? 0.72f : 0.62f;
    }
    else if (surface.color_variation_from_instance() && !impostor_is_bark)
    {
        albedo.rgb *= vegetation_instance_tint((uint)vertex.uv_misc.w);
    }

    // Asset calibration can lift an underexposed leaf atlas, but diffuse
    // reflectance must never exceed the incident energy at its brightest texels.
    if (surface.is_foliage())
        albedo.rgb = saturate(albedo.rgb);

    // alpha: opaque pass forces alpha to 1 for non-transparent pixels
    albedo.a = lerp(albedo.a, 1.0f, step(albedo_sample.a, 1.0f) * pass_is_opaque());

    // emission
    if (surface.has_texture_emissive())
    {
        float3 emissive = sample_texture(vertex, material_texture_index_emission).rgb;
        if (material.is_emissive_srgb())
        {
            emissive = srgb_to_linear(emissive);
        }
        emission = emissive * material.emissive_color.rgb;
    }
    else if (material.has_emissive_color())
    {
        emission = material.emissive_color.rgb;
    }
    // emissive_from_albedo strength is authored 0-1, composition maps 1.0 to the calibrated nits
    if (material.emissive_from_albedo())
        emission = material.emissive_strength;
    
    // normal mapping
    float distance_fade = 1.0f;
    bool woven_detail = material.sheen > 0.15f && material.subsurface_scattering <= 0.0f &&
        !terrain_shaded && !meadow_scan && !is_road_material && !surface.is_foliage() && !surface.is_hair() &&
        surface.has_texture_normal() && get_material_texture_index(pass_get_material_index(), material_texture_index_normal + 1) != 0u;
    if (!terrain_shaded && !meadow_scan && surface.has_texture_normal())
    {
        // Sample iris color and relief at the same refracted point.
        float3 normal_sample  = sample_texture(color_vertex, material_texture_index_normal).xyz;
        // BC5 only stores XY. Normalizing with an absent blue channel before
        // reconstructing Z attenuates the strongest creases.
        float3 tangent_normal = unpack(normal_sample);

        if (material.is_normal_green_up())
        {
#ifdef VISIBILITY_RESOLVE
            tangent_normal.y *= -uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, vis_duv_dx, vis_duv_dy);
#else
            tangent_normal.y *= -uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, ddx(vertex.uv_misc.xy), ddy(vertex.uv_misc.xy));
#endif
        }
    
        // Optional DirectX micro normals. Keep three-channel facial masks
        // in a color slot because BC5 normal compression discards blue.
        bool face_layers = get_material_texture_index(pass_get_material_index(), material_texture_index_normal + 2) != 0u;
        bool face_regions = face_layers && get_material_texture_index(pass_get_material_index(), material_texture_index_albedo + 3) != 0u;
        if (skin_layers && get_material_texture_index(pass_get_material_index(), material_texture_index_normal + 1) != 0u &&
            (face_regions || get_material_texture_index(pass_get_material_index(), material_texture_index_normal + 3) != 0u))
        {
#ifdef VISIBILITY_RESOLVE
            float2 pore_dx = vis_duv_dx;
            float2 pore_dy = vis_duv_dy;
#else
            float2 pore_dx = ddx(vertex.uv_misc.xy);
            float2 pore_dy = ddy(vertex.uv_misc.xy);
#endif
            float2 skin_uv = vertex.uv_misc.xy;
            // A groom can supply an optional base pigment layer beneath its
            // roots. Keep the original surface detail and animated skin normals.
            if (get_material_texture_index(pass_get_material_index(), material_texture_index_albedo + 1) != 0u)
            {
                float4 pigment = sample_texture(vertex, material_texture_index_albedo + 1);
                if (material.is_albedo_srgb())
                    pigment.rgb = srgb_to_linear(pigment.rgb);
                albedo.rgb = lerp(albedo.rgb, pigment.rgb * material.color.rgb, pigment.a);
            }
            float4 region = sample_texture(vertex, face_regions ? material_texture_index_albedo + 3 : material_texture_index_normal + 3);
            float tiles = face_layers ? 28.0f : 32.0f;
            float2 detail = GET_TEXTURE(material_texture_index_normal + 1).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap),
                skin_uv * tiles, pore_dx * tiles, pore_dy * tiles).xy * 2.0f - 1.0f;
            float2 slope;
            if (face_layers)
            {
                // The scan includes diffuse shadow around the orbital rim
                // and lips. Compensate only within their soft source masks.
                if (face_regions)
                {
                    // The nose channel shares mask texels with RGB. Alpha
                    // excludes these texels from the eye and lip corrections.
                    albedo.rgb *= lerp(1.0f.xxx, float3(1.42f, 1.56f, 1.34f), region.b * region.a);
                    albedo.rgb *= lerp(1.0f.xxx, float3(1.0f, 1.18f, 1.08f), region.g * region.a);
                    skin_bead_mask = 1.0f - saturate(max(region.b, region.g) * region.a);
                }
                float2 pores = GET_TEXTURE(material_texture_index_normal + 2).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap),
                    skin_uv * 22.0f, pore_dx * 22.0f, pore_dy * 22.0f).xy * 2.0f - 1.0f;
                slope = (detail * 0.24f + pores * (0.22f + 0.20f * smoothstep(0.80f, 1.0f, region.r))) * region.r;
            }
            else
            {
                // Body layout: palm in R, nail plate in G. The nail has no
                // pores and reflects a narrower highlight than the surrounding skin.
                float nail = smoothstep(0.18f, 0.82f, region.g);
                slope = detail * lerp(0.55f, 0.36f, region.r) * (1.0f - nail);
                // The paired cavity scan uses the same tile and gradients as
                // the micro normal. Center on its mean so distant mips fade out.
                float cavity = 0.0f;
                if (get_material_texture_index(pass_get_material_index(), material_texture_index_albedo + 2) != 0u)
                {
                    float2 relief = GET_TEXTURE(material_texture_index_albedo + 2).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap),
                        skin_uv * tiles, pore_dx * tiles, pore_dy * tiles).rg;
                    cavity = ((relief.r - 0.19f) - 0.5f * (relief.g - 0.14f)) * (1.0f - nail);
                }
                // Optional upper-half body atlas. R covers the nail folds,
                // G the skin creases and B the distal nail edge.
                float3 marks = 0.0f;
                if (skin_uv.y < 0.5f && get_material_texture_index(pass_get_material_index(), material_texture_index_albedo + 3) != 0u)
                {
                    float2 scale = float2(1.0f, 2.0f);
                    marks = GET_TEXTURE(material_texture_index_albedo + 3).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap),
                        skin_uv * scale, pore_dx * scale, pore_dy * scale).rgb;
                }
                tangent_normal.xy *= lerp(1.15f, 0.60f, nail);
                roughness = lerp(roughness * 0.78f + 0.09f * cavity + 0.08f * marks.g, 0.36f, nail);
                float3 plate = albedo.rgb * float3(1.22f, 1.42f, 1.57f);
                plate = lerp(plate, plate * float3(1.43f, 1.64f, 1.66f), marks.b);
                albedo.rgb *= 1.0f - 0.15f * cavity - 0.26f * marks.g;
                albedo.rgb = lerp(albedo.rgb, plate, nail) * (1.0f - 0.59f * marks.r);
            }
            skin_handedness = uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, pore_dx, pore_dy);
            slope.y *= skin_handedness;
            tangent_normal.xy += slope;
        }
        if (woven_detail)
        {
            // The second tangent-space map is a repeating DirectX weave.
            // Keep the original folds and sample at the yarn footprint.
#ifdef VISIBILITY_RESOLVE
            float2 fabric_dx = vis_duv_dx;
            float2 fabric_dy = vis_duv_dy;
#else
            float2 fabric_dx = ddx(vertex.uv_misc.xy);
            float2 fabric_dy = ddy(vertex.uv_misc.xy);
#endif
            float2 weave = GET_TEXTURE(material_texture_index_normal + 1).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap),
                vertex.uv_misc.xy * 64.0f, fabric_dx * 64.0f, fabric_dy * 64.0f).xy * 2.0f - 1.0f;
            weave.y *= uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, fabric_dx, fabric_dy);
            tangent_normal.xy += 0.18f * weave;
        }
        // Scanned stone uses a finer mineral grain in the second spare colour
        // and normal slots. Follow the parallax hit, including on overhangs.
        if (distance < 8.0f && material.subsurface_scattering <= 0.0f && !is_road_material && !is_impostor &&
            surface.has_texture_height() && get_material_texture_index(pass_get_material_index(), material_texture_index_normal + 2) != 0u &&
            get_material_texture_index(pass_get_material_index(), material_texture_index_albedo + 2) != 0u)
        {
#ifdef VISIBILITY_RESOLVE
            float2 grain_dx = vis_duv_dx * 7.0f;
            float2 grain_dy = vis_duv_dy * 7.0f;
#else
            float2 grain_dx = ddx(vertex.uv_misc.xy) * 7.0f;
            float2 grain_dy = ddy(vertex.uv_misc.xy) * 7.0f;
#endif
            float2 grain_uv = vertex.uv_misc.xy * 7.0f;
            float fade = 1.0f - smoothstep(3.0f, 8.0f, distance);
            // Remove the second scan's local tint and large features so each
            // rock keeps its own weathering, lichen and mineral colours.
            float3 grain = GET_TEXTURE(material_texture_index_albedo + 2).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap),
                grain_uv, grain_dx, grain_dy).rgb;
            float3 mean_grain = GET_TEXTURE(material_texture_index_albedo + 2).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap),
                grain_uv, grain_dx * 12.0f, grain_dy * 12.0f).rgb;
            albedo.rgb *= 1.0f + fade * clamp(1.45f * (luminance(grain) - luminance(mean_grain)), -0.34f, 0.34f);
            float2 slope = GET_TEXTURE(material_texture_index_normal + 2).SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap),
                grain_uv, grain_dx, grain_dy).xy * 2.0f - 1.0f;
            slope.y *= uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, grain_dx, grain_dy);
            tangent_normal.xy += slope * (0.46f * fade * saturate(1.0f - dot(tangent_normal.xy, tangent_normal.xy)));
        }
        // reconstruct z for bc5 two-channel normal maps
        tangent_normal.z = fast_sqrt(max(0.0f, 1.0f - dot(tangent_normal.xy, tangent_normal.xy)));

        float normal_intensity     = saturate(max(0.01f, material.normal)) * distance_fade;
        float3x3 tangent_to_world  = make_tangent_to_world_matrix(vertex.normal, vertex.tangent);
        // The recessed fibers redirect light under a smooth cornea. The
        // sclera retains its fine surface relief outside the limbal ring.
        if (is_eye_mat)
        {
            float radius = length(color_vertex.uv_misc.xy - 0.5f);
            if (dot(iris_radial, iris_radial) > 1e-6f)
            {
                float3 relief = mul(float3(tangent_normal.xy, 0.0f), tangent_to_world);
                iris_radial = normalize(iris_radial) - relief * (1.5f * normal_intensity);
            }
            normal_intensity *= lerp(0.015f, 0.35f, smoothstep(0.18f, 0.206f, radius));
        }
        tangent_normal.xy         *= normal_intensity;
        if (is_eye_mat)
            tangent_normal.z = sqrt(saturate(1.0f - dot(tangent_normal.xy, tangent_normal.xy)));
        normal                     = normalize(mul(tangent_normal, tangent_to_world).xyz);
    }

    // foliage curved normals (subtle central V-fold midrib so left & right blade halves catch crisp directional sun glints)
    if (surface.is_grass_blade())
    {
        float centered    = vertex.width_percent - 0.5f;
        float v_fold      = (centered >= 0.0f ? 1.0f : -1.0f) * 0.18f;
        float curve_angle = clamp((centered * 72.0f + v_fold * 55.0f) * DEG_TO_RAD, -PI * 0.42f, PI * 0.42f);
        
        float3 rotation_axis        = normalize(cross(vertex.normal, vertex.tangent));
        float3x3 curvature_rotation = rotation_matrix(rotation_axis, curve_angle);
        normal                      = normalize(mul(curvature_rotation, normal));
        vertex.tangent              = normalize(mul(curvature_rotation, vertex.tangent));
        if (meadow_scan)
            shade_meadow_scan(vertex, material, true, camera_to_pixel, distance, albedo.rgb, normal, roughness, occlusion);

        // flip for back-faces (grass has no back-face geometry)
        float face_sign  = is_front_face * 2.0f - 1.0f;
        normal          *= face_sign;
        vertex.tangent  *= face_sign;

        // a blade stands on end, so its face meets a high sun at a far steeper angle than the ground does and a
        // meadow lit from above comes out several times darker than the soil it grows on. real blades arch over
        // and a canopy returns light the way the ground under it does, leaning the shading normal up carries
        // that, the blade keeps enough of its own facing for the roll across its width and for a low sun to
        // still light it through its back
        normal = normalize(lerp(normal, float3(0.0f, 1.0f, 0.0f), grass_normal_lean));
    }
    else if (surface.is_flower())
    {
        if (meadow_scan)
            shade_meadow_scan(vertex, material, false, camera_to_pixel, distance, albedo.rgb, normal, roughness, occlusion);
        // Preserve sculpted stem/petal/disc normals; only flip back-faces for double-sided petals & stem leaves
        float face_sign  = is_front_face * 2.0f - 1.0f;
        normal          *= face_sign;
        vertex.tangent  *= face_sign;
    }
    else if (surface.is_foliage() && !is_impostor)
    {
        // Double-sided foliage cards can face away from the viewer even with crown-blended normals;
        // align the shading normal to the viewer hemisphere so direct lighting, backlit SSS, and IBL stay coherent.
        if (dot(normal, -camera_to_pixel) < 0.0f)
        {
            normal = -normal;
        }
    }
    
    // packed material texture (occlusion, roughness, metalness)
    float height_map = 0.6f;
    if (
        !meadow_scan &&
        !terrain_shaded &&
        !is_impostor &&
        (
            material.has_texture_occlusion() ||
            material.has_texture_roughness() ||
            material.has_texture_metalness()
        ) &&
        get_material_texture_index(pass_get_material_index(), material_texture_index_packed) > 0u
    )
    {
        float4 packed = sample_texture(vertex, material_texture_index_packed);
        occlusion     = lerp(occlusion, packed.r, (float)material.has_texture_occlusion());
        // Layered faces already contain the broad socket and lip shadows in
        // their base colour. Retain only light cavity contrast alongside the
        // dynamic occlusion and subsurface lighting.
        if (material.subsurface_scattering > 0.0f && !surface.is_foliage() && !surface.is_hair() &&
            get_material_texture_index(pass_get_material_index(), material_texture_index_normal + 2) != 0u &&
            get_material_texture_index(pass_get_material_index(), material_texture_index_albedo + 3) != 0u)
        {
            occlusion = lerp(1.0f, occlusion, 0.12f);
        }
        roughness    *= lerp(1.0f, packed.g, (float)material.has_texture_roughness());
        metalness    *= lerp(1.0f, packed.b, (float)material.has_texture_metalness());
        height_map    = surface.has_texture_height() ? packed.a : height_map;
    }

    if (pom_relief_shadow > 0.0f)
    {
        occlusion *= 1.0f - pom_relief_shadow * POM_RELIEF_SHADOW;
    }

    // Procedural fine-gauge combed cotton jersey knit micro-weave for fabric materials (sheen > 0.15)
    // Adds subtle stitch normal relief, yarn-valley AO, and matte fiber roughness variation up close with zero aliasing at distance
    if (!woven_detail && !terrain_shaded && !is_impostor && !surface.is_hair() && !surface.is_foliage() && !surface.is_grass_blade() && !surface.is_flower() && !is_road_material && material.sheen > 0.15f)
    {
        float2 knit_uv = vertex.uv_misc.xy * float2(640.0f, 840.0f);
#ifdef VISIBILITY_RESOLVE
        float knit_fw = max(length(vis_duv_dx * float2(640.0f, 840.0f)), length(vis_duv_dy * float2(640.0f, 840.0f)));
#else
        float knit_fw = max(length(ddx(knit_uv)), length(ddy(knit_uv)));
#endif
        float knit_fade = (1.0f - smoothstep(0.16f, 0.68f, knit_fw)) * saturate((material.sheen - 0.12f) * 3.5f);
        if (knit_fade > 0.005f)
        {
            float2 st       = knit_uv * PI2;
            float  wale_x   = st.x;
            float  course_y = st.y + 0.50f * abs(sin(st.x * 0.5f));
            float  h_u      = cos(wale_x) * (0.60f + 0.40f * sin(course_y));
            float  h_v      = sin(course_y) * (0.55f + 0.45f * cos(wale_x));
            float  yarn_h   = 0.5f + 0.25f * sin(wale_x) * cos(course_y) + 0.20f * cos(course_y);

            float3x3 fabric_tbn = make_tangent_to_world_matrix(normal, vertex.tangent);
            float    relief     = 0.11f * knit_fade;
            normal              = normalize(normal + fabric_tbn[0] * (h_u * relief) + fabric_tbn[1] * (h_v * relief));
            occlusion          *= lerp(1.0f, lerp(0.94f, 1.01f, yarn_h), knit_fade);
            roughness           = saturate(roughness + lerp(0.04f, -0.015f, yarn_h) * knit_fade);
        }
    }

    // aaa road surface: contact-refinement parallax occlusion mapping, 4k scanned micro-aggregate,
    // world-space thermal/fatigue cracks, tar-snake sealants, repair patches, divots & chipped paint
    if ((material.flags & (1u << 27)) != 0 && !is_impostor)
        road_weather_zinc(position_world, vertex.normal, max(length(dpdx_world), length(dpdy_world)), albedo.rgb, roughness, metalness);

    if (is_road_material && !terrain_shaded && !is_impostor)
    {
        float3 road_geom_n     = normalize(vertex.normal);
        float3 road_view_dir   = -camera_to_pixel / max(distance, 1e-4f);
        float3 road_light_dir  = normalize(-light_parameters[0].direction);
        float  road_n_dot_v    = saturate(dot(road_geom_n, road_view_dir));
        float  road_n_dot_l    = dot(road_geom_n, road_light_dir);
        float3 road_view_ray   = float3((road_view_dir - road_geom_n * road_n_dot_v).xz, road_n_dot_v);
        float3 road_light_ray  = float3((road_light_dir - road_geom_n * road_n_dot_l).xz, road_n_dot_l);
        float  road_pom_fade   = saturate((ROAD_POM_FADE_END - distance) / (ROAD_POM_FADE_END - ROAD_POM_FADE_START)) * saturate((road_n_dot_v - 0.04f) / 0.14f);
        float  road_footprint  = max(length(dpdx_world), length(dpdy_world));
        uint   road_mat_index  = pass_get_material_index();
        uint   road_det_packed = get_material_texture_index(road_mat_index, material_texture_index_packed + 1);
        float  road_hit_height = height_map;
        float  road_rel_shadow = 0.0f;
        float2 road_xz         = road_parallax_march(
            road_det_packed,
            position_world.xz,
            dpdx_world.xz,
            dpdy_world.xz,
            road_view_ray,
            road_light_ray,
            ROAD_POM_RELIEF_METRES * road_pom_fade,
            road_footprint,
            vertex.position.xy,
            road_hit_height,
            road_rel_shadow
        );
        road_apply_aaa_detail(
            road_mat_index,
            (material.flags & (1u << 23)) != 0,
            road_xz,
            dpdx_world.xz,
            dpdy_world.xz,
            road_geom_n,
            vertex.uv_misc.xy,
            vertex.tangent.xz,
            distance,
            road_footprint,
            road_hit_height,
            road_rel_shadow * road_pom_fade,
            albedo.rgb,
            normal,
            roughness,
            occlusion,
            height_map
        );
    }

    // apply baked volumetric crown cavity ao & realistic leaf/bark roughness to impostors and 3d tree canopies
    if (is_impostor && surface.is_foliage())
    {
        occlusion *= lerp(1.0f, impostor_cavity_ao, 0.90f);
        if (impostor_is_bark)
        {
            roughness = 0.90f;
        }
        else
        {
            roughness = lerp(0.76f, 0.44f, impostor_cavity_ao);
        }
    }
    else if (!is_impostor && surface.is_foliage() && !surface.is_grass_blade() && !surface.is_flower())
    {
        float crown_ao     = clamp(vertex.width_percent, 0.18f, 1.0f);
        occlusion         *= crown_ao;
        roughness          = max(roughness, 0.30f);
        foliage_sun_shadow = max(foliage_sun_shadow, (1.0f - crown_ao) * 0.48f);
    }

    // V measures metres downstream, wrapped at 32 m. Integer cycles per
    // interval keep the phases continuous across segment boundaries.
    if (surface.is_river())
    {
        float u      = abs(vertex.uv_misc.x);
        float3 flow  = normalize(vertex.tangent);
        float3 side  = normalize(cross(vertex.normal, flow));
        float2 along = normalize(flow.xz);
        float fall   = saturate(-flow.y);
        // the middle runs faster than the banks, and a steep bed faster than a flat one
        float speed  = (0.35f + 3.2f * sqrt(fall)) * lerp(1.0f, 0.45f, saturate(u * u));
        float fade   = 1.0f - smoothstep(60.0f, 260.0f, distance);
        float4 water = river_flow(position_world.xz, along, speed, 0.5f + 0.5f * saturate(fall * 14.0f));
        float height = lerp(0.35f, 1.0f, saturate(fall * 14.0f));
        normal       = normalize(vertex.normal - fade * height * (flow * water.x + side * water.y));
        roughness    = lerp(0.16f, 0.07f, fade);
        // Water has no diffuse lobe. Carry advected froth in its unused red
        // channel for the reflection and transmission composite.
        float rapids = smoothstep(0.03f, 0.16f, fall);
        float bank   = smoothstep(0.82f, 1.02f, u) * 0.30f;
        float broken = smoothstep(lerp(0.80f, 0.52f, rapids), lerp(1.05f, 0.86f, rapids), water.z * 0.7f + water.w * 0.3f + bank);
        albedo.r     = lerp(0.5f, 1.0f, fade) * broken * saturate(0.03f + 0.85f * rapids + bank * smoothstep(0.004f, 0.05f, fall));
    }
    else if (surface.is_pool())
    {
        float bubbles, curvature;
        float pixel_size = max(length(dpdx_world), length(dpdy_world));
        float2 slope = pool_slope(vertex.ocean_world_xz, pixel_size, bubbles, curvature);
        // The mesh pivot drives the steady jet, while the solver follows the feet in world space.
        float4 basin = buffer_frame.pool_wake;
        if (basin.w > 0.0f && abs(position_world.y - basin.y) < 0.02f &&
            all(abs(position_world.xz - vertex.ocean_world_xz - basin.xz) < 0.02f))
        {
            float2 uv = 0.5f + vertex.ocean_world_xz * basin.w;
            float4 wake = tex_pool_wake.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0.0f);
            float fade = 1.0f - smoothstep(0.03f, 0.12f, pixel_size);
            slope += wake.xy * fade;
            curvature += wake.z * fade;
            bubbles = max(bubbles, wake.w * fade);
        }
        normal = normalize(normal - float3(slope.x, 0.0f, slope.y) * material.normal);
        albedo.r = bubbles * saturate(material.normal);
        // Small-angle change in ray density at the floor, centred on
        // unity and stored at half scale beside the bubble coverage.
        albedo.g = clamp(0.5f + 0.125f * curvature * material.normal * material.thickness, 0.28f, 0.90f);
        roughness += 0.32f * albedo.r;
    }
    // fft ocean shading, normal from the displaced surface so lighting follows the swell
    else if (surface.is_water() && buffer_frame.ocean_enabled > 0.5f)
    {
#ifndef VISIBILITY_RESOLVE
        [loop] for (uint h = 0; h < buffer_frame.ocean_hull_count; ++h)
        {
            float3 local = mul(float4(position_world, 1.0f), buffer_frame.ocean_hull[h]).xyz;
            if (local.y > -0.65f && local.y < 4.0f && ocean_hull_clearance(local) < 0.0f)
                discard;
        }
#endif
        float foam            = 0.0f;
        float resolved        = 1.0f;
        float wake_turbulence = 0.0f;
        sample_ocean_surface(vertex.ocean_world_xz, position_world, distance, normal, foam, resolved, wake_turbulence, albedo.rgb);

        // slopes the faded cascades no longer draw become microfacet width so far water reads as a glitter sheet, not a mirror
        // cox munk mean square slope for the wind, ggx alpha ~ sqrt(mss) and alpha = roughness^2
        float mss           = 0.003f + 0.00512f * length(buffer_frame.wind.xz);
        // Variance adds in slope space. Interpolating the perceptual roughness left
        // partly resolved wind waves mirror-smooth over most of the middle distance.
        float base_variance = roughness * roughness * roughness * roughness;
        roughness = sqrt(sqrt(base_variance + mss * (1.0f - resolved)));

        // turbulent boat slipstreams and splash churn carry sub-pixel micro-ripples that gently diffuse specular glint
        roughness = max(roughness, saturate(wake_turbulence) * 0.16f);

        // foam reads as whitewater in the transparency pass, keep its roughness moderate here so its reflection stays bright enough to light the foam, a full rough surface collapses the reflection to black
        roughness  = lerp(roughness, 0.5f, foam);
    }
    // enclosed water such as pools has no fft ocean, crossing wavelets keep the surface alive
    else if (surface.is_water() && normal.y > 0.7f)
    {
        const float4 wavelets[5] =
        {
            float4( 0.82f,  0.57f, 3.1f, 1.9f),
            float4(-0.47f,  0.88f, 4.7f, 2.3f),
            float4( 0.13f, -0.99f, 6.9f, 2.9f),
            float4(-0.91f, -0.41f, 9.8f, 3.6f),
            float4( 0.64f, -0.77f, 14.3f, 4.4f)
        };
        float time  = fmod((float)buffer_frame.time, 3600.0f);
        float2 slope = 0.0f;
        [unroll]
        for (uint i = 0; i < 5; i++)
        {
            float2 direction = wavelets[i].xy;
            float k          = wavelets[i].z;
            float amplitude  = 0.018f / k;
            slope           += direction * k * amplitude * cos(dot(direction, position_world.xz) * k + time * wavelets[i].w);
        }
        // far wavelets alias into sparkle, let them settle into a flat mirror
        slope  *= saturate(1.0f - distance / 80.0f);
        normal  = normalize(normal + float3(-slope.x, 0.0f, -slope.y));
    }

    // metallic paint, the platelet covering this pixel is picked here and shaded by the lighting passes,
    // uv space keeps both the platelets and the orange peel on the body while the car moves, world
    // positions this far from the origin are too coarse for sub millimetre detail
    uint flake_code   = 0;
    bool is_car_paint = (material.flags & (1u << 25)) != 0 || material_has_flakes(material);
    if (is_car_paint && pass_is_opaque())
    {
        float  flake_scale = max(material.flake_scale, 1.0f);
        float2 flake_uv    = vertex.uv_misc.xy * flake_scale;
#ifdef VISIBILITY_RESOLVE
        float  footprint   = max(length(vis_duv_dx * flake_scale), length(vis_duv_dy * flake_scale));
#else
        float  footprint   = max(length(ddx(flake_uv)), length(ddy(flake_uv)));
#endif

        // every level doubles the cell so a pixel covers about one, a dithered pick between neighbouring
        // levels lets taa blend them, past the last level only the aggregate lobe is left
        float level_f = max(log2(max(footprint, 1e-6f)) + 0.5f, 0.0f);
        float dither  = noise_blue(vertex.position.xy, true);
        uint  level   = (uint)floor(level_f) + (frac(level_f) > dither ? 1u : 0u);
        if (material_has_flakes(material) && level < paint_flake_levels)
        {
            int2 cell = int2(floor(flake_uv * exp2(-(float)level)));

            // resolved platelets sit on jittered sites so their outlines are irregular, not a grid
            if (level == 0u)
            {
                int2   base = int2(floor(flake_uv));
                float2 f    = flake_uv - float2(base);
                float  best = 1e9f;
                [unroll]
                for (int y = -1; y <= 1; y++)
                {
                    [unroll]
                    for (int x = -1; x <= 1; x++)
                    {
                        int2   site   = base + int2(x, y);
                        uint   h      = paint_hash(site, 7u);
                        float2 offset = float2(x, y) + float2(h & 0xffffu, h >> 16u) / 65535.0f - f;
                        float  d      = dot(offset, offset);
                        if (d < best)
                        {
                            best = d;
                            cell = site;
                        }
                    }
                }
            }

            flake_code = 1u + level * paint_flake_ids_per_level + paint_hash(cell, level) % paint_flake_ids_per_level;
        }

        // orange peel, the sprayed coat levels into a faint waviness a few platelets wide that only
        // shows in sharp reflections, it fades before it can alias
        float2 peel_uv   = flake_uv / 7.0f;
        float  peel_fade = 1.0f - smoothstep(0.15f, 0.6f, footprint / 7.0f);
        if (peel_fade > 0.0f)
        {
            float2 slope = paint_peel_slope(peel_uv) + paint_peel_slope(peel_uv * 2.3f + 17.0f) * 0.45f;
            slope       *= 0.0035f * saturate(material.clearcoat) * peel_fade;
            float3x3 tangent_to_world = make_tangent_to_world_matrix(normalize(vertex.normal), vertex.tangent);
            normal = normalize(normal - tangent_to_world[0] * slope.x - tangent_to_world[1] * slope.y);
        }
    }
    
    // terrain blending, the ground creeps up over whatever sinks into it so a prop reads as bedded in
    // rather than parked on top, grass and flowers are excluded because their whole height sits inside
    // the band and they would turn into ground
    bool terrain_blendable =
        (vertex.draw_flags & (1u << 6)) == 0 &&
        !terrain_shaded           &&
        pass_is_opaque()          &&
        !surface.is_grass_blade() &&
        !surface.is_flower()      &&
        !surface.is_foliage()     &&
        !surface.is_hair()        &&
        !surface.is_water();

    if (terrain_blendable)
    {
        TerrainBlend coating = terrain_coating_evaluate(position_world, normalize(vertex.normal), normal,
            dpdx_world, dpdy_world, distance, material.terrain_coating, material.terrain_coating_scale);
        if (coating.weight > 0.0f)
        {
            albedo.rgb = lerp(albedo.rgb, coating.albedo, coating.weight);
            roughness = lerp(roughness, coating.roughness, coating.weight);
            metalness = lerp(metalness, coating.metalness, coating.weight);
            occlusion = lerp(occlusion, coating.occlusion, coating.weight);
            normal = terrain_blend_normal_arc(normal, coating.normal, coating.weight_normal);
            emission = lerp(emission, 0.0f, coating.weight);
        }
        float band = buffer_frame.terrain_blend_height * material.terrain_blend;
        float surface_cover = -1.0f;
        if ((material.flags & (1u << 29)) != 0)
        {
            float bank = abs(vertex.uv_misc.x) * 2.25f;
            float wear = road_noise_soft(position_world.xz * 0.71f) - 0.5f;
            float grit = road_noise(position_world.xz * 8.0f) - 0.5f;
            float edge = bank + 0.76f * wear + 0.26f * grit;
            surface_cover = smoothstep(0.61f, 1.44f, edge) * smoothstep(0.25f, 0.7f, bank);
            albedo.rgb *= 1.0f + (0.40f * wear + 0.32f * grit) * saturate(bank * 3.0f);
        }
        TerrainBlend blend = terrain_blend_evaluate(
            position_world, normal, dpdx_world, dpdy_world, distance, band, material.terrain_blend_sharpness, surface_cover
        );

        // the normal rides its own wider weight, that bend is what turns the contact into a rounded
        // fillet instead of two surfaces meeting at a corner
        if (blend.weight_normal > 0.0f)
        {
            normal = terrain_blend_normal_arc(normal, blend.normal, blend.weight_normal);
        }

        if (blend.weight > 0.0f)
        {
            albedo.rgb = lerp(albedo.rgb, blend.albedo, blend.weight);
            roughness  = lerp(roughness, blend.roughness, blend.weight);
            metalness  = lerp(metalness, blend.metalness, blend.weight);
            occlusion  = lerp(occlusion, blend.occlusion, blend.weight);
            emission   = lerp(emission, 0.0f, blend.weight);
        }
    }

    // tires peel the cover off and leave compacted, moister soil, the heaped edge is loose and fresh
    // after the blend because a terrain without layers is coloured there, the ruts go on top of either path
    if (surface.is_terrain())
    {
        float rut_offset = 0.0f;
        float2 rut_xz    = terrain_deformation_parallax(position_world, camera_to_pixel / max(distance, 1e-4f), rut_offset);
        if (rut_offset != 0.0f)
        {
            float scale     = terrain_deformation_visual_scale;
            float2 gradient = terrain_deformation_gradient(rut_xz) * scale;
            float wall      = saturate(length(gradient) * 0.7f);
            float depth     = -rut_offset * scale;
            float pressed   = saturate(depth / 0.02f);
            float churned   = saturate(rut_offset * scale / 0.015f);
            float floor_    = pressed * (1.0f - wall);

            // the tread is printed into the floor, staggered lugs that run along the track
            float2 across = terrain_deformation_across(rut_xz);
            float2 along  = float2(-across.y, across.x);
            float e       = 0.006f;
            float tread   = terrain_deformation_tread(rut_xz, along, across) * floor_;
            float tread_u = terrain_deformation_tread(rut_xz + along * e, along, across) - terrain_deformation_tread(rut_xz - along * e, along, across);
            float tread_v = terrain_deformation_tread(rut_xz + across * e, along, across) - terrain_deformation_tread(rut_xz - across * e, along, across);
            gradient     -= (along * tread_u + across * tread_v) / (2.0f * e) * 0.012f * floor_;
            normal        = normalize(normal + float3(-gradient.x, 0.0f, -gradient.y) * 1.5f);

            // the floor is packed and moist, the walls are cut soil, the berm is loose crumbs that dried out
            float clods   = hash(floor(rut_xz * 22.0f)) * 0.6f + hash(floor(rut_xz * 57.0f)) * 0.4f;
            float3 soil   = float3(0.115f, 0.085f, 0.058f) * lerp(0.85f, 1.15f, clods);
            float3 cut    = float3(0.085f, 0.062f, 0.043f) * lerp(0.8f, 1.2f, clods);
            float3 crumbs = lerp(float3(0.170f, 0.135f, 0.098f), albedo.rgb, 0.25f) * lerp(0.75f, 1.25f, clods);

            // sand is the same grains turned over, the floor is compacted and holds the damp from below, the spoil dries pale
            soil   = lerp(soil, albedo.rgb * lerp(0.68f, 0.8f, clods), terrain_sand);
            cut    = lerp(cut, albedo.rgb * lerp(0.6f, 0.72f, clods), terrain_sand);
            crumbs = lerp(crumbs, albedo.rgb * lerp(0.95f, 1.08f, clods), terrain_sand);
            albedo.rgb    = lerp(albedo.rgb, lerp(soil * (1.0f - tread * 0.25f), cut, wall), saturate(pressed + wall));
            albedo.rgb    = lerp(albedo.rgb, crumbs, churned * 0.85f);
            roughness     = lerp(roughness, lerp(0.55f, 0.85f, tread), floor_ * 0.8f);
            roughness     = lerp(roughness, 1.0f, churned);
            occlusion    *= lerp(1.0f, 0.7f, saturate(depth / 0.2f)) * lerp(1.0f, 0.85f, wall) * (1.0f - tread * 0.15f);
        }
    }

#ifdef RESOLVE_INTERIORS
    [branch]
    if (material.texture_indices[interior_atlas] != 0u && distance < 95.0f && abs(vertex.normal.y) < 0.01f)
    {
        float3 pane_normal = dot(vertex.normal, camera_to_pixel) > 0.0f ? -vertex.normal : vertex.normal;
#ifdef VISIBILITY_RESOLVE
        float4 pane = vis_pane;
        float2 pane_uv = vis_pane_uv;
        float pane_scale = vis_pane_scale;
#else
        float pane_scale = length(_draw.transform[1].xyz);
        if (_draw.instance_offset != 0u)
            pane_scale *= abs(geometry_instances[_draw.instance_offset + (uint)round(vertex.uv_misc.w)].scale_y);
        if (dot(packed.normal, pane_normal) < 0.0f)
            pane.x = -pane.x;
#endif
        float3 radiance = 0.0f;
        interior_shade(material.texture_indices[interior_atlas], material.texture_indices[interior_mask],
            pane_uv, pane, pane_scale, position_world, pane_normal, camera_to_pixel / max(distance, 1e-4f),
            max(length(dpdx_world), length(dpdy_world)), distance, albedo.rgb, radiance);
        emission += radiance / photometric_to_radiometric(lighting_emissive_nits_texture);
    }
#endif

    float decal_coverage = apply_decals(vertex.decal_range, position_world, normalize(vertex.normal), camera_to_pixel / max(distance, 1e-4f), dpdx_world, dpdy_world,
        albedo.rgb, normal, roughness, metalness, occlusion, emission);

#ifndef MATERIAL_DRY
    // The body carries the exterior rain atlas. A part can independently
    // carry wheel impacts, including draws outside the body (rolling gear).
    bool rain_vehicle = (vertex.draw_flags & (1u << 7)) != 0u;
    uint part_id = (vertex.draw_flags >> 16u) & 16383u;
    [branch]
    if ((rain_vehicle || part_id != 0u) && car_dirt_active())
    {
        float dirt = 0.0f;
        float3 dir = -camera_to_pixel / max(distance, 1e-4f);
        float width = max(length(dpdx_world), length(dpdy_world));
#if !defined(GRASS_SPECIALIZED)
        [branch]
        if (part_id != 0u)
        {
#if defined(INDIRECT_DRAW)
            float4x4 transform = _draw.transform;
#else
            float4x4 transform = draw_data[buffer_pass.draw_index].transform;
#endif
            dirt = car_part_dirt(vertex.draw_flags, transform, position_world, normalize(vertex.normal), dir, width,
                albedo.rgb, normal, roughness, metalness, occlusion, emission);
        }
#endif
        if (rain_vehicle)
        {
            float film = car_dirt_apply(position_world, normalize(vertex.normal), dir, width,
                albedo.rgb, normal, roughness, metalness, occlusion, emission);
            dirt = lerp(dirt, 1.0f, film);
        }
        decal_coverage = lerp(decal_coverage, 1.0f, dirt);
    }
#endif

    albedo.a = lerp(albedo.a, 1.0f, decal_coverage);

#ifndef MATERIAL_DRY
    // standing water, ground surfaces only so interiors and props stay dry
    bool is_road            = (material.flags & (1u << 22)) != 0;
    bool is_paint           = (material.flags & (1u << 23)) != 0;
    bool is_ground          = terrain_shaded || is_road || is_paint;
    // A two-sided pane seen from the cabin still carries water on the outside.
    float rain_face_sign    = pass_is_transparent() && !is_front_face ? -1.0f : 1.0f;
    float3 geometric_normal = normalize(vertex.normal) * rain_face_sign;
    float footprint         = max(length(dpdx_world), length(dpdy_world));
    float ground_porosity   = ground_water_porosity(terrain_shaded, is_paint);
    float rain_exposed      = 0.0f;
    float puddle_water      = 0.0f;
    if (pass_is_opaque())
    {
        // asphalt crevices carry low ambient occlusion, that is where the water sits
        // wheel paths are worn into shallow ruts, so the first water on a road collects in them
        float relief = terrain_shaded ? puddle_relief : (1.0f - occlusion) * 0.08f + (is_road ? (1.0f - height_map) * 0.05f : 0.0f);
        puddle_water = ground_water_apply(terrain_shaded, is_road, is_paint, position_world, geometric_normal, relief, footprint,
            rain_exposed, albedo.rgb, normal, roughness, metalness, occlusion);
    }
    else
    {
        rain_exposed = rain_weather_wetness() > 0.0f ? rain_exposure(position_world, geometric_normal) : 0.0f;
    }

    // rain, the soak, beads and rivulets on everything the sky reaches
    if ((rain_exposed > 0.0f || puddle_water > 0.0f || (rain_vehicle && (buffer_frame.rain_vehicle.x > 0.0f || rain_car_active()))) && !surface.is_water())
    {
#if defined(INDIRECT_DRAW)
        float4x4 object_transform = _draw.transform;
#elif !defined(GRASS_SPECIALIZED)
        float4x4 object_transform = draw_data[buffer_pass.draw_index].transform;
#else
        float4x4 object_transform = float4x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1);
#endif
        RainSurface rain_surface;
        rain_surface.vehicle          = rain_vehicle;
        rain_surface.position         = position_world;
        rain_surface.geometric_normal = geometric_normal;
        rain_surface.offset           = position_world - (rain_vehicle && rain_car_active() ? buffer_frame.rain_car_origin.xyz : object_transform[3].xyz);
        rain_surface.object_rotation  = float3x3(normalize(object_transform[0].xyz), normalize(object_transform[1].xyz), normalize(object_transform[2].xyz));
        // no authored porosity, rough dielectrics drink water and metals and coatings shed it
        rain_surface.porosity         = is_ground ? (terrain_shaded ? 0.88f : ground_porosity) : saturate((roughness - 0.3f) * 1.8f) * (1.0f - metalness);
        rain_surface.water            = puddle_water;
        rain_surface.footprint        = footprint;
        rain_surface.exposure         = rain_exposed;
        rain_surface.macro_height     = (is_road || is_paint) ? height_map : -1.0f;
#if defined(GRASS_SPECIALIZED)
        rain_surface.detail           = false;
#else
        rain_surface.detail           = !is_ground;
#endif
        float wet = rain_exposed * rain_weather_wetness();
        bool absorbed = false;
        if (!rain_vehicle && !is_ground)
            absorbed = material_apply_moisture(material, wet, albedo.rgb, roughness);
        if (!absorbed)
        {
            float3 exterior = normal * rain_face_sign;
            rain_apply(rain_surface, albedo.rgb, exterior, roughness, metalness, pass_is_transparent());
            normal = exterior * rain_face_sign;
        }
        else if (skin_layers)
        {
            float3x3 frame = make_tangent_to_world_matrix(geometric_normal, vertex.tangent);
            bool face = get_material_texture_index(pass_get_material_index(), material_texture_index_normal + 2) != 0u;
            rain_skin_beads(vertex.uv_misc.xy, frame, skin_handedness, face, wet * skin_bead_mask,
                footprint, albedo.rgb, normal, roughness);
        }
    }
#endif
    // geometric specular antialiasing, yamada 2018, the screen space normal variance is folded
    // into the ggx width so sub pixel detail (normal maps AND tightly curved smooth metals) rolls off into roughness instead of shimmering
    {
        const float SPECULAR_AA_SIGMA2 = 0.25f;
        const float SPECULAR_AA_KAPPA  = 0.18f;

#ifdef VISIBILITY_RESOLVE
        float3 dndu = dndx_normal;
        float3 dndv = dndy_normal;
#else
        float3 dndu = ddx(normal);
        float3 dndv = ddy(normal);
#endif

        // Ribbon normals span a cylinder across less than a pixel. The hair BRDF
        // already integrates that cross-section. Only changes along the fiber
        // should broaden its longitudinal highlight.
        if (surface.is_hair() && material.anisotropic > 0.5f)
        {
#ifdef VISIBILITY_RESOLVE
            // Analytic normal derivatives here do not describe fiber curvature.
            dndu = dndv = 0.0f;
#else
            dndu = ddx(strand_tangent_world);
            dndv = ddy(strand_tangent_world);
#endif
        }
        float variance  = SPECULAR_AA_SIGMA2 * (dot(dndu, dndu) + dot(dndv, dndv));
        float kernel    = min(2.0f * variance, SPECULAR_AA_KAPPA);
        // FFT water already transfers unresolved slope variance to roughness.
        // Counting the resolved slopes again blurs the middle distance.
        if (!surface.is_water() || surface.is_pool() || buffer_frame.ocean_enabled <= 0.5f)
            roughness = fast_sqrt(saturate(roughness * roughness + kernel));
    }

    if (surface.is_hair())
    {
        // Prevent mirror-like plastic specular on fine hair fibers while keeping silky strand sheen.
        roughness = max(roughness, 0.30f);

        // Strand-based hair grooms flag anisotropic > 0.5 to pack true 3D root-to-tip strand tangents and root-to-tip AO
        if (material.anisotropic > 0.5f)
        {
            const float strand_v = saturate(vertex.uv_misc.y);
            // The strand atlas carries the local optical depth before tinting.
            // Attenuate the sheen of buried fibers too, otherwise broad light
            // sources wash out the separation between neighboring locks.
            float exposure = smoothstep(0.06f, 0.70f, albedo_sample.r);
            occlusion *= lerp(0.58f, 1.0f, exposure) * lerp(0.66f, 1.0f, smoothstep(0.0f, 0.45f, strand_v));
            roughness = max(0.30f, roughness * lerp(1.10f, 0.78f, exposure));
        }
    }

    // output
    gbuffer g_buffer;
    g_buffer.albedo   = albedo;
    uint  material_index = pass_get_material_index();
    bool leaf_card = surface.is_foliage() && !is_impostor && !surface.is_grass_blade() && !surface.is_flower();
    bool smooth_skin = material.subsurface_scattering > 0.0f && !surface.is_foliage() && !surface.is_hair() && material.clearcoat <= 0.05f;
    if (smooth_skin)
    {
        // A perturbed normal crossing the silhouette can point behind the
        // camera. Preserve its tangent component instead of flipping the lobe.
        float3 view_dir = -camera_to_pixel / max(distance, 1e-5f);
        normal = normalize(normal + view_dir * max(0.0f, 0.025f - dot(normal, view_dir)));
    }
    uint guide_flags = leaf_card ? 1u : (smooth_skin ? gbuffer_smooth_skin : 0u);
    guide_flags |= surface.is_terrain() ? gbuffer_terrain : 0u;
    g_buffer.normal      = uint2(gbuffer_pack_normal(normal, material_index), gbuffer_pack_normal(face_normal, guide_flags));
    float paint = surface.is_foliage() ? saturate(foliage_sun_shadow) : (material_has_flakes(material) ? gbuffer_pack_paint(flake_code, decal_coverage) : decal_coverage);
    if (surface.is_hair() || is_eye_mat)
    {
        // Use the same unit normal as the decoder. Quantization can change
        // the tangent basis at its equator, particularly on fine ribbons.
        float3 direction = is_eye_mat ? iris_radial : (material.anisotropic > 0.5f ? strand_tangent_world : 0.0f);
        paint = gbuffer_pack_tangent(gbuffer_unpack_normal(g_buffer.normal.x), direction);
    }
    g_buffer.material    = gbuffer_pack_material(roughness, metalness, paint, occlusion, material_index, noise_blue(vertex.position.xy));
    // previous surface depth lets temporal reconstruction validate object motion along the view axis.
    float previous_depth = vertex.position_previous.w > 0.0f ?
        min(linearize_depth(vertex.position_previous.z / vertex.position_previous.w), FLT_MAX_16U) : 0.0f;

    // A smooth, featureless mirror/clearcoat surface spinning purely in its own tangent plane around a
    // stationary origin (e.g. a showroom turntable disc) leaves its silhouette and reflection plane invariant;
    // writing tangential spin velocity makes DLSS/TAAU and motion blur drag and jitter stationary reflections.
    // Keep the actual motion of grouped parts, including glossy spokes and buttons.
    bool grouped_motion  = (vertex.motion_blur_id & 0x80000000u) != 0;
    float refl_coat      = get_rt_reflection_coat(material.clearcoat * (1.0f - decal_coverage), metalness);
    float refl_roughness = lerp(roughness, material.clearcoat_roughness, refl_coat);
    if (!grouped_motion && vertex.view_id == 0u && !material.has_texture_normal() && refl_roughness < 0.20f && (!material.has_texture_albedo() || luminance(albedo.rgb) < 0.08f) && previous_depth > 0.0f && previous_depth < FLT_MAX_16U && abs(dot(normal, face_normal)) > 0.995f)
    {
        float4 prev_clip_static = mul(float4(position_world, 1.0f), get_view_projection_previous_unjittered());
        if (prev_clip_static.w > 1e-4f)
        {
            float2 prev_ndc_static = prev_clip_static.xy / prev_clip_static.w;
            float2 vel_static      = position_ndc - prev_ndc_static;
            float2 vel_diff        = velocity - vel_static;
            if (dot(vel_diff, vel_diff) > 1e-10f)
            {
                float  proj_x        = max(abs(buffer_frame.projection_previous[0][0]), 1e-4f);
                float  proj_y        = max(abs(buffer_frame.projection_previous[1][1]), 1e-4f);
                float3 prev_pos_view = float3(position_ndc_previous.x * previous_depth / proj_x, position_ndc_previous.y * previous_depth / proj_y, previous_depth);
                float3 prev_pos_ws   = buffer_frame.camera_position_previous + mul((float3x3)buffer_frame.view_previous, prev_pos_view);
                float3 world_delta   = position_world - prev_pos_ws;
                float  world_move    = length(world_delta);
                float  normal_move   = abs(dot(world_delta, face_normal));
                bool   origin_still  = true;
#ifdef VISIBILITY_RESOLVE
                float3 origin_delta  = _draw.transform[3].xyz - _draw.transform_previous[3].xyz;
                origin_still         = _draw.instance_offset == 0u && dot(origin_delta, origin_delta) < 1e-6f;
#else
                float static_len     = length(vel_static);
                float surf_len       = length(velocity);
                origin_still         = !(static_len > 0.003f && surf_len < static_len * 0.75f);
#endif
                if (origin_still && world_move > 1e-4f && normal_move < max(world_move * 0.05f, 0.001f))
                {
                    velocity       = vel_static;
                    previous_depth = min(linearize_depth(prev_clip_static.z / prev_clip_static.w), FLT_MAX_16U);
                }
            }
        }
    }

    // the depth sign identifies cutout coverage without another mask texture.
    if (material.is_alpha_tested() || surface.is_foliage() || surface.is_hair())
        previous_depth = -previous_depth;
    uint motion_id = vertex.motion_blur_id & 0x7fffffffu;
    bool radial_mask = material.is_motion_blur_radial() || grouped_motion;
    float motion_mask = motion_id != 0 ? pack_material_index(motion_id) : 0.0f;
    g_buffer.velocity = float4(velocity, radial_mask ? motion_mask : -motion_mask, previous_depth);
    g_buffer.emissive = material.emissive_from_albedo()
        ? emission * albedo.rgb * photometric_to_radiometric(lighting_emissive_nits_from_albedo)
        : emission * photometric_to_radiometric(lighting_emissive_nits_texture);
    return g_buffer;
}
