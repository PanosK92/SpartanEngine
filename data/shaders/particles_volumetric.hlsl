/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_PARTICLE_FLUID
#define RESOURCES_PARTICLE_VOLUME
#include "common.hlsl"
#include "common_particle_lighting.hlsl"
#include "fog.hlsl"
#include "shadow_mapping.hlsl"
#include "light_cluster.hlsl"
#include "common_particle_volume.hlsl"
#include "common_rain.hlsl"
#include "common_car_cabin.hlsl"

static const uint particle_render_billboard   = 0u;
static const uint particle_render_volumetric  = 1u;
static const uint volume_width                = 160u;
static const uint volume_height               = 90u;
static const uint volume_depth                = 64u;
static const uint volume_voxel_count          = volume_width * volume_height * volume_depth;
static const float volume_density_scale       = 8192.0f;
static const float volume_color_scale         = 8192.0f;
// how much of the skylight the medium collects, raise it and smoke goes whiter and flatter, drop it
// and the warm beam takes over again
static const float volume_sky_fill            = 0.145f;
// how much of the reprojected grid survives into the next frame, high enough to average the five or so
// successive splat subsets it takes to cover the live set, low enough that a plume does not tow a ghost,
// this is the knob for that trade, and a voxel the camera swept across keeps far less because its history
// describes a different part of the world
static const float volume_history_keep        = 0.82f;
static const float volume_history_keep_moving = 0.40f;
// mie scattering off smoke is strongly forward, which is what puts the bright halo on a plume with the
// sun behind it, near isotropic leaves it an evenly grey lump
static const float volume_phase_directional   = 0.60f;
static const float volume_phase_local         = 0.45f;
// how the two lobes are split, the forward one carries most of it, and the back lobe is a little tighter
// than the forward one is wide
static const float volume_phase_forward_weight = 0.72f;
static const float volume_phase_back_ratio     = 0.55f;
// later light bounces, a medium lit by single scattering alone reads dark because most of the light
// that makes real smoke bright has bounced several times before it leaves
static const uint  volume_scatter_octaves     = 3u;
static const float volume_scatter_falloff     = 0.40f;
// held back now that the light march supplies a real shaded core, too much of this fills the shadow
// back in and flattens the plume out again
static const float volume_scatter_gain        = 0.35f;

uint volume_index(uint3 voxel)
{
    return voxel.x + voxel.y * volume_width + voxel.z * volume_width * volume_height;
}

// metres spanned by one slice at this range, the exponential split makes it a function of distance and
// both the splat and the march need it, the splat to turn a particle radius into slice space and the
// march to pick a step that is finer than the grid it is reading
float volume_slice_thickness(float dist)
{
    float k = volume_max_distance / volume_min_distance;
    return log(k) * (dist + volume_max_distance / (k - 1.0f)) / (float)volume_depth;
}

float henyey_greenstein(float cos_theta, float g)
{
    g = clamp(g, -0.9f, 0.9f);
    float g2 = g * g;
    float d  = max(1.0f + g2 - 2.0f * g * cos_theta, 0.0001f);
    return (1.0f - g2) / (4.0f * PI * d * sqrt(d));
}

// two lobes, not one
//
// a single forward lobe is only half of what mie scattering off a smoke droplet does. the forward peak is
// the bigger one and it is what lights a plume up when the sun is behind it, but there is a second peak
// straight back toward the light, and that is what puts the bright silver edge on a plume lit from the
// camera side and gives it the shape that tells you how big it is. with one lobe a plume viewed away from
// the sun has nothing at all and reads as a flat grey cutout
float volume_phase(float cos_theta, float g)
{
    return lerp(henyey_greenstein(cos_theta, -g * volume_phase_back_ratio),
                henyey_greenstein(cos_theta, g),
                volume_phase_forward_weight);
}

