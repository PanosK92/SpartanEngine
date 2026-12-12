/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common.hlsl"
#include "common_particle_lighting.hlsl"
#include "fog.hlsl"
#include "shadow_mapping.hlsl"
#include "light_cluster.hlsl"
#include "common_particle_fluid.hlsl"

Texture3D<float> tex_volume_age : register(t56);
[[vk::image_format("unknown")]] RWTexture3D<float> tex_volume_age_uav : register(u83);

static const uint particle_render_billboard   = 0u;
static const uint particle_render_volumetric  = 1u;
static const uint volume_width                = 160u;
static const uint volume_height               = 90u;
static const uint volume_depth                = 64u;
static const uint volume_voxel_count          = volume_width * volume_height * volume_depth;
// depth is split exponentially the way the fog volume is, a linear split put the slices a metre and a
// half apart which is wider than an entire plume, so every particle in it landed in one slice and the
// march integrated a constant along the ray, which is what made a plume read as a flat screen space
// blob no matter how much structure the density field carried, exponential spacing spends the slices
// where the smoke actually is and lands them a fifth of a metre apart at the range a chase camera
// sits from the wheels
static const float volume_min_distance        = 0.5f;
static const float volume_max_distance        = 64.0f;
static const float volume_density_scale       = 2048.0f;
static const float volume_color_scale         = 2048.0f;
// a silhouette only reads when the dense parts go properly opaque while the eroded parts go properly
// clear, at a third the densest core reached about sixty percent opacity and the whole plume sat in a
// narrow band of grey, which looks like haze however much structure is in the density field
static const float volume_extinction_scale    = 1.40f;
static const float volume_shadow_min_light    = 0.12f;
// how much of the skylight the medium collects, raise it and smoke goes whiter and flatter, drop it
// and the warm beam takes over again
static const float volume_sky_fill            = 0.18f;
// marching toward the light is what puts a lit face and a shaded core on the plume, and that gradient
// is the main thing the eye reads as volume, two metres covers a full rolling billow
static const uint  volume_shadow_taps         = 3u;
static const uint  volume_shadow_taps_local   = 2u;
static const float volume_shadow_length       = 2.00f;
static const float volume_shadow_length_local = 1.65f;
// a multiplier on the view ray extinction rather than an absolute density, the old three point two was
// there to make a field clamped at one cast a visible shadow at all, and with the clamp gone it would
// darken the medium three times harder than the same medium attenuates the camera, which is not a
// property any medium has
static const float volume_shadow_density      = 1.15f;
// the grid is 160x90 across the screen, a twelve pixel block per voxel at 1080p and trilinear
// filtering smears it wider, so nothing finer can ever live in it and a plume resolves as a smooth
// ball however many particles feed it, the grid carries the coarse envelope only and these drive the
// structure carved in per ray sample instead, in world space, at full pixel resolution
static const float volume_detail_frequency    = 2.75f;
static const float volume_detail_amount       = 0.58f;
static const float volume_detail_contrast     = 0.62f;
static const float volume_detail_drift        = 0.22f;
static const float3 volume_detail_drift_axis  = float3(0.0f, -1.0f, 0.0f);
// how far a parcel's noise phase travels over a full lifetime, a little over one cell of the base octave,
// which is enough that a young parcel and an old one never read the same pattern, and the axis is a
// diagonal so it never aligns with the drift and beats against it
static const float3 volume_detail_age_axis    = float3(0.62f, 0.31f, -0.72f);
static const float  volume_detail_age_span    = 1.30f;
// the density the erosion is scaled against, the field is no longer capped at one so the threshold it
// subtracts needs a reference to be a fraction of, this is roughly the density of the thin skirt around
// a plume, everything below it can be eroded away completely and the core keeps its full range
static const float volume_detail_reference    = 1.0f;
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

// slice_u runs zero to one across the grid, voxel z holds the range at (z + 0.5) / volume_depth, which
// is also its texture coordinate, so nothing here needs a half voxel correction
float volume_slice_to_distance(float slice_u)
{
    float k = volume_max_distance / volume_min_distance;
    return (pow(k, saturate(slice_u)) - 1.0f) / (k - 1.0f) * volume_max_distance;
}

