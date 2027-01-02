/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_REFLECTIONS
#define SPARTAN_COMMON_REFLECTIONS

//= INCLUDES ===========
#include "common.hlsl"
#include "fog_volume.hlsl"
//======================

// what screen space and ray traced reflections share, the ray a pixel sends out and how the light that
// comes back is fogged and bounded, so both look the same

// misses cross this much air before reaching the sky
static const float k_fog_miss_distance      = 256.0f;
// paper whites one ray may add to its pixel, and the ggx alpha range over which that bound sets in
static const float k_ray_limit_whites       = 1.1f;
static const float k_ray_limit_alpha_start  = 0.001f;
static const float k_ray_limit_alpha_end    = 0.025f;
// how nrd normalizes hit distances, the same numbers as fill_preset_reflections in nrd_integration.h
static const float3 k_reblur_hit_dist_params = float3(3.0f, 0.1f, 20.0f);

// Hash-based Owen-scrambled 2D Sobol (Burley 2020 JCGT / Laine-Karras permutation):
// per-pixel independent seed eliminates diagonal wave scrolling ("river" drift) while
// hitting 4/4 (2x2), 16/16 (4x4), and 64/64 (8x8) strata across consecutive frames for NRD REBLUR
uint reflections_laine_karras(uint x, uint seed)
{
    x += seed;
    x ^= x * 0x6c50b47cu;
    x ^= x * 0xb82f1e52u;
    x ^= x * 0xc7afe638u;
    x ^= x * 0x8d22f6e6u;
    return x;
}

uint reflections_owen_scramble(uint x, uint seed)
{
    return reversebits(reflections_laine_karras(reversebits(x), seed));
}

float2 reflections_sobol_2d(uint2 pixel, uint sample_index)
{
    uint seed0 = pcg_hash(pixel.x ^ pcg_hash(pixel.y ^ 0x9e3779b9u));
    uint seed1 = pcg_hash(seed0 ^ 0x85ebca6bu);
    uint seed2 = pcg_hash(seed1 ^ 0xc2b2ae35u);

    uint y_bits = sample_index;
    y_bits ^= (y_bits & 0xAAAAAAAAu) >> 1u;
    y_bits ^= (y_bits & 0xCCCCCCCCu) >> 2u;
    y_bits ^= (y_bits & 0xF0F0F0F0u) >> 4u;
    y_bits ^= (y_bits & 0xFF00FF00u) >> 8u;
    y_bits ^=  y_bits                >> 16u;

    uint x = reflections_owen_scramble(reversebits(sample_index), seed1);
    uint y = reflections_owen_scramble(reversebits(y_bits),       seed2);
    return float2(x >> 8u, y >> 8u) * (1.0f / 16777216.0f);
}

struct ReflectionRay
{
    float3 position;  // surface the ray leaves
    float3 normal;
    float3 view;      // towards the camera
    float3 direction;
    float  roughness; // of the lobe the ray belongs to
    float  coat;
    float  alpha;
};