// Two staggered backtraces advect the sub-grid detail with the local flow.
// Each trace fades out before it resets, bounding stretch inside a vortex.
float4 volume_turbulence(float3 position, float3 velocity, float time, float age, float footprint)
{
    float clock = time * 2.0f + dot(position, float3(0.13f, 0.17f, -0.09f));
    float2 phase = frac(clock + float2(0.0f, 0.5f));
    float blend = smoothstep(0.0f, 1.0f, abs(phase.x * 2.0f - 1.0f));
    float3 p = position * 0.34f + float3(0.15f, -0.27f, 0.18f) * age;
    float3 flow = velocity * min(1.0f, 3.2f / max(length(velocity), 0.001f)) * 0.17f;
    float3 a = p - (phase.x - 0.5f) * flow;
    float3 b = p - (phase.y - 0.5f) * flow;
    float4 curl = lerp(tex_volume_noise.SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), a, 0),
                       tex_volume_noise.SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), b, 0), blend);
    float3 fold = (curl.gba - 0.48f) * float3(0.35f, -0.18f, 0.10f);
    // Blend samples, since interpolating the coordinates cancels the flow
    // and leaves stationary grain when the plume moves past the camera.
    float4 detail = lerp(tex_volume_noise.SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), a.zxy * 2.35f + fold, 0),
                         tex_volume_noise.SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), b.zxy * 2.35f + fold, 0), blend);
    float band = 1.0f - smoothstep(0.018f, 0.075f, footprint);
    float coarse = dot(curl.gba, float3(0.63f, 0.26f, 0.11f));
    float fine = dot(detail.gba - 0.48f, float3(0.65f, 0.28f, 0.14f));
    return float4(fold, coarse + fine * band);
}

float3 volume_world_position(uint3 voxel)
{
    float2 uv = (float2(voxel.xy) + 0.5f) / float2((float)volume_width, (float)volume_height);
    float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    float4 view_far = mul(float4(ndc, 1.0f, 1.0f), get_projection_inverted());
    float3 view_dir = normalize(view_far.xyz / view_far.w);
    float3 world_dir = normalize(mul(float4(view_dir, 0.0f), get_view_inverted()).xyz);
    float distance_camera = volume_slice_to_distance(((float)voxel.z + 0.5f) / (float)volume_depth);
    return get_camera_position() + world_dir * distance_camera;
}

Surface build_volume_surface(float3 position, float3 ray_direction, uint2 pixel, float2 uv)
{
    Surface surface;
    surface.flags                  = 0u;
    surface.albedo                 = 1.0f;
    surface.alpha                  = 1.0f;
    surface.roughness              = 1.0f;
    surface.roughness_alpha        = 1.0f;
    surface.metallic               = 0.0f;
    surface.clearcoat              = 0.0f;
    surface.clearcoat_roughness    = 0.0f;
    surface.anisotropic            = 0.0f;
    surface.anisotropic_rotation   = 0.0f;
    surface.sheen                  = 0.0f;
    surface.sheen_color            = 0.0f;
    surface.sheen_roughness        = 0.0f;
    surface.subsurface_scattering  = 0.0f;
    surface.subsurface_radius      = 0.0f;
    surface.flake_weight           = 0.0f;
    surface.occlusion              = 1.0f;
    surface.emissive               = 0.0f;
    surface.F0                     = 0.04f;
    surface.pos                    = pixel;
    surface.uv                     = uv;
    surface.depth                  = 0.0f;
    surface.position               = position;
    surface.normal                 = -ray_direction;
    surface.bent_normal            = surface.normal;
    surface.camera_to_pixel        = ray_direction;
    surface.camera_to_pixel_length = distance(position, get_camera_position());
    surface.diffuse_energy         = 1.0f;

    return surface;
}

#if defined(VOLUME_CLEAR)

[numthreads(256, 1, 1)]
void main_cs(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint index = dispatch_thread_id.x;
    if (index >= volume_voxel_count)
    {
        return;
    }

    if (index < volume_width * volume_height)
    {
        particle_volume_density[volume_voxel_count + 2u * index]      = asuint(volume_max_distance);
        particle_volume_density[volume_voxel_count + 2u * index + 1u] = 0u;
    }
    particle_volume_density[index]         = 0u;
    particle_volume_color[index * 4u + 0u] = 0u;
    particle_volume_color[index * 4u + 1u] = 0u;
    particle_volume_color[index * 4u + 2u] = 0u;
    particle_volume_color[index * 4u + 3u] = 0u;
}

#elif defined(VOLUME_SPLAT)

float volume_hash(uint3 value, uint seed)
{
    uint h = value.x * 73856093u ^ value.y * 19349663u ^ value.z * 83492791u ^ seed;
    h = (h ^ (h >> 16u)) * 2246822519u;
    h = (h ^ (h >> 13u)) * 3266489917u;
    h = h ^ (h >> 16u);
    return (float)(h & 0x00ffffffu) * (1.0f / 16777215.0f);
}