float volume_distance_to_slice(float dist)
{
    float k = volume_max_distance / volume_min_distance;
    return saturate(log(max(dist, 0.0f) / volume_max_distance * (k - 1.0f) + 1.0f) / log(k));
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

float volume_noise_hash(float3 p)
{
    p = frac(p * 0.3183099f + 0.1f);
    p *= 17.0f;
    return frac(p.x * p.y * p.z * (p.x + p.y + p.z));
}

float volume_value_noise(float3 p)
{
    float3 i = floor(p);
    float3 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);

    float2 a = float2(0.0f, 1.0f);
    return lerp(lerp(lerp(volume_noise_hash(i + a.xxx), volume_noise_hash(i + a.yxx), f.x),
                     lerp(volume_noise_hash(i + a.xyx), volume_noise_hash(i + a.yyx), f.x), f.y),
                lerp(lerp(volume_noise_hash(i + a.xxy), volume_noise_hash(i + a.yxy), f.x),
                     lerp(volume_noise_hash(i + a.xyy), volume_noise_hash(i + a.yyy), f.x), f.y), f.z);
}

// where in the noise field a parcel of this age, at this point, reads its structure from
//
// the field used to be a function of world position and the clock alone, so it slid past the smoke like
// a projected texture and the eye read the slide rather than the smoke, which is the single thing that
// most makes a plume look like drifting fog. offsetting the lookup by the parcel's own age fixes the
// pattern in the parcel's frame instead, so a puff keeps its structure as it travels and two puffs of
// different ages never share one, and because a parcel's age advances as it lives, the structure inside
// it evolves on its own without the field having to move at all
//
// the clock term is kept but small, in a steady plume the age field stops changing in space, so with the
// age term alone a burnout that had reached equilibrium would sit there frozen like marble
float3 volume_detail_phase(float age, float time)
{
    return volume_detail_age_axis * age * volume_detail_age_span +
           volume_detail_drift_axis * time * volume_detail_drift;
}

// each octave scales the same phase offset with its own frequency, so the whole field shifts with the
// parcel coherently rather than the octaves sliding apart from one another
float volume_detail_noise(float3 position, float3 phase)
{
    // Bend the detail coordinates into sheets before sampling the small scales.
    // The low-frequency warp breaks up round noise cells without doubling noise taps.
    float3 warp = sin(position.yzx * 0.47f + phase.zxy * 0.31f)
                + sin(position.zxy * 0.31f - phase.yzx * 0.23f);
    position += warp * 0.42f;
    float sum  = 0.0f;
    float amp  = 0.5f;
    float freq = 1.0f;

    [unroll]
    for (uint i = 0u; i < 3u; i++)
    {
        sum  += amp * volume_value_noise(position * freq + phase * freq);
        amp  *= 0.5f;
        freq *= 2.37f;
    }

    return sum * (1.0f / 0.875f);
}

// erosion subtracts from the envelope and rescales what survives, so a saturated core comes back out at
// full strength while the thin skirt around it drops to nothing, that cut edge is what reads as smoke,
// modulating the density instead would only dim the ball and leave it a ball
float volume_carve_density(float density, float3 position, float time, float age)
{
    float n = volume_detail_noise(position * volume_detail_frequency, volume_detail_phase(age, time));
    // subtractive in absolute density now that the field is not capped at one, the old form divided by
    // one minus the threshold and saturated, which put back the exact clip the resolve stopped applying,
    // so every gain in dynamic range died here
    float e = (1.0f - n) * volume_detail_amount * volume_detail_reference;
    // Absolute erosion erased young, sparse smoke behind a moving car. Bound it
    // by local density so detail can shape a thin wisp without deleting it.
    float carved = max(density - min(e, density * 0.75f), 0.0f);

    // erosion alone only ever shows around the fringe because the core stands far above the threshold,
    // so the field needs a multiplicative term as well to break up the middle
    float filament = smoothstep(0.24f, 0.72f, n);
    return carved * lerp(1.0f - volume_detail_contrast, 1.15f, filament);
}