// one ray of the reflection lobe, the pixel and the frame pick it, so screen space and ray tracing follow the same one
ReflectionRay reflections_ray(uint2 pixel, float2 uv, float depth, bool checkerboard)
{
    float3 pos_ws    = get_position(depth, render_uv_to_screen_uv(uv));
    float3 normal_ws = get_normal(uv);
    float3 V         = normalize(get_camera_position() - pos_ws);

    float coat, alpha;
    float roughness = get_rt_reflection_roughness(uv, coat, alpha);

    // Owen-scrambled 2D Sobol per pixel eliminates directional wave scrolling while converging rapidly in NRD REBLUR;
    // under checkerboard each pixel is only traced every second frame, so shift frame by 1 to keep full Sobol stratification;
    uint sample_index = checkerboard ? (buffer_frame.frame >> 1u) : buffer_frame.frame;
    float2 xi         = reflections_sobol_2d(pixel, sample_index);
    // Truncating the upper half of the distribution on rough surfaces loses
    // broad area-light reflections. Reject only the high-variance tail.
    xi.x *= 0.95f;

    // sample a microfacet normal and reflect about it to turn the mirror ray into a glossy lobe
    float3 tangent   = normalize(cross(abs(normal_ws.y) < 0.999f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f), normal_ws));
    float3 bitangent = cross(normal_ws, tangent);
    float3 v_local   = float3(dot(V, tangent), dot(V, bitangent), dot(V, normal_ws));
    v_local.z        = max(v_local.z, 1e-4f);
    float3 h_local   = ggx_vndf_sample(v_local, xi, alpha);
    float3 H         = h_local.x * tangent + h_local.y * bitangent + h_local.z * normal_ws;
    float3 R         = reflect(-V, H);

    // a grazing sample can push the ray below the surface, fall back to the mirror direction, a perfect mirror has no other
    if (alpha <= 0.0f || dot(R, normal_ws) <= 0.0f)
    {
        R = reflect(-V, normal_ws);
    }

    // the sea mostly reflects sky, and misses already sample it prefiltered by roughness, a jittered lobe only adds sparkle noise
    // the sea surface is not in the tlas either, a wave slope reflecting below the horizon would pass through it and return the seabed
    // on real water that ray meets the next wave and mirrors the sky above it, so fold it back over the horizon
    if (material_is_open_water(material_parameters[get_material_index(uv)]) && buffer_frame.ocean_enabled > 0.5f)
    {
        R   = reflect(-V, normal_ws);
        R.y = max(abs(R.y), 0.01f);
    }

    ReflectionRay ray;
    ray.position  = pos_ws;
    ray.normal    = normal_ws;
    ray.view      = V;
    ray.direction = normalize(R);
    ray.roughness = roughness;
    ray.coat      = coat;
    ray.alpha     = alpha;
    return ray;
}

float3 reflections_compress_luminance(float3 color, float knee, float shoulder)
{
    float luma = luminance(color);
    if (luma <= knee)
    {
        return color;
    }

    float excess          = luma - knee;
    float compressed_luma = knee + excess / (1.0f + excess / max(shoulder, 1e-3f));
    return color * (compressed_luma / max(luma, FLT_MIN));
}

// the most radiance one ray may return, reflections_apply weighs it with the split sum of the lobe the
// tracer carried and the display path with the exposure, so the bound is set where it is seen, in paper
// whites on screen, a lobe narrower than a small light resolves it with every ray and is left alone
float reflections_ray_limit(float2 uv, float3 position, float roughness, float coat, float alpha)
{
    float sparse = smoothstep(k_ray_limit_alpha_start, k_ray_limit_alpha_end, alpha);
    if (sparse <= 0.0f)
        return FLT_MAX_16U;

    float3 view     = normalize(get_camera_position() - position);
    float  n_dot_v  = saturate(dot(get_normal(uv), view));
    float3 albedo   = tex_albedo.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).rgb;
    float  metallic = gbuffer_unpack_material(tex_material[gbuffer_texel(uv)]).g;
    float3 f0       = lerp(lerp(0.04f, albedo, metallic), 0.04f, coat);
    float2 brdf     = ray_env_brdf(roughness, n_dot_v);
    float  weight   = max(luminance(f0 * brdf.x + brdf.y), 0.01f);
    // paper-white budget per ray scales down as the lobe widens so mirrors (<0.06) keep crisp bright glints
    // while rough/semi-glossy lobes (car interiors next to glowing switches, brushed metal tubes) cannot fire
    // blinding single-ray fireflies that NRD smears into boiling clouds under high indoor auto-exposure
    float  whites   = lerp(k_ray_limit_whites, 0.25f, smoothstep(0.06f, 0.35f, roughness));
    float  limit    = whites / (weight * LUMINOUS_EFFICACY_MAX * get_effective_exposure());
    return min(limit / max(sparse, 0.15f), FLT_MAX_16U);
}