void splat_voxel(uint3 voxel, Particle particle, EmitterParams emitter, float falloff, float age)
{
    uint index = volume_index(voxel);
    float density = saturate(particle.color.a) * max(emitter.volume_density, 0.0f) * falloff;
    if (!isfinite(density) || !(density > 0.0001f) || density * max(volume_density_scale, volume_color_scale) < 1.0f)
    {
        return;
    }

    float3 rgb = saturate(particle.color.rgb);
    if (!all(isfinite(rgb)))
    {
        rgb = 0.0f;
    }
    if (!isfinite(age))
    {
        age = 0.0f;
    }

    uint density_u = (uint)min(density * volume_density_scale, 65535.0f);
    uint r_u       = (uint)min(rgb.r * density * volume_color_scale, 65535.0f);
    uint g_u       = (uint)min(rgb.g * density * volume_color_scale, 65535.0f);
    uint b_u       = (uint)min(rgb.b * density * volume_color_scale, 65535.0f);
    uint age_u     = (uint)min(saturate(age) * density * volume_color_scale, 65535.0f);

    InterlockedAdd(particle_volume_density[index], density_u);
    InterlockedAdd(particle_volume_color[index * 4u + 0u], r_u);
    InterlockedAdd(particle_volume_color[index * 4u + 1u], g_u);
    InterlockedAdd(particle_volume_color[index * 4u + 2u], b_u);
    InterlockedAdd(particle_volume_color[index * 4u + 3u], age_u);
}