// the shadow ray only needs to know roughly how much medium stands in the way, so it runs the shaping
// octave alone, the finer ones would not survive a four tap integration anyway
float volume_carve_density_coarse(float density, float3 position, float time, float age)
{
    // the phase is in cells of the base octave, same convention as the full carve
    float3 p = position * volume_detail_frequency + volume_detail_phase(age, time);

    float n = volume_value_noise(p);
    float e = (1.0f - n) * volume_detail_amount * volume_detail_reference;

    return max(density - min(e, density * 0.75f), 0.0f);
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

    float radius_x = clamp(want_x, 0.5f, 10.0f);
    float radius_y = clamp(want_y, 0.5f, 10.0f);
    float radius_d = clamp(want_d, 0.35f, 6.0f);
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
    if (emitter.fluid_tracer != 0u)
    {
        mass_scale *= 1.0f - fluid_weight(particle.position);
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

[numthreads(8, 8, 4)]
void main_cs(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    if (dispatch_thread_id.x >= volume_width || dispatch_thread_id.y >= volume_height || dispatch_thread_id.z >= volume_depth)
    {
        return;
    }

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
    float4 current     = float4(saturate(rgb), density);
    float  current_age = saturate(age);

    bool reset_history = pass_bool(pass_particles_volumetric::reset_history);
    float4 result     = current;
    float  result_age = current_age;
    if (!reset_history)
    {
        float3 world_position = volume_world_position(dispatch_thread_id);
        float4 prev_clip = mul(float4(world_position, 1.0f), get_view_projection_previous_unjittered());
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
                    history.rgb = saturate(history.rgb);
                    history.a   = max(history.a, 0.0f);
                    history_age = saturate(history_age);

                    float2 uv_delta = prev_uv - float2((float2(dispatch_thread_id.xy) + 0.5f) / float2((float)volume_width, (float)volume_height));
                    float voxel_motion = length(uv_delta * float2((float)volume_width, (float)volume_height));
                    float keep = lerp(volume_history_keep, volume_history_keep_moving, saturate(voxel_motion * 0.5f));

                    float new_density = lerp(current.a, history.a, keep);
                    float w_cur       = current.a * (1.0f - keep);
                    float w_hist      = history.a * keep;
                    float w_sum       = w_cur + w_hist;
                    float3 blended_rgb = w_sum > 0.0001f ? (current.rgb * w_cur + history.rgb * w_hist) / w_sum : current.rgb;
                    result     = float4(saturate(blended_rgb), new_density);
                    result_age = w_sum > 0.0001f ? (current_age * w_cur + history_age * w_hist) / w_sum : current_age;
                }
            }
        }
    }

    tex3d_uav[dispatch_thread_id]          = result;
    tex_volume_age_uav[dispatch_thread_id] = result_age;
}

#elif defined(VOLUME_COMPOSITE)

// the grid is indexed by screen position and camera distance, so stepping through it toward the light
// means projecting each step back to where it lands on screen
float3 volume_uv_from_world(float3 world_position)
{
    float4 clip = mul(float4(world_position, 1.0f), buffer_frame.view_projection);
    float2 ndc  = clip.xy / max(clip.w, 0.0001f);
    float2 uv   = ndc * float2(0.5f, -0.5f) + 0.5f;

    return float3(uv, volume_distance_to_slice(distance(world_position, get_camera_position())));
}

// the medium at a point: full RGB albedo, parcel age, and combined density from froxels + fluid
void volume_medium_rgb(float3 uvw, float3 world_position, out float3 albedo, out float age, out float density)
{
    float4 froxel = tex3d.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw, 0);
    float  f_age  = tex_volume_age.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw, 0);
    if (!all(isfinite(froxel)) || !isfinite(f_age))
    {
        albedo  = 0.0f;
        age     = 0.0f;
        density = 0.0f;
    }
    else
    {
        albedo  = saturate(froxel.rgb);
        age     = saturate(f_age);
        density = max(froxel.a, 0.0f);
    }

    float3 fluid_albedo;
    float  fluid_age;
    float  fluid_density;
    fluid_sample_medium_rgb(world_position, fluid_albedo, fluid_age, fluid_density);
    if (fluid_density > 0.0f)
    {
        float total = density + fluid_density;
        float inv   = 1.0f / max(total, 0.0001f);
        albedo      = (albedo * density + fluid_albedo * fluid_density) * inv;
        age         = (age * density + fluid_age * fluid_density) * inv;
        density     = total;
    }
}