// the reflected ray crosses the same mist the camera looks through, the froxel volume holds the
// medium and its in-scattered light at every world point it covers, so the segment is marched through
// it, points outside the frustum take the nearest froxel and the phase stays the camera's
float3 reflections_fog(float3 radiance, float3 origin, float3 direction, float distance)
{
    float3 transmittance = 1.0f;
    float3 scattering    = 0.0f;
    float  previous      = 0.0f;
    uint   steps         = distance < 24.0f ? 2u : 4u;
    float  inv_steps     = rcp(float(steps));
    [loop]
    for (uint i = 0; i < steps; i++)
    {
        // quadratic spacing, most short reflections end inside the first slices
        float fraction = float(i + 1u) * inv_steps;
        float t        = distance * fraction * fraction;
        float dt       = t - previous;
        float3 p       = origin + direction * (previous + dt * 0.5f);
        previous       = t;

        float3 p_view = world_to_view(p);
        p_view.z      = max(p_view.z, buffer_frame.camera_near);
        float3 coord  = float3(saturate(view_to_uv(p_view)), fog_distance_to_slice(length(p - get_camera_position())));
        float2 medium = tex_fog_extinction.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord, 0.0f).rg;
        float  air    = max(medium.r, 0.0f) * (1.0f - saturate(medium.g));
        float3 source = tex_fog_air_source.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord, 0.0f).rgb * (1.0f - saturate(medium.g));

        scattering    += transmittance * max(source, 0.0f) * fog_segment_weight(air, dt);
        transmittance *= exp(-air * dt);
    }
    return radiance * transmittance + scattering;
}

// the skysphere holds no local mist, the camera sees its sky through the whole froxel column, so a
// miss whose direction is on screen takes that column's transport, a few metres of origin offset are
// negligible against it, directions off screen fall back to the short march
float3 reflections_fog_sky(float3 radiance, float3 origin, float3 direction)
{
    float3 dir_view = world_to_view(direction, false);
    if (dir_view.z > 0.05f)
    {
        float2 uv       = view_to_uv(dir_view, false);
        float2 edge     = min(uv, 1.0f - uv);
        float on_screen = smoothstep(0.0f, 0.05f, min(edge.x, edge.y));
        if (on_screen > 0.0f)
        {
            FogTransport column = sample_fog_volume(uv, fog_far);
            float3 sky = radiance * column.transmittance + column.scattering;
            if (on_screen >= 1.0f)
                return sky;

            return lerp(reflections_fog(radiance, origin, direction, k_fog_miss_distance), sky, on_screen);
        }
    }
    return reflections_fog(radiance, origin, direction, k_fog_miss_distance);
}

// fogs and bounds the light a hit returns, distance goes in alpha and its sign marks an emitter
float4 reflections_resolve(float3 shaded, float3 emission, float2 uv, float3 position, float3 direction, float distance, float roughness, float coat, float alpha)
{
    // Bound known mesh lights in scene units. A sparse but legitimate emitter
    // would otherwise be clipped here and again against a dark neighborhood.
    float ray_limit     = reflections_ray_limit(uv, position, roughness, coat, alpha);
    float rough_clamp   = smoothstep(0.04f, 0.35f, roughness);
    // Give NRD a neighborhood's worth of headroom, while limiting the single
    // high-throughput samples that cause bright flashes on brushed metal.
    float emission_knee = min(lerp(32.0f, 12.0f, rough_clamp), max(1.0f, 16.0f * ray_limit));
    emission            = reflections_compress_luminance(emission, emission_knee, emission_knee * 0.5f);
    float3 final_color  = reflections_fog(shaded + emission, position, direction, distance);

    float final_knee = lerp(128.0f, 6.0f, rough_clamp);
    float emitted    = luminance(emission);
    final_color = reflections_compress_luminance(final_color, final_knee + emitted, final_knee * 0.5f);
    final_color = reflections_compress_luminance(final_color, ray_limit * 0.5f + emitted, ray_limit * 0.5f);

    // Pack the emitter flag into the distance sign until nrd_pack_reflections.
    // validate_output clamps negatives, so validate before setting the sign.
    float4 result = validate_output(float4(final_color, distance));
    if (emitted > 1e-4f)
        result.a = -result.a;
    return result;
}

// a ray that left the scene, prefiltered by the roughness of the lobe
float4 reflections_resolve_sky(Texture2D sky, float mip_count, float visibility, float2 uv, float3 position, float3 direction, float roughness, float coat, float alpha)
{
    float  sky_mip   = roughness * roughness * (mip_count - 1.0f);
    float3 sky_color = sky.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(direction), sky_mip).rgb * visibility;
    sky_color        = reflections_fog_sky(sky_color, position, direction);
    float  ray_limit = reflections_ray_limit(uv, position, roughness, coat, alpha);
    return validate_output(float4(reflections_compress_luminance(sky_color, ray_limit * 0.5f, ray_limit * 0.5f), 1000.0f));
}

#endif