[numthreads(256, 1, 1)]
void main_cs(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint index = dispatch_thread_id.x;
    EmitterParams root = particle_emitter[0];
    if (index >= root.max_particles || root.emitter_count == 0u)
    {
        return;
    }

    Particle particle = particle_buffer_a[index];
    if (!all(isfinite(particle.position)) || !isfinite(particle.size) || !all(isfinite(particle.color)) ||
        !isfinite(particle.lifetime) || !isfinite(particle.max_lifetime) ||
        !(particle.lifetime > 0.0f) || !(particle.max_lifetime > 0.0f) || !(particle.color.a > 0.0f))
    {
        return;
    }

    uint emitter_index = min(particle.emitter_index, root.emitter_count - 1u);
    EmitterParams emitter = particle_emitter[emitter_index];
    if (emitter.render_mode != particle_render_volumetric ||
        particle.owner_id_low != emitter.owner_id_low || particle.owner_id_high != emitter.owner_id_high)
    {
        return;
    }

    // one splat scatters into hundreds of voxels, so the cost grows without bound as the emitter fills
    // up, take an evenly spaced subset and scale it up to carry the density the skipped ones would have
    //
    // which subset is taken rotates with the frame, so across a handful of frames every particle gets
    // deposited, and the resolve accumulates those frames against a reprojected history, so the field the
    // march reads is built from the whole live set while the splat only ever pays for a fraction of it,
    // a fixed subset instead left the same few particles carrying several times their own density forever
    // and a plume made of a few fat smooth ellipsoids is what that looks like
    uint stride = max(emitter.volume_splat_stride, 1u);
    if (stride > 1u && (index % stride) != (emitter.frame % stride))
    {
        return;
    }

    float4 clip = mul(float4(particle.position, 1.0f), buffer_frame.view_projection);
    if (!all(isfinite(clip)) || !(clip.w > 0.0f))
    {
        return;
    }

    float3 ndc = clip.xyz / clip.w;
    float distance_camera = distance(particle.position, get_camera_position());
    if (!isfinite(distance_camera) || !(distance_camera > 0.01f && distance_camera < volume_max_distance))
    {
        return;
    }

    // zero at birth, one about to die, deposited density weighted so the march can read how old the smoke
    // in a voxel is and give it a noise phase that belongs to it
    float particle_age = 1.0f - saturate(particle.lifetime / max(particle.max_lifetime, 0.0001f));

    float2 uv = ndc.xy * float2(0.5f, -0.5f) + 0.5f;
    float3 center = float3(uv * float2(volume_width, volume_height), volume_distance_to_slice(distance_camera) * (float)volume_depth);
    uint particle_seed = asuint(particle.max_lifetime) ^ (asuint(particle.start_size) * 1664525u) ^ (emitter_index * 1013904223u);

    // the depth extent used to be a slice count derived from the far plane, which floored at one slice,
    // and a slice was a metre and a half, so a twenty centimetre puff was deposited three metres deep and
    // the plume lost every trace of depth structure, take the world radius through the slice thickness at
    // its own range instead and let it come out below a slice, the trilinear filter carries the remainder
    float radius_world = max(particle.size * 0.5f, 0.001f);
    float thickness    = max(volume_slice_thickness(distance_camera), 0.001f);
    float4x4 projection = get_projection();
    float2 projected_radius = radius_world / max(clip.w, 0.25f)
        * abs(float2(projection[0][0], projection[1][1])) * float2(volume_width, volume_height) * 0.5f;
    float want_x       = projected_radius.x * lerp(0.72f, 1.08f, volume_hash(uint3(3u, 17u, 41u), particle_seed));
    float want_y       = projected_radius.y * lerp(0.65f, 1.00f, volume_hash(uint3(5u, 23u, 59u), particle_seed));
    float want_d       = radius_world / thickness * lerp(0.78f, 1.16f, volume_hash(uint3(7u, 29u, 67u), particle_seed));

    // Cover neighbouring sample centres even for a sub-voxel puff. The volume
    // correction below preserves its mass as it moves between depth slices.
    float radius_x = clamp(sqrt(want_x * want_x + 1.44f), 1.2f, 12.0f);
    float radius_y = clamp(sqrt(want_y * want_y + 1.44f), 1.2f, 12.0f);
    float radius_d = clamp(sqrt(want_d * want_d + 1.44f), 1.2f, 6.0f);
    if (!all(isfinite(center)) || !isfinite(radius_x) || !isfinite(radius_y) || !isfinite(radius_d))
    {
        return;
    }
    // Cull the footprint, not its centre, so smoke rolls through the screen edge
    // without losing an entire puff while some of it is still visible.
    if (center.x + radius_x < 0.0f || center.x - radius_x >= volume_width ||
        center.y + radius_y < 0.0f || center.y - radius_y >= volume_height)
        return;

    // the footprint is clamped for cost at one end and by the grid floor at the other, and a clamped
    // footprint no longer matches the particle, a near puff was spread thinner than it is and a far one
    // thicker, so the plume changed density as the camera moved and no authored value could hold, rescale
    // the peak by the ratio of the extent it asked for to the one it got and the deposited mass stops
    // caring about either the range or the slice split, the cap keeps a distant particle collapsed into a
    // single voxel from coming back as a bright dot
    float mass_scale = (want_x * want_y * want_d) / max(radius_x * radius_y * radius_d, 0.0001f);
    mass_scale = min(mass_scale, 3.0f);
    if (!isfinite(mass_scale) || !(mass_scale > 0.0f))
    {
        return;
    }

    // smoke that also lives in the fluid grid is already there as density, inside the grid its particles
    // are only tracers waiting to carry the trail on past the faces, so they come in as the grid goes out
    if (particle.fluid_deposited != 0u)
    {
        // Match the deposited mass of the solver as an expanding tracer
        // leaves the grid. Otherwise it brightens abruptly at the boundary.
        float reference = lerp(particle.start_size, particle.end_size, 0.60f);
        float dilution = pow(saturate(reference / max(particle.size, 0.001f)), 2.35f);
        mass_scale *= 0.38f * dilution * (1.0f - fluid_weight(particle.position));
        if (mass_scale <= 0.0f)
        {
            return;
        }
    }

    // All five fixed-point sums truncate to zero below one unit. Invert the
    // squared falloff to bound contributing voxels, with a rounding margin.
    float peak = saturate(particle.color.a) * max(emitter.volume_density, 0.0f)
               * (float)stride * mass_scale * max(volume_density_scale, volume_color_scale);
    if (peak < 0.9999f)
        return;
    float cutoff = saturate(1.00001f - sqrt(0.9999f / peak));
    float3 radii = float3(radius_x, radius_y, radius_d) * sqrt(cutoff);
    int3 lo = max(int3(ceil(center - radii - 0.501f)), 0);
    int3 hi = min(int3(floor(center + radii - 0.499f)), int3(volume_width, volume_height, volume_depth) - 1);

    [loop]
    for (int z = lo.z; z <= hi.z; z++)
    {
        float dz = (float(z) + 0.5f - center.z) / radius_d;
        [loop]
        for (int y = lo.y; y <= hi.y; y++)
        {
            float dy = (float(y) + 0.5f - center.y) / radius_y;
            float span_sq = cutoff - (dy * dy + dz * dz);
            if (span_sq < 0.0f)
                continue;

            float span = radius_x * sqrt(span_sq);
            int first = max(lo.x, (int)ceil(center.x - span - 0.501f));
            int last = min(hi.x, (int)floor(center.x + span - 0.499f));
            [loop]
            for (int x = first; x <= last; x++)
            {
                float3 delta = float3((float(x) + 0.5f - center.x) / radius_x, dy, dz);
                float dist_sq = dot(delta, delta);
                if (!(dist_sq < 1.0f))
                {
                    continue;
                }

                // the envelope stays smooth, the hash that used to break it up was keyed on the screen
                // space voxel index so it sat still in front of the camera while the smoke moved through
                // it, a fixed screen door at grid frequency rather than structure belonging to the plume
                float falloff = (1.0f - dist_sq) * (1.0f - dist_sq);
                splat_voxel(uint3(x, y, z), particle, emitter, falloff * (float)stride * mass_scale, particle_age);
            }
        }
    }
}