float volume_self_shadow_ex(float3 position, float3 light_dir, float time, uint taps, float shadow_len, float jitter)
{
    float step_length   = shadow_len / (float)taps;
    float optical_depth = 0.0f;

    [loop]
    for (uint i = 0u; i < taps; i++)
    {
        float3 p   = position + light_dir * (((float)i + jitter) * step_length);
        float3 uvw = volume_uv_from_world(p);
        float3 dummy_albedo;
        float  s_age;
        float  s_density;
        volume_medium_rgb(uvw, p, dummy_albedo, s_age, s_density);
        if (s_density > 0.0005f)
        {
            optical_depth += volume_carve_density_coarse(s_density, p, time, s_age) * step_length;
        }
    }

    return exp(-optical_depth * volume_shadow_density * volume_extinction_scale);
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

float3 evaluate_volume_light(uint light_index, float3 sample_pos, float3 ray_direction, uint2 pixel, float2 uv, bool self_shadow, bool local_self_shadow, float time, float jitter)
{
    Surface surface = build_volume_surface(sample_pos, ray_direction, pixel, uv);

    Light light;
    light.Build(light_index, surface);

    float3 light_dir;
    float local_atten;
    compute_volumetric_light_sample(light, sample_pos, light_dir, local_atten);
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
            // Keep inline RT occlusion for the dominant directional light; local lights rely on attenuation + self-shadowing
            visibility = light.is_directional() ? trace_volume_shadow_ray(light, sample_pos, light_dir) : 1.0f;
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

    if (self_shadow)
    {
        visibility *= volume_self_shadow_ex(sample_pos, light_dir, time, volume_shadow_taps, volume_shadow_length, jitter);
    }
    else if (local_self_shadow && (local_atten * light.intensity) > 0.04f)
    {
        visibility *= volume_self_shadow_ex(sample_pos, light_dir, time, volume_shadow_taps_local, volume_shadow_length_local, jitter);
    }

    return light.color * light.intensity * local_atten * visibility * phase;
}

float3 evaluate_volume_lighting(float3 sample_pos, float3 ray_direction, uint2 pixel, float2 uv, float time, float jitter)
{
    // skylight plus subtle night sky / stadium-haze ambient floor so unlit night plumes stay softly legible instead of crushing to black
    float3 night    = (night_sky_radiance(0.35f) + night_airglow_rad * 1.15f) * 1.45f;
    float3 lighting = particle_sky_radiance(get_sky_fill_radiance() * volume_sky_fill) + night;
    uint total_lights = buffer_frame.cluster_light_count;

    if (total_lights > 0u)
    {
        lighting += evaluate_volume_light(0u, sample_pos, ray_direction, pixel, uv, true, false, time, jitter);
    }

    if (total_lights > 1u)
    {
        float view_z = mul(float4(sample_pos, 1.0f), get_view()).z;
        uint3 cid    = cluster_id_from_screen(uv, view_z);
        uint flat_id = cluster_flat(cid);
        uint2 range  = cluster_light_grid[flat_id];

        // 4 nearest local lights cover headlights, taillights, brake lights, and nearby floodlights
        const uint max_local_lights = 4u;
        uint light_count = min(range.y, max_local_lights);

        [loop]
        for (uint k = 0u; k < light_count; k++)
        {
            uint light_index = cluster_light_indices[range.x + k];
            lighting += evaluate_volume_light(light_index, sample_pos, ray_direction, pixel, uv, false, k < 2u, time, jitter);
        }
    }

    return lighting;
}

float4 march_particle_volume(uint2 pixel, float3 scene_pos, float scene_distance)
{
    float2 uv = (float2(pixel) + 0.5f) / buffer_frame.resolution_render;
    if (scene_distance <= 0.05f)
    {
        return float4(0, 0, 0, 1);
    }

    float transmittance = 1.0f;
    float3 scattering = 0.0f;
    float3 ray_direction = normalize(scene_pos - get_camera_position());
    float time = fmod((float)buffer_frame.time, 600.0f);
    float jitter = noise_blue(float2(pixel));

    const uint  max_steps     = 32u;
    const float enter_density = 0.002f;
    float initial_step = max(0.38f, volume_slice_thickness(0.0f) * 3.5f);

    float t = jitter * initial_step;
    float3 lighting = 0.0f;
    uint light_phase = 0u;
    bool in_medium = false;

    [loop]
    for (uint i = 0u; i < max_steps; i++)
    {
        if (t >= scene_distance || transmittance < 0.03f)
        {
            break;
        }

        float3 sample_pos = get_camera_position() + ray_direction * t;
        float3 sample_albedo;
        float  sample_age;
        float  sample_density;
        volume_medium_rgb(float3(uv, volume_distance_to_slice(t)), sample_pos, sample_albedo, sample_age, sample_density);
        float empty_step = max(0.35f, volume_slice_thickness(t) * 3.2f);
        if (sample_density <= enter_density)
        {
            t += empty_step;
            light_phase = 0u;
            in_medium = false;
            continue;
        }

        // refine entry boundary on first hit so coarse jitter does not produce 2x2 block halftoning
        if (!in_medium)
        {
            in_medium = true;
            float back_t = max(t - 0.5f * empty_step, 0.0f);
            float3 back_pos = get_camera_position() + ray_direction * back_t;
            float3 back_albedo;
            float  back_age;
            float  back_density;
            volume_medium_rgb(float3(uv, volume_distance_to_slice(back_t)), back_pos, back_albedo, back_age, back_density);
            if (back_density > enter_density)
            {
                t              = back_t;
                sample_pos     = back_pos;
                sample_albedo  = back_albedo;
                sample_age     = back_age;
                sample_density = back_density;
            }
        }

        // Resolve dense billows cleanly while spending fewer samples in thin fringes.
        float slice_fraction = lerp(1.25f, 0.65f, saturate(sample_density * 2.0f));
        float fine_step = clamp(volume_slice_thickness(t) * slice_fraction, 0.06f, 0.38f);
        float density = volume_carve_density(sample_density, sample_pos, time, sample_age);

        if (density > 0.0001f)
        {
            if (light_phase == 0u)
            {
                lighting = evaluate_volume_lighting(sample_pos, ray_direction, pixel, uv, time, jitter);
            }
            light_phase = (light_phase + 1u) % 3u;

            float optical_depth = density * fine_step * volume_extinction_scale;

            float3 in_scatter = 0.0f;
            float order_extinction = 1.0f;
            float order_gain = 1.0f;

            [unroll]
            for (uint o = 0u; o < volume_scatter_octaves; o++)
            {
                in_scatter       += lighting * order_gain * (1.0f - exp(-optical_depth * order_extinction));
                order_extinction *= volume_scatter_falloff;
                order_gain       *= volume_scatter_gain;
            }

            FogTransport fog = sample_fog_volume(render_uv_to_screen_uv(uv), t);
            float step_transmittance = exp(-optical_depth);
            scattering += transmittance * (fog.transmittance * sample_albedo * in_scatter
                + fog.scattering * (1.0f - step_transmittance));
            transmittance *= step_transmittance;
        }

        t += fine_step;
    }

    return float4(scattering, transmittance);
}

float3 particle_scene_position(uint2 pixel)
{
    float2 uv = (float2(pixel) + 0.5f) / buffer_frame.resolution_render;
    return get_position(tex_depth.Load(int3(pixel, 0)).r, render_uv_to_screen_uv(uv));
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 tile_offset = uint2(pass_uint(pass_particles_volumetric::tile_offset_x), pass_uint(pass_particles_volumetric::tile_offset_y));
    uint2 base = (thread_id.xy + tile_offset * 8u) * 2u;
    uint2 dimensions = uint2(get_render_resolution_active());
    if (any(base >= dimensions)) return;
    uint phase = buffer_frame.frame & 3u;
    uint2 origin = min(base + uint2(phase & 1u, phase >> 1u), dimensions - 1u);
    float3 scene = particle_scene_position(origin);
    float distance0 = min(length(scene - get_camera_position()), volume_max_distance);
    float4 shared_medium = march_particle_volume(origin, scene, distance0);
    bool shared_empty = !any(shared_medium.rgb > 0.0f) && shared_medium.a >= 0.999f;
    // The 3D density grid varies slowly over a pixel quad. At silhouettes,
    // integrate to the actual receiver so foreground objects still clip smoke.
    [unroll] for (uint i = 0u; i < 4u; ++i)
    {
        uint2 pixel = base + uint2(i & 1u, i >> 1u);
        if (any(pixel >= dimensions)) continue;
        float4 medium = shared_medium;
        if (any(pixel != origin))
        {
            float3 other = particle_scene_position(pixel);
            float d = min(length(other - get_camera_position()), volume_max_distance);
            if (abs(d - distance0) > max(0.03f, 0.005f * min(d, distance0)))
            {
                // If the ray up to distance0 contained zero smoke, any strictly closer silhouette
                // prefix along the same 2x2 pixel quad is also empty; skip redundant raymarching.
                if (!(shared_empty && d <= distance0))
                {
                    medium = march_particle_volume(pixel, other, d);
                }
            }
        }
        if (!any(medium.rgb > 0.0f) && medium.a >= 0.999f) continue;
        float4 frame = tex_uav[pixel];
        frame.rgb = frame.rgb * medium.a + medium.rgb;
        tex_uav[pixel] = frame;

        float4 bias    = tex_uav2[pixel];
        float vol_mask = saturate(1.0f - medium.a);
        bias.r         = max(bias.r, vol_mask);
        bias.g         = max(bias.g, vol_mask);
        tex_uav2[pixel] = bias;
    }
}

#endif