#elif defined(VOLUME_RESOLVE)

// Positive float distances sort in the same order as their bit patterns. Both
// grids reduce into these bounds, which are only used to skip empty ray segments.
void include_volume_interval(uint2 xy, float near_t, float far_t)
{
    uint slot = volume_voxel_count + 2u * (xy.x + xy.y * volume_width);
    InterlockedMin(particle_volume_density[slot], asuint(max(near_t, 0.0f)));
    InterlockedMax(particle_volume_density[slot + 1u], asuint(min(far_t, volume_max_distance)));
}

void include_fluid_brick(uint3 brick)
{
    // Eight trilinear samples cover every cell of a 4^3 brick. Density cannot
    // be negative, so an empty brick cannot hide a thin tread jet.
    float3 corner = float3(brick * 4u);
    float peak = 0.0f;
    [unroll]
    for (uint i = 0; i < 8; ++i)
    {
        float3 uvw = (corner + 1.0f + 2.0f * float3(i & 1u, (i >> 1u) & 1u, i >> 2u)) / float3(fluid_resolution);
        peak = max(peak, tex_fluid_scalar.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw, 0).r);
    }
    if (peak < 0.0001f)
        return;

    // Bound the full trilinear support, including half a cell outside the brick.
    float3 center = fluid_origin() + (corner + 2.0f) * fluid_cell_size();
    float radius = 2.5f * sqrt(3.0f) * fluid_cell_size();
    float dist = distance(center, get_camera_position());
    float4 clip = mul(float4(center, 1.0f), get_view_projection());
    float4x4 proj = get_projection();
    float2 slope = abs(float2(proj[0][0], proj[1][1]));
    if (clip.w <= -radius || dist - radius >= volume_max_distance ||
        any(abs(clip.xy) > clip.w + radius * sqrt(1.0f + slope * slope)))
        return;

    float2 size = float2(volume_width, volume_height);
    float2 lo = 0.0f, hi = size - 1.0f;
    if (clip.w > radius)
    {
        float2 uv = ndc_to_uv(clip.xy / clip.w);
        float2 extent = (slope * 0.5f + abs(uv - 0.5f)) * radius / (clip.w - radius);
        lo = max(lo, floor((uv - extent) * size));
        hi = min(hi, floor((uv + extent) * size));
    }

    [loop] for (int y = (int)lo.y; y <= (int)hi.y; ++y)
    [loop] for (int x = (int)lo.x; x <= (int)hi.x; ++x)
        include_volume_interval(uint2(x, y), dist - radius, dist + radius);
}

[numthreads(8, 8, 4)]
void main_cs(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    if (dispatch_thread_id.x >= volume_width || dispatch_thread_id.y >= volume_height || dispatch_thread_id.z >= volume_depth)
    {
        return;
    }

    if (fluid_enabled() && all(dispatch_thread_id < fluid_resolution / 4u))
        include_fluid_brick(dispatch_thread_id);

    uint index = volume_index(dispatch_thread_id);
    uint density_u = particle_volume_density[index];
    // unclamped, the old saturate capped the field at one, which held peak optical depth near one and a
    // half and left the densest core about a quarter transparent, so the medium could never go opaque, it
    // could only ever be haze, and the carved structure had no range to work in either, r16 float carries
    // four orders of magnitude past this
    float density = (float)density_u / volume_density_scale;
    float3 rgb = 0.0f;
    float  age = 0.0f;
    if (density_u > 0u)
    {
        // all four channels were accumulated density weighted, so dividing by the density recovers the mean
        float norm = (float)density_u * volume_color_scale / volume_density_scale;
        rgb = float3((float)particle_volume_color[index * 4u + 0u],
                     (float)particle_volume_color[index * 4u + 1u],
                     (float)particle_volume_color[index * 4u + 2u]) / norm;
        age = (float)particle_volume_color[index * 4u + 3u] / norm;
    }

    // rgb albedo, a density; age lives in the companion R8_Unorm volume
    float4 current     = float4(saturate(rgb) * density, density);
    float  current_age = saturate(age);

    bool reset_history = pass_bool(pass_particles_volumetric::reset_history);
    float4 result     = current;
    float  result_age = current_age;
    if (!reset_history && pass_bool(pass_particles_volumetric::subsampled))
    {
        float3 world_position = volume_world_position(dispatch_thread_id);
        float4 prev_clip = mul(float4(world_position, 1.0f), get_view_projection_previous());
        if (prev_clip.w > 0.0f)
        {
            float3 prev_ndc  = prev_clip.xyz / prev_clip.w;
            float2 prev_uv   = ndc_to_uv(prev_ndc.xy);
            float  prev_dist = length(world_position - buffer_frame.camera_position_previous);
            float  prev_w    = volume_distance_to_slice(prev_dist);
            if (is_valid_uv(prev_uv) && prev_w > 0.0f && prev_w < 1.0f)
            {
                float4 history     = tex3d.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), float3(prev_uv, prev_w), 0.0f);
                float  history_age = tex_volume_age.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), float3(prev_uv, prev_w), 0.0f);
                if (all(isfinite(history)) && isfinite(history_age))
                {
                    history.rgb = max(history.rgb, 0.0f);
                    history.a   = max(history.a, 0.0f);
                    history_age = saturate(history_age);

                    float2 uv_delta = prev_uv - float2((float2(dispatch_thread_id.xy) + 0.5f) / float2((float)volume_width, (float)volume_height));
                    float voxel_motion = length(uv_delta * float2((float)volume_width, (float)volume_height));
                    float keep = lerp(volume_history_keep, volume_history_keep_moving, saturate(voxel_motion * 0.5f));

                    // Interpolate premultiplied color so empty neighbours cannot
                    // turn the edge of a white wisp black during reprojection.
                    result = lerp(current, history, keep);
                    float w_cur  = current.a * (1.0f - keep);
                    float w_hist = history.a * keep;
                    float w_sum  = w_cur + w_hist;
                    result_age = w_sum > 0.0001f ? (current_age * w_cur + history_age * w_hist) / w_sum : current_age;
                }
            }
        }
    }

    if (result.a > 0.0005f)
    {
        float slice = (float)dispatch_thread_id.z + 0.5f;
        include_volume_interval(dispatch_thread_id.xy, volume_slice_to_distance((slice - 1.0f) / volume_depth),
                                volume_slice_to_distance((slice + 1.0f) / volume_depth));
    }
    tex3d_uav[dispatch_thread_id]          = result;
    tex_volume_age_uav[dispatch_thread_id] = result_age;
}

#elif defined(VOLUME_COMPOSITE)

// Smoke may reach the windshield from any side. Start an interior view at
// the exit of the cabin even if the camera is outside the active fluid grid.
float volume_cabin_exit(float3 direction)
{
    [loop]
    for (uint i = 0; i < pass_uint(pass_particles_fluid::body_count); ++i)
    {
        ParticleFluidRecord body = particle_fluid_scene[fluid_body_offset + i * 2u];
        float3 delta = get_camera_position() - body.a.xyz;
        if (dot(delta, delta) > 16.0f)
            continue;

        float3x3 frame = float3x3(body.b.xyz, body.c.xyz, body.d.xyz);
        float3 local = mul(frame, delta);
        float3 extents = float3(body.b.w * 0.88f, body.c.w, body.d.w * 0.58f);
        if (all(abs(local) < extents))
        {
            float3 d = mul(frame, direction);
            float3 exit_t = (extents - sign(d) * local) / max(abs(d), 0.00001f);
            return min(exit_t.x, min(exit_t.y, exit_t.z));
        }
    }
    return 0.0f;
}

// Premultiplied froxel color and fluid mass are mixed before erosion. The
// same eddies displace the silhouette and break its thin edges into wisps.
float volume_medium(float3 uvw, float3 pos, float time, float footprint, out float3 albedo)
{
    albedo = 0.0f;
    float4 froxel = tex3d.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw, 0);
    float weight = fluid_weight(pos);
    float4 scalar = weight > 0.0f ? fluid_sample_scalar(pos) : 0.0f;
    float density = froxel.a + weight * scalar.r;
    if (density < 0.001f || !all(isfinite(froxel)))
        return 0.0f;

    float4 air = weight > 0.0f ? fluid_sample_air(pos) : 0.0f;
    if (air.w >= 0.5f)
        return 0.0f;
    float3 drift = lerp(fluid_ambient_velocity() + float3(0.0f, 0.22f, 0.0f), air.xyz, weight);
    float age = froxel.a > 0.0f ? tex_volume_age.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw, 0) : 0.0f;
    age = saturate((age * froxel.a + weight * scalar.b) / density);
    float4 turbulence = volume_turbulence(pos, drift, time, age, footprint);
    float3 color = froxel.rgb;
    if (weight * scalar.r > 0.0001f)
    {
        float3 folded = pos + turbulence.xyz * (1.0f - air.w) * lerp(0.65f, 1.65f, age);
        float mass = weight * fluid_sample_scalar(folded).r;
        color += mass * fluid_sample_color(folded);
        density = froxel.a + mass;
    }
    albedo = saturate(color / max(density, 0.0001f));
    float core = smoothstep(0.20f, 2.8f, density);
    float edge = 0.49f + age * 0.10f - core * 0.10f;
    float filament = smoothstep(edge - 0.13f, edge + 0.15f, turbulence.w);
    return density * lerp(0.025f + core * 0.06f, 1.85f, filament);
}

#ifdef RAY_TRACING_ENABLED
float trace_volume_shadow_ray(Light light, float3 sample_pos, float3 light_dir)
{
    float t_max = 60.0f;
    if (!light.is_directional())
    {
        float3 target   = light.is_area() ? light.compute_closest_point_on_area(sample_pos) : light.position;
        float  dist     = length(target - sample_pos);
        if (dist <= 0.22f)
        {
            return 1.0f;
        }
        t_max = max(dist - 0.16f, 0.01f);
    }

    RayDesc ray;
    ray.Origin    = sample_pos + light_dir * 0.06f;
    ray.Direction = light_dir;
    ray.TMin      = 0.001f;
    ray.TMax      = t_max;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> query;
    query.TraceRayInline(tlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0x11, ray);
    query.Proceed();
    return query.CommittedStatus() == COMMITTED_NOTHING ? 1.0f : 0.0f;
}
#endif

float3 evaluate_volume_light(uint light_index, float3 sample_pos, float3 ray_direction, uint2 pixel, float2 uv)
{
    Surface surface = build_volume_surface(sample_pos, ray_direction, pixel, uv);

    Light light;
    light.Build(light_index, surface);

    float3 light_dir;
    float local_atten;
    compute_volumetric_light_sample(light, sample_pos, light_dir, local_atten, 0.08f);
    if (local_atten <= 0.0f)
    {
        return 0.0f;
    }

    // Soft near-field knee prevents inverse-square spikes when taillights or exhaust flashes sit inside dense smoke
    if (!light.is_directional())
    {
        local_atten = local_atten / (1.0f + local_atten * 0.22f);
    }

    surface.normal      = light_dir;
    surface.bent_normal = light_dir;

    float visibility = 1.0f;
    if (light.has_shadows())
    {
    #ifdef RAY_TRACING_ENABLED
        if (is_ray_traced_shadows_enabled() || is_restir_pt_enabled())
        {
            if (pass_bool(pass_particles_fluid::trace_scene))
                visibility = trace_volume_shadow_ray(light, sample_pos, light_dir);
        }
        else
    #endif
        {
            visibility = compute_shadow(surface, light);
        }
    }
    if (light.is_directional())
        visibility *= cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), sample_pos, light_dir, get_camera_position());
    if (visibility <= 0.001f)
    {
        return 0.0f;
    }

    float phase = volume_phase(dot(ray_direction, light_dir), light.is_directional() ? volume_phase_directional : volume_phase_local);

    float reach = 3.2f;
    if (!light.is_directional())
    {
        float3 target = light.is_area() ? light.compute_closest_point_on_area(sample_pos) : light.position;
        reach = min(2.4f, distance(sample_pos, target));
    }
    visibility *= particle_transmittance(sample_pos, light_dir, reach, light.is_directional() ? 5u : 4u, true);

    return light.color * light.intensity * local_atten * visibility * phase;
}

float3 evaluate_volume_lighting(float3 sample_pos, float3 ray_direction, uint2 pixel, float2 uv)
{
    // skylight plus subtle night sky / stadium-haze ambient floor so unlit night plumes stay softly legible instead of crushing to black
    float3 night    = (night_sky_radiance(0.35f) + night_airglow_rad * 1.15f) * 1.45f;
    float sky_visibility = particle_transmittance(sample_pos, float3(0, 1, 0), 2.5f, 4u, true);
    float3 sky = particle_sky_radiance(get_sky_fill_radiance() * volume_sky_fill) + night;
    // The open sky does not reach in under a roof. Without this, exhaust in a
    // garage glows brighter than the walls around it.
    sky *= lerp(0.10f, 1.0f, rain_exposure_at(sample_pos, 0.25f));
    // A broad hemisphere still illuminates a core occluded from the zenith.
    float3 lighting = sky * lerp(0.26f, 1.0f, sky_visibility);
    uint total_lights = buffer_frame.cluster_light_count;

    if (total_lights > 0u)
    {
        lighting += evaluate_volume_light(0u, sample_pos, ray_direction, pixel, uv);
    }

    if (total_lights > 1u)
    {
        float view_z = mul(float4(sample_pos, 1.0f), get_view()).z;
        uint3 cid    = cluster_id_from_screen(uv, view_z);
        uint flat_id = cluster_flat(cid);
        uint2 range  = cluster_light_grid[flat_id];

        // Clusters are in light ID order. Restrict the expensive visibility work
        // to lights whose cone and range actually reach the scattering sample.
        uint light_count = range.y;

        [loop]
        for (uint k = 0u; k < light_count; k++)
        {
            uint light_index = cluster_light_indices[range.x + k];
            lighting += evaluate_volume_light(light_index, sample_pos, ray_direction, pixel, uv);
        }
    }

    return lighting;
}

// Four columns bound the support of a trilinear froxel sample.
float2 particle_ray_interval(float2 uv)
{
    int2 base = int2(floor(uv * float2(volume_width, volume_height) - 0.5f));
    float2 interval = float2(volume_max_distance, 0.0f);
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        uint2 xy = clamp(base + int2(i & 1u, i >> 1u), 0, int2(volume_width, volume_height) - 1);
        uint slot = volume_voxel_count + 2u * (xy.x + xy.y * volume_width);
        interval.x = min(interval.x, asfloat(particle_volume_density[slot]));
        interval.y = max(interval.y, asfloat(particle_volume_density[slot + 1u]));
    }
    return interval;
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 pixel = thread_id.xy;
    float2 resolution = get_render_resolution_active();
    if (any(pixel >= uint2(resolution)))
        return;

    float2 uv = (float2(pixel) + 0.5f) / resolution;
    float2 interval = particle_ray_interval(uv);
    if (interval.y <= interval.x)
        return;

    float depth = tex_depth.Load(int3(pixel, 0)).r;
    float3 ray = get_position(max(depth, 0.000001f), uv) - get_camera_position();
    float scene_distance = length(ray);
    float end = min(interval.y, scene_distance);
    if (end <= interval.x || scene_distance < 0.001f)
        return;

    float3 direction = ray / scene_distance;
    float time = fmod((float)buffer_frame.time, 600.0f);
    float jitter = lerp(0.32f, 0.68f, noise_blue(float2(pixel)));
    float pixel_width = 2.0f / (resolution.y * abs(get_projection()[1][1]));
    float transmittance = 1.0f;
    float3 scattering = 0.0f;
    float3 lighting = 0.0f;
    float next_light = -1.0f;
    FogTransport fog = (FogTransport)0;
    // Anchor the integration lattice to the camera, not to a varying column
    // bound. Always integrate the final partial step up to the actual surface.
    float t = max(floor(interval.x * 10.0f) * 0.1f, volume_cabin_exit(direction));
    float2 cabin = car_cabin_interval(get_camera_position(), direction);
    const uint max_steps = 96u;
    [loop]
    for (uint i = 0u; i < max_steps && t < end && transmittance > 0.008f; ++i)
    {
        // the voxels are wider than a door, so smoke next to the car would hang over the seats as well
        if (t >= cabin.x && t < cabin.y)
        {
            t = cabin.y;
            continue;
        }
        float step = clamp(t * 0.0125f, 0.10f, 0.42f);
        step = min(end - t, max(step, (end - t) / float(max_steps - i)));
        if (t < cabin.x && cabin.x < cabin.y)
            step = min(step, max(cabin.x - t, 0.001f));
        float sample_t = t + jitter * step;
        t += step;
        float3 pos = get_camera_position() + direction * sample_t;
        float3 albedo;
        float density = volume_medium(float3(uv, volume_distance_to_slice(sample_t)), pos, time, sample_t * pixel_width, albedo);
        if (density < 0.001f)
            continue;

        if (sample_t >= next_light)
        {
            lighting = evaluate_volume_lighting(pos, direction, pixel, uv);
            fog = sample_fog_volume(uv, sample_t);
            next_light = sample_t + max(0.32f, step * 2.9f);
        }

        float optical_depth = density * step * volume_extinction_scale;
        float step_transmittance = exp(-optical_depth);
        float scattered = 1.0f - step_transmittance;
        float order_gain = volume_scatter_gain;
        [unroll]
        for (uint order = 1u; order < volume_scatter_octaves; ++order)
        {
            optical_depth *= volume_scatter_falloff;
            scattered += order_gain * (1.0f - exp(-optical_depth));
            order_gain *= volume_scatter_gain;
        }

        scattering += transmittance * (fog.transmittance * albedo * lighting * scattered
                    + fog.scattering * (1.0f - step_transmittance));
        transmittance *= step_transmittance;
    }

    if (transmittance >= 0.9999f)
        return;

    float4 frame = tex_uav[pixel];
    frame.rgb = frame.rgb * transmittance + scattering;
    tex_uav[pixel] = frame;

    float4 bias = tex_uav2[pixel];
    bias.rg = max(bias.rg, 1.0f - transmittance);
    tex_uav2[pixel] = bias;
}

#endif
