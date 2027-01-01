/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_PARTICLE_FLUID
//= INCLUDES =========
#include "common.hlsl"
#include "fog_volume.hlsl"
#include "common_rain.hlsl"
#include "common_particle_fluid.hlsl"
#if defined(RENDER) || defined(SIMULATE)
#include "common_car_cabin.hlsl"
#endif
#ifdef RENDER
#include "brdf.hlsl"
#include "common_particle_lighting.hlsl"
#include "spherical_harmonics.hlsl"
#include "shadow_mapping.hlsl"
#include "light_cluster.hlsl"
#endif
#if defined(RENDER) || defined(SIMULATE)
#include "rt_visibility.hlsl"
#endif
//====================

static const uint particle_blend_alpha         = 0u;
static const uint particle_blend_premultiplied = 1u;
static const uint particle_blend_additive      = 2u;
static const uint particle_lighting_lit        = 0u;
static const uint particle_lighting_unlit      = 1u;
static const uint particle_lighting_emissive   = 2u;
static const uint particle_grass_clipping      = 7u; // ParticleRenderMode::GrassClipping
static const uint particle_water_jet           = 8u; // ParticleRenderMode::WaterJet
static const uint particle_water_spray         = 9u; // ParticleRenderMode::WaterSpray
static const uint particle_dirt_spray          = 10u; // ParticleRenderMode::DirtSpray
static const uint particle_clod                = 11u; // ParticleRenderMode::Clod
// how much of the skylight a billboard collects, kept in step with volume_sky_fill so the billboard
// and volumetric paths do not disagree on smoke color when an emitter switches between them
static const float particle_sky_fill           = 0.48f;
// exposure of thrown water and soil relative to the shutter of the camera
static const float thrown_shutter_scale        = 0.22f;
static const float leaf_sky_fill               = 0.6f;
static const float leaf_translucency           = 0.5f;
// how fast the texture churn boils, and how many cycles of it fit across one puff
static const float churn_speed                 = 1.1f;
static const float churn_frequency             = 5.0f;

// One word for the fade target, including colours brighter than white.
// RGB9E5 stores three nine-bit mantissas times 2^(shared exponent - 24).
uint particle_pack_rgb9e5(float3 rgb)
{
    rgb = clamp(rgb, 0.0f, 65408.0f);
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    // Round up to the next exponent if the largest mantissa would round to 512.
    uint exponent = clamp(asuint(peak * (512.0f / 511.5f)) >> 23u, 111u, 142u) - 111u;
    float scale = asfloat((127u + 24u - exponent) << 23u);
    uint3 m = min(uint3(rgb * scale + 0.5f), 511u);
    return m.x | (m.y << 9u) | (m.z << 18u) | (exponent << 27u);
}

float3 particle_unpack_rgb9e5(uint packed)
{
    uint3 m = uint3(packed, packed >> 9u, packed >> 18u) & 511u;
    return float3(m) * asfloat((127u - 24u + (packed >> 27u)) << 23u);
}

float rng(uint seed)
{
    return float(pcg_hash(seed)) / 4294967295.0;
}

float3 random_direction(uint seed)
{
    float z     = rng(seed) * 2.0 - 1.0;
    float theta = rng(seed * 16807u + 1u) * 6.28318530718;
    float r     = sqrt(max(0.0, 1.0 - z * z));
    return float3(r * cos(theta), r * sin(theta), z);
}

float3 random_in_sphere(uint seed)
{
    float3 dir = random_direction(seed);
    float  t   = pow(rng(seed * 48271u + 3u), 1.0 / 3.0);
    return dir * t;
}

float3 safe_normalize(float3 value, float3 fallback)
{
    float len_sq = dot(value, value);
    if (len_sq <= 0.000001)
    {
        return fallback;
    }

    return value * rsqrt(len_sq);
}

float3 random_in_cone(uint seed, float3 axis, float cone_angle)
{
    axis = safe_normalize(axis, float3(0.0, 1.0, 0.0));

    float cos_angle = cos(saturate(cone_angle / 3.14159265) * 3.14159265);
    float cos_theta = lerp(1.0, cos_angle, rng(seed * 69621u + 5u));
    float sin_theta = sqrt(max(0.0, 1.0 - cos_theta * cos_theta));
    float phi       = rng(seed * 31337u + 11u) * 6.28318530718;

    float3 up      = abs(axis.y) < 0.999 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
    float3 tangent = safe_normalize(cross(up, axis), float3(1.0, 0.0, 0.0));
    float3 bitan   = cross(axis, tangent);

    return safe_normalize(axis * cos_theta + (tangent * cos(phi) + bitan * sin(phi)) * sin_theta, axis);
}

// The wheel vortex and ground rollup are captured at birth and survive
// throttle lift, changes to the source and demotion to billboard rendering.
bool is_tread_smoke(Particle p, uint mode)
{
    return mode <= 1u && p.wake_axis.w > 0.0 && p.birth_effect.z > 0.0;
}

// Leaves (render modes 2 and 5) reuse the smoke wake fields for their rigid body state:
// wake_axis    = plate normal, w > 0.5 while resting
// wake_origin  = angular velocity, w = seconds spent slow in contact
// birth_effect = in-plane tangent, w = fraction of open sky above it (lit leaves have no emissive)
// ground_plane = normal of the surface touched last frame, w = seconds alive (0 = unseeded litter)
bool is_leaf_mode(uint render_mode)
{
    return render_mode == 2u || render_mode == 5u;
}

// A sheet of water or soil thrown by a tyre. One quad carries hundreds of drops or grains.
bool is_spray_mode(uint render_mode)
{
    return render_mode == particle_water_spray || render_mode == particle_dirt_spray;
}

// Grass uses wake_axis and wake_origin for current and previous orientation
// (unit quaternions), birth_effect for angular velocity and a stable shape seed.
// The ballistic ground plane and normal particle lifetime remain available.
float3 clipping_rotate(float4 q, float3 v)
{
    return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v);
}

bool in_view_frustum(float3 position)
{
    float4 clip = mul(float4(position, 1.0), buffer_frame.view_projection);
    if (clip.w <= 0.0)
    {
        return false;
    }

    float2 ndc = clip.xy / clip.w;
    return all(abs(ndc) < 1.05);
}

// height of the topmost static surface over a point, the shelter grid rain uses, off screen roofs included
float cover_height(float3 position)
{
    float cell_size = buffer_frame.rain_occlusion.z;
    if (cell_size <= 0.0)
    {
        return rain_height_exposed;
    }

    return rain_occluder_height(int2(floor(position.xz / cell_size)));
}

static const uint foliage_material_bits = (1u << 11) | (1u << 12) | (1u << 21);
// foliage plus anything that sways in the wind, which is how tree bark and branches are told apart from roofs
static const uint vegetation_material_bits = foliage_material_bits | (1u << 9);

bool under_cover(float3 position)
{
    return position.y < cover_height(position) - 0.25;
}

// The streak the rasterizer draws during one exposure, including camera motion.
static const float rain_exposure_seconds = 1.0 / 60.0;
float3 rain_camera_velocity(float3 velocity)
{
    float3 camera = (buffer_frame.camera_position - buffer_frame.camera_position_previous) / max(buffer_frame.delta_time, 1e-4);
    return velocity - ((buffer_frame.delta_time > 0.0 && length(camera) < 150.0) ? camera : 0.0);
}

#ifdef EMIT

// Use the source crown's albedo atlas, material multiplier and instance tint.
float3 canopy_leaf_color(EmitterParams emitter, uint seed)
{
    MaterialParameters material = material_parameters[emitter.leaf_material];
    float3 color = material.color.rgb;
    if (material.has_texture_albedo())
    {
        uint texture_index = get_material_texture_index(emitter.leaf_material, material_texture_index_albedo);
        // The coarsest mip gives the crown average if the sampled texels are cutouts.
        float3 albedo = material_textures[NonUniformResourceIndex(texture_index)].SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), 0.5, 16).rgb;
        for (uint i = 0; i < 4; ++i)
        {
            float2 uv = float2(rng(seed + 2u * i), rng(seed + 2u * i + 1u));
            float4 sample_color = material_textures[NonUniformResourceIndex(texture_index)].SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), uv, 2);
            if (sample_color.a > 0.6)
            {
                albedo = sample_color.rgb;
                break;
            }
        }
        color *= material.is_albedo_srgb() ? srgb_to_linear(albedo) : albedo;
    }
    if ((material.flags & (1u << 10)) != 0u)
        color *= vegetation_instance_tint(emitter.leaf_instance);
    return saturate(color);
}

[numthreads(256, 1, 1)]
void main_cs(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint emitter_index    = pass_uint(pass_particles::emitter_index) + dispatch_thread_id.y;
    EmitterParams emitter = particle_emitter[emitter_index];
    if (emitter.emitter_count == 0 || emitter.range_count == 0)
    {
        return;
    }

    uint emit_count = emitter.emit_count;
    if (dispatch_thread_id.x >= emit_count)
    {
        return;
    }

    // allocate a slot inside this emitter range
    uint raw_slot;
    InterlockedAdd(particle_counter[emitter_index], 1, raw_slot);
    uint slot = emitter.range_start + (raw_slot % emitter.range_count);
    // A leaf is one persistent body. A birth never replaces a leaf in flight, and a resting
    // leaf only yields its slot when nobody can watch it vanish: outside the view or far away.
    if (is_leaf_mode(emitter.render_mode))
    {
        Particle resident = particle_buffer_a[slot];
        bool alive = resident.owner_id_low == emitter.owner_id_low && resident.owner_id_high == emitter.owner_id_high &&
            resident.emitter_index == emitter_index && resident.lifetime > 0.0;
        bool watched = in_view_frustum(resident.position) && distance(resident.position, get_camera_position()) < 45.0;
        if (alive && (resident.wake_axis.w < 0.5 || watched))
            return;
    }

    // high-entropy seed from frame, thread id, and raw slot
    uint seed = dispatch_thread_id.x * 7919u + emitter.frame * 104729u + raw_slot * 2654435761u;

    // random position within emission sphere
    float3 offset = random_in_sphere(seed) * emitter.radius;
    // Contact-patch smoke starts above the road, not inside a sphere half buried in it.
    if (emitter.rollup_strength > 0.0)
        offset.y = abs(offset.y);
    // rain fills a uniform slab over the camera, a sphere would thin out overhead and at the sides
    if (emitter.rain_occluded != 0u)
    {
        float r     = sqrt(rng(seed + 1301u)) * emitter.radius;
        float theta = rng(seed + 1303u) * 6.28318530718;
        offset      = float3(r * cos(theta), (rng(seed + 1307u) * 2.0 - 1.0) * emitter.radius * 0.45, r * sin(theta));
    }

    if (emitter.leaf_material != 0xffffffffu && emitter.render_mode == 5u)
    {
        // Two independent disk samples give a continuous density falloff from the tree to the road.
        float2 drift = 0.0;
        for (uint i = 0; i < 2; ++i)
        {
            float angle = rng(seed + 1871u + i * 2u) * 6.2831853;
            drift += float2(cos(angle), sin(angle)) * sqrt(rng(seed + 1872u + i * 2u));
        }
        offset = float3(drift.x, 0, drift.y) * (0.5 * emitter.radius);
    }
    else if (emitter.render_mode == 5u && rng(seed + 1889u) >
        1.0 - smoothstep(0.6, 1.0, length(offset.xz) / max(emitter.radius, 0.001))) return;

    // bias the launch upward and blend toward the emitter direction when requested
    float3 dir_random = random_direction(seed + 277803737u);
    dir_random.y      = abs(dir_random.y) * 0.7 + 0.3;
    dir_random        = safe_normalize(dir_random, float3(0.0, 1.0, 0.0));

    float3 dir_cone = random_in_cone(seed + 97127u, emitter.emission_direction, emitter.emission_cone_angle);
    float3 dir      = safe_normalize(lerp(dir_random, dir_cone, saturate(emitter.directional_blend)), dir_random);

    // per-particle jitter so no two puffs share size, lifetime or speed, this breaks up the uniform blob look
    float r_size  = 0.6 + 0.8 * rng(seed + 9001u);
    float r_life  = 0.7 + 0.6 * rng(seed + 33u);
    float r_speed = 0.5 + 1.0 * rng(seed + 7u);
    if (emitter.render_mode == particle_water_jet)
    {
        // A pressurised stream leaves a flat nozzle at nearly uniform
        // speed. Keep a coherent core inside the wider cone of spray.
        offset.y = 0.0;
        r_speed = lerp(0.92, 1.08, rng(seed + 7u));
        r_life = 1.0;
        float spread = rng(seed + 8191u);
        dir = safe_normalize(lerp(emitter.emission_direction, dir, 0.1 + 0.9 * spread * spread), dir);
    }

    Particle p = (Particle)0;
    // Distribute births over this frame's travelled segment instead of leaving
    // disconnected clusters at the current position of a fast-moving emitter.
    p.position     = emitter.position + offset - emitter.emitter_velocity * emitter.delta_time * rng(seed + 47u);
    // leaves come down from the open sky, a birth under a roof is a leaf falling out of the ceiling
    if (is_leaf_mode(emitter.render_mode))
    {
        // the shelter grid takes tree colliders for roofs, it only decides when the canopy cannot be looked through
        bool traced = false;
    #ifdef RAY_TRACING_ENABLED
        traced = emitter.collision_traced != 0u;
    #endif
        if (!traced && under_cover(p.position))
            return;
    #ifdef RAY_TRACING_ENABLED
        if (traced)
        {
            // a canopy is where leaves come from, so swaying vegetation is looked through and only a roof blocks the birth
            RayDesc ray;
            ray.Origin    = p.position;
            ray.Direction = float3(0, 1, 0);
            ray.TMin      = 0.001;
            ray.TMax      = 60.0;
            // a crown stacks many leaf cards, too few hops reads a dense canopy as a roof
            for (uint hop = 0u; hop < 16u; hop++)
            {
                RayQuery<RAY_FLAG_CULL_NON_OPAQUE> query;
                query.TraceRayInline(tlas, RAY_FLAG_NONE, 0xFF, ray);
                while (query.Proceed()) {}
                if (query.CommittedStatus() == COMMITTED_NOTHING)
                    break;

                uint flags = material_parameters[geometry_infos[query.CommittedInstanceIndex()].material_index].flags;
                if ((flags & vegetation_material_bits) == 0u || hop == 15u)
                    return;

                ray.TMin = query.CommittedRayT() + 0.05;
            }
        }
    #endif
    }
    p.lifetime     = emitter.lifetime * r_life;
    p.velocity     = dir * emitter.start_speed * r_speed + emitter.emitter_velocity * emitter.velocity_inheritance;
    p.previous_position = p.position;
    p.previous_size = emitter.start_size * r_size;
    p.ground_plane = emitter.ground_plane;
    p.max_lifetime = p.lifetime;
    p.color         = emitter.start_color;
    p.size          = emitter.start_size * r_size;
    p.emitter_index = emitter_index;
    // Small bursts below the injection threshold and parcels born outside the box
    // have no corresponding density in it. They must stay visible on entering it.
    p.fluid_deposited = emitter.fluid_tracer != 0u && fluid_weight(p.position) > 0.0 ? 1u : 0u;
    p.owner_id_low = emitter.owner_id_low;
    p.owner_id_high = emitter.owner_id_high;
    p.start_size    = emitter.start_size * r_size;
    p.end_size      = emitter.end_size * r_size;
    p.birth_color  = emitter.start_color;
    p.end_rgb9e5   = particle_pack_rgb9e5(emitter.end_color.rgb);
    p.wake_origin  = float4(emitter.position, max(emitter.wake_strength, emitter.rollup_strength * 3.0));
    float3 travel  = float3(emitter.emitter_velocity.x, 0.0, emitter.emitter_velocity.z);
    float3 forward = safe_normalize(cross(emitter.vortex_axis, float3(0, 1, 0)), float3(0, 0, 1));
    p.wake_axis    = float4(length(travel) > 2.0 ? normalize(travel) : forward, emitter.vortex_radius);
    p.birth_effect = float4(emitter.thermal_strength, emitter.thermal_decay, emitter.rollup_strength, emitter.emissive_strength);
    if (emitter.render_mode == particle_grass_clipping)
    {
        float angle = rng(seed + 193u) * 3.14159265;
        p.wake_axis = float4(random_direction(seed + 527u) * sin(angle), cos(angle));
        p.wake_origin = p.wake_axis;
        float spin = min(35.0, 6.0 + 0.8 * length(p.velocity) + 12.0 * rng(seed + 461u));
        p.birth_effect = float4(random_direction(seed + 823u) * spin, rng(seed + 985u));
    }
    else if (is_leaf_mode(emitter.render_mode))
    {
        float3 normal  = random_direction(seed + 523u);
        float3 tangent = safe_normalize(cross(normal, random_direction(seed + 811u)), safe_normalize(cross(normal, float3(0, 1, 0)), float3(1, 0, 0)));
        p.wake_axis    = float4(normal, 0.0);
        p.wake_origin  = float4(random_direction(seed + 997u) * (1.0 + 3.0 * rng(seed + 1009u)), 0.0);
        p.birth_effect = float4(tangent, 1.0);
        p.ground_plane = float4(0.0, 0.0, 0.0, emitter.render_mode == 5u ? 0.0 : 0.0001);
        // Ground litter is already weathered. Use the effect's dry pigment
        // range even when a live canopy supplied the spawn position.
        if (emitter.render_mode == 5u)
            p.birth_color.rgb = lerp(emitter.start_color.rgb, emitter.end_color.rgb, rng(seed + 947u));
        else if (emitter.leaf_material != 0xffffffffu)
            p.birth_color.rgb = canopy_leaf_color(emitter, seed + 941u);
        else
        {
            p.birth_color.rgb  = lerp(p.birth_color.rgb, emitter.end_color.rgb, rng(seed + 947u) * 0.7);
            p.birth_color.rgb *= lerp(float3(0.42, 0.55, 0.30), float3(1.18, 0.95, 0.66), rng(seed + 941u));
        }
        p.color = p.birth_color;
    }

    particle_buffer_a[slot] = p;
}

#elif defined(SIMULATE)

// Segment against a centred box, using its three axes and their cross products
// with the segment. A stationary drop or motion parallel to a panel needs no special case.
bool particle_segment_hits_box(float3 head, float3 travel, float3 extent)
{
    float3 half_step = travel * 0.5;
    float3 center    = head - half_step;
    float3 span      = abs(half_step);
    if (any(abs(center) > extent + span))
        return false;
    return all(abs(cross(center, half_step)) <= extent.yzx * span.zxy + extent.zxy * span.yzx);
}

// The velocity grid excludes solids, but a tracer can coast into one when
// a bumper moves several cells per tick. Sweep in the chassis frame and
// preserve tangential motion so the displaced gas flows round the panel.
void deflect_vehicle_smoke(inout Particle p, inout float3 next, float dt)
{
    [loop]
    for (uint i = 0; i < pass_uint(pass_particles_fluid::body_count); ++i)
    {
        ParticleFluidRecord body = particle_fluid_scene[fluid_body_offset + i * 2u];
        float3 relative = next - body.a.xyz;
        if (dot(relative, relative) > 64.0f)
            continue;

        ParticleFluidRecord motion = particle_fluid_scene[fluid_body_offset + i * 2u + 1u];
        float3 wall = motion.a.xyz + cross(motion.b.xyz, next - motion.c.xyz);
        float3x3 axes = float3x3(body.b.xyz, body.c.xyz, body.d.xyz);
        float3 local = mul(axes, relative);
        float3 extent = float3(body.b.w, body.c.w, body.d.w);
        // The wheel cylinders and arches own the outer corners below the sill.
        if (local.y < 0.12f * extent.y && abs(local.z) > extent.z * 0.4f)
            extent.x *= 0.55f;
        float3 travel = mul(axes, next - p.position - wall * dt);
        float3 start = local - travel;
        if (!particle_segment_hits_box(start, travel, extent))
            continue;

        float3 face = abs(start) - extent;
        float3 entry = (face / max(abs(travel), 0.0001f));
        if (all(face < 0.0f))
            entry = face;
        uint axis = entry.x > entry.y ? 0u : 1u;
        if (entry.z > entry[axis])
            axis = 2u;

        float side = start[axis] >= 0.0f ? 1.0f : -1.0f;
        float3 normal = axes[axis] * side;
        float intrusion = extent[axis] - side * local[axis];
        if (intrusion > 0.0f)
        {
            next += normal * (intrusion + 0.015f);
            p.velocity -= normal * min(dot(p.velocity - wall, normal), 0.0f);
        }
    }
}

// Static roof heights cannot stop drops crossing the glass of a moving car.
// Sweep in each chassis's own frame so fast cars cannot pass through a drop in one tick.
bool rain_hits_vehicle(float3 position, float3 velocity, float dt, float radius, out bool hide_streak)
{
    hide_streak = false;
    float3 streak = rain_camera_velocity(velocity) * rain_exposure_seconds;
    [loop]
    for (uint i = 0; i < pass_uint(pass_particles_fluid::body_count); ++i)
    {
        ParticleFluidRecord box = particle_fluid_scene[fluid_body_offset + i * 2u];
        ParticleFluidRecord motion = particle_fluid_scene[fluid_body_offset + i * 2u + 1u];
        float3x3 axes = float3x3(box.b.xyz, box.c.xyz, box.d.xyz);
        float3 local = mul(axes, position - box.a.xyz);
        float3 extent = float3(box.b.w, box.c.w, box.d.w) + radius;
        float3 body_velocity = motion.a.xyz + cross(motion.b.xyz, position - motion.c.xyz);
        float3 travel = mul(axes, (velocity - body_velocity) * dt);
        if (particle_segment_hits_box(local, travel, extent))
            return true;

        // The camera can sweep a visible trail farther than the drop actually
        // travelled. Suppress that exposure only, leaving the physical drop alive.
        if (particle_segment_hits_box(local, mul(axes, streak), extent))
            hide_streak = true;
    }
    return false;
}

static const float collision_restitution = 0.3;  // velocity retained after bounce
static const float collision_offset      = 0.05; // push off surface, must exceed depth buffer precision to prevent re-triggering

// diameter gained per metre travelled through still air, the entrainment hypothesis for a turbulent jet
// puts this near a fifth for the radius of a real plume, this is well under that because a particle here
// is one parcel of a plume rather than the whole thing and the authored ramp still carries the envelope
static const float entrainment_rate      = 0.06;
// diameter gained per second once a parcel has stalled, real smoke keeps spreading by turbulent
// diffusion after it has given up its momentum, and that slow thinning is what dissipates a trail
static const float entrainment_diffusion = 0.12;
// how quickly smoke inside the fluid grid takes up the velocity of the air around it, per second
static const float fluid_tracer_rate       = 14.0;
// the share of the curl noise a tracer keeps, the grid supplies every eddy larger than its cells
static const float fluid_tracer_turbulence = 0.35;

// curl noise
//
// the field this replaced was a single frequency triple of sines and cosines, and its divergence is not
// zero, so wherever it was positive a parcel was pulled apart and wherever it was negative it was
// squeezed, which inflates a puff into a smooth ball no matter how strong the field is. the curl of a
// vector potential is divergence free by construction, so it can only shear, fold and stretch a parcel
// and never change its volume, and that is what tears a plume into filaments instead of lumps.
//
// three octaves, because turbulence has texture at every scale and one swirl frequency reads as a
// pattern. the amplitude falls as the cube root of the length scale across the inertial range, so each
// octave that halves the eddy size carries about four fifths of the velocity of the one below it.
static const uint  curl_octaves      = 3u;
static const float curl_frequency    = 0.55; // coarsest eddy is a little under two metres across
static const float curl_falloff      = 0.79; // two to the minus one third
static const float curl_drift_speed  = 0.42;

// each octave drifts in its own direction, a single shared direction slides the whole field past the
// smoke like a projected texture and the eye reads the slide rather than the swirl
static const float3 curl_drift[3] =
{
    float3( 0.31, -0.62,  0.19),
    float3(-0.47,  0.28, -0.55),
    float3( 0.22,  0.51,  0.44)
};

float curl_hash(float3 p)
{
    p = frac(p * 0.3183099 + 0.1);
    p *= 17.0;
    return frac(p.x * p.y * p.z * (p.x + p.y + p.z));
}

float curl_value_noise(float3 p)
{
    float3 i = floor(p);
    float3 f = frac(p);
    f = f * f * (3.0 - 2.0 * f);

    float2 a = float2(0.0, 1.0);
    return lerp(lerp(lerp(curl_hash(i + a.xxx), curl_hash(i + a.yxx), f.x),
                     lerp(curl_hash(i + a.xyx), curl_hash(i + a.yyx), f.x), f.y),
                lerp(lerp(curl_hash(i + a.xxy), curl_hash(i + a.yxy), f.x),
                     lerp(curl_hash(i + a.xyy), curl_hash(i + a.yyy), f.x), f.y), f.z);
}

// three scalar fields offset far enough apart on the lattice that they share no features, together they
// are the vector potential the curl is taken of
float3 curl_potential(float3 p)
{
    return float3(curl_value_noise(p),
                  curl_value_noise(p + float3( 71.3, 19.7,  43.1)),
                  curl_value_noise(p + float3(-37.9, 61.5, -11.3)));
}

// central differences, the discrete curl of a discrete potential is divergence free on the same stencil,
// so the property that matters survives the finite difference
float3 curl_noise(float3 p)
{
    const float e = 0.35; // in cells, wide enough that the hash lattice does not alias through

    float3 px0 = curl_potential(p - float3(e, 0.0, 0.0));
    float3 px1 = curl_potential(p + float3(e, 0.0, 0.0));
    float3 py0 = curl_potential(p - float3(0.0, e, 0.0));
    float3 py1 = curl_potential(p + float3(0.0, e, 0.0));
    float3 pz0 = curl_potential(p - float3(0.0, 0.0, e));
    float3 pz1 = curl_potential(p + float3(0.0, 0.0, e));

    float inv = 1.0 / (2.0 * e);

    return float3((py1.z - py0.z) - (pz1.y - pz0.y),
                  (pz1.x - pz0.x) - (px1.z - px0.z),
                  (px1.y - px0.y) - (py1.x - py0.x)) * inv;
}

// a parcel cannot be advected by structure finer than itself, it only gets sheared inside, so the fine
// octaves fade out as a puff entrains air and grows, which is why a young wisp boils and an old billow
// only drifts on the coarse eddies
float3 curl_turbulence(float3 position, float size, float time)
{
    float3 sum  = 0.0;
    float  freq = curl_frequency;
    float  amp  = 1.0;

    [unroll]
    for (uint i = 0u; i < curl_octaves; i++)
    {
        float eddy   = 1.0 / freq;
        float cutoff = saturate(eddy / max(size, 0.001) - 0.5);
        if (cutoff > 0.0)
        {
            sum += curl_noise(position * freq + curl_drift[i] * time * curl_drift_speed) * amp * cutoff;
        }

        freq *= 2.0;
        amp  *= curl_falloff;
    }

    return sum;
}

void apply_depth_collision(inout Particle p, inout float3 new_pos, EmitterParams emitter)
{
    float4 clip_new = mul(float4(new_pos, 1.0), buffer_frame.view_projection);
    if (clip_new.w <= 0.0)
    {
        return;
    }

    float3 ndc_new = clip_new.xyz / clip_new.w;
    float2 uv_new  = ndc_new.xy * float2(0.5, -0.5) + 0.5;
    if (uv_new.x <= 0.0 || uv_new.x >= 1.0 || uv_new.y <= 0.0 || uv_new.y >= 1.0)
    {
        return;
    }

    int2 pixel = int2(uv_new * get_render_resolution_active());
    float scene_depth_raw = tex_depth.Load(int3(pixel, 0)).r;
    if (scene_depth_raw <= 0.0)
    {
        return;
    }
    // Screen velocity includes camera motion. It cannot identify moving geometry:
    // rejecting it disables road collision from a moving chase camera.

    float linear_particle = linearize_depth(ndc_new.z);
    float linear_scene    = linearize_depth(scene_depth_raw);
    float penetration     = linear_particle - linear_scene;
    bool smoke = emitter.render_mode == 1u;
    float surface_band = smoke ? clamp(p.size * 0.25, 0.04, 0.16) : max(p.size * 0.75, 0.18);
    float collision_thickness = length(p.velocity) * emitter.delta_time + surface_band + 0.35;
    if (penetration <= -surface_band || penetration >= collision_thickness)
    {
        return;
    }

    float3 surface_normal = get_normal(pixel);
    float normal_length   = length(surface_normal);
    if (normal_length <= 0.1)
    {
        return;
    }

    surface_normal /= normal_length;
    float3 surface_pos = get_position(scene_depth_raw, uv_new);
    float influence = saturate((surface_band - abs(penetration)) / max(surface_band, 0.001));
    influence *= influence;

    if (penetration > 0.0)
    {
        float into_surface = dot(p.velocity, surface_normal);
        if (into_surface < 0.0)
        {
            p.velocity -= surface_normal * into_surface * (smoke ? 1.0 : 1.0 + collision_restitution);
        }

        new_pos = surface_pos + surface_normal * (collision_offset + (smoke ? surface_band : p.size * 0.35));
    }
    else
    {
        float into_surface = dot(p.velocity, surface_normal);
        if (into_surface < 0.0)
        {
            p.velocity -= surface_normal * into_surface * influence;
        }

        p.velocity += surface_normal * influence * emitter.turbulence_strength * 0.65 * emitter.delta_time;
        new_pos += surface_normal * influence * surface_band * 0.35 * emitter.delta_time;
    }
}

#ifdef RAY_TRACING_ENABLED

// six axis probes, a surface found along any of them pushes back the other way
static const float3 collision_probe[6] =
{
    float3( 1.0,  0.0,  0.0), float3(-1.0,  0.0,  0.0),
    float3( 0.0,  1.0,  0.0), float3( 0.0, -1.0,  0.0),
    float3( 0.0,  0.0,  1.0), float3( 0.0,  0.0, -1.0)
};

float trace_surface_distance(float3 origin, float3 direction, float max_distance)
{
    RayDesc ray;
    ray.Origin    = origin;
    ray.Direction = direction;
    ray.TMin      = 0.001;
    ray.TMax      = max(max_distance, 0.002);

    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    query.TraceRayInline(tlas, RAY_FLAG_NONE, 0x11, ray);
    query.Proceed();

    return query.CommittedStatus() == COMMITTED_NOTHING ? -1.0 : query.CommittedRayT();
}

// an inline ray query returns a hit distance but no surface normal, that needs vertex data and a hit
// shader, so the normal is recovered from the probe set instead, each probe that lands close pushes back
// along its own direction and the sum behaves like the gradient of a distance field, which also picks a
// sensible direction in a corner where any single ray would just choose one of the two walls
void apply_traced_collision(inout Particle p, inout float3 new_pos, EmitterParams emitter)
{
    float dt     = emitter.delta_time;
    float radius = emitter.render_mode == 1u ? clamp(p.size * 0.25, 0.04, 0.16) : max(p.size * 0.5, 0.05);
    float travel = distance(new_pos, p.position);

    // the reach covers this frame's travel as well as the particle itself, so a fast puff cannot tunnel
    // through a thin wall between two frames the way a position only test does
    float reach = radius + travel + 0.06;

    float3 push    = 0.0;
    float  nearest = reach;
    uint   hits    = 0u;
    bool   pinched = false;

    [unroll]
    for (uint a = 0u; a < 3u; a++)
    {
        float3 dir_pos = collision_probe[a * 2u + 0u];
        float3 dir_neg = collision_probe[a * 2u + 1u];
        float  d_pos   = trace_surface_distance(p.position, dir_pos, reach);
        float  d_neg   = trace_surface_distance(p.position, dir_neg, reach);

        // geometry on both sides of one axis and closer than the particle is a gap it does not fit
        // through, an exhaust recess is exactly that, and pushing out of one wall only drives it into
        // the other so it sits in the pipe jittering instead of leaving
        if (d_pos >= 0.0 && d_neg >= 0.0 && min(d_pos, d_neg) < radius)
        {
            pinched = true;
        }

        if (d_pos >= 0.0)
        {
            float w = 1.0 - saturate(d_pos / reach);
            push   -= dir_pos * w * w;
            nearest = min(nearest, d_pos);
            hits++;
        }

        if (d_neg >= 0.0)
        {
            float w = 1.0 - saturate(d_neg / reach);
            push   -= dir_neg * w * w;
            nearest = min(nearest, d_neg);
            hits++;
        }
    }

    // enclosed on nearly every side, so there is no direction left to resolve towards, let it travel and
    // sort itself out once it is clear rather than pinning it here
    if (pinched || hits >= 5u || length(push) <= 0.0001)
    {
        return;
    }

    float3 normal   = normalize(push);
    float clearance = nearest - radius;
    float proximity = 1.0 - saturate(clearance / max(reach - radius, 0.001));

    // smoke does not bounce off a wall, it flows along it, so the part of the velocity heading into the
    // surface is removed rather than reflected, a bounce is right for a spark and wrong for a gas
    float into_surface = dot(p.velocity, normal);
    if (into_surface < 0.0)
    {
        p.velocity -= normal * into_surface * proximity;
    }

    // displaced air has nowhere left to go but along the surface, this is the wall jet that spreads
    // burnout smoke outward across the tarmac instead of letting it stack up against it
    float3 tangent    = p.velocity - normal * dot(p.velocity, normal);
    float tangent_len = length(tangent);
    if (tangent_len > 0.001)
    {
        p.velocity += (tangent / tangent_len) * proximity * emitter.rollup_strength * dt;
    }

    new_pos = p.position + p.velocity * dt;

    // hard contact, a particle never ends a frame inside geometry
    if (clearance < 0.0)
    {
        new_pos += normal * (collision_offset - clearance);
    }
}

#endif

static const uint leaf_probe_unknown = 0u; // off screen, occluded or foliage, the depth buffer cannot tell
static const uint leaf_probe_free    = 1u; // visibly in front of the surface behind it
static const uint leaf_probe_contact = 2u; // touching or slightly through the visible surface
// The visible surface at the leaf's pixel decides everything the depth buffer can know: a leaf
// in front of it is in open air, a leaf slightly behind it has passed into it, and a leaf deep
// behind it is merely occluded. Foliage cards are skipped when the ray traced fallback can see
// the solid ground under them, otherwise a leaf born inside a canopy would perch on its cards.
uint leaf_depth_probe(float3 position, float reach, bool skip_foliage, out float3 surface_point, out float3 surface_normal, out float height)
{
    surface_point  = position;
    surface_normal = float3(0, 1, 0);
    height         = 0.0;

    float4 clip = mul(float4(position, 1.0), buffer_frame.view_projection);
    if (clip.w <= 0.0)
    {
        return leaf_probe_unknown;
    }

    float3 ndc = clip.xyz / clip.w;
    float2 uv  = ndc.xy * float2(0.5, -0.5) + 0.5;
    if (any(uv <= 0.0) || any(uv >= 1.0))
    {
        return leaf_probe_unknown;
    }

    int2 pixel  = int2(uv * get_render_resolution_active());
    float depth = tex_depth.Load(int3(pixel, 0)).r;
    if (depth <= 0.0)
    {
        return leaf_probe_free;
    }

    uint2 texel         = gbuffer_texel(uint2(max(pixel, 0)));
    uint normal_packed  = tex_normal[texel].x;
    float3 normal       = gbuffer_unpack_normal(normal_packed);
    float normal_length = length(normal);
    if (normal_length <= 0.1)
    {
        return leaf_probe_unknown;
    }

    if (skip_foliage && (material_parameters[gbuffer_unpack_material_index(normal_packed, tex_material[texel])].flags & foliage_material_bits) != 0u)
    {
        return leaf_probe_unknown;
    }

    surface_normal = normal / normal_length;
    float3 visible = get_position(depth, uv);
    height         = dot(position - visible, surface_normal);
    float gap      = linearize_depth(ndc.z) - linearize_depth(depth);
    float band     = 0.03 + 0.002 * clip.w;
    if (gap <= 0.0)
    {
        if (height > band)
        {
            return leaf_probe_free;
        }
    }
    else if (gap > reach + band || height > band)
    {
        return leaf_probe_unknown;
    }

    surface_point = position - surface_normal * height;
    return leaf_probe_contact;
}

// Swept ray against solid triangles, used where the depth buffer has no answer.
bool leaf_trace_contact(float3 previous, float3 next, EmitterParams emitter, out float3 contact_position, out float3 normal, bool through_vegetation = false)
{
    contact_position = next;
    normal = float3(0, 1, 0);
#ifdef RAY_TRACING_ENABLED
    if (emitter.collision_traced != 0u)
    {
        float3 travel = next - previous;
        float distance = length(travel);
        if (distance < 0.00001) return false;
        RayDesc ray;
        ray.Origin = previous;
        ray.Direction = travel / distance;
        ray.TMin = 0.001;
        ray.TMax = distance + 0.012;
        // Ignore foliage cards and grass; land on the actual road, sidewalk,
        // terrain or other solid triangle, including surfaces behind the camera.
        RayQuery<RAY_FLAG_CULL_NON_OPAQUE> query;
        query.TraceRayInline(tlas, RAY_FLAG_NONE, 0x59, ray);
        while (query.Proceed()) {}
        // the carpet lies on the ground under a tree, not on the branches the ray crosses on the way down
        for (uint hop = 0u; through_vegetation && hop < 4u && query.CommittedStatus() != COMMITTED_NOTHING; hop++)
        {
            if ((material_parameters[geometry_infos[query.CommittedInstanceIndex()].material_index].flags & vegetation_material_bits) == 0u)
                break;

            ray.TMin = query.CommittedRayT() + 0.05;
            query.TraceRayInline(tlas, RAY_FLAG_NONE, 0x59, ray);
            while (query.Proceed()) {}
        }
        if (query.CommittedStatus() == COMMITTED_NOTHING) return false;
        GeometryInfo geo = geometry_infos[query.CommittedInstanceIndex()];
        uint base = geo.index_offset + RT_COMMITTED_PRIMITIVE(query) * 3u;
        float3 a = load_pulled_vertex(geo.vertex_offset + geometry_indices[base]).position;
        float3 b = load_pulled_vertex(geo.vertex_offset + geometry_indices[base + 1u]).position;
        float3 c = load_pulled_vertex(geo.vertex_offset + geometry_indices[base + 2u]).position;
        float3x3 transform = float3x3(geo.object_to_world_0.xyz, geo.object_to_world_1.xyz, geo.object_to_world_2.xyz);
        normal = safe_normalize(cross(mul(b - a, transform), mul(c - a, transform)), float3(0, 1, 0));
        if (dot(normal, ray.Direction) > 0) normal = -normal;
        contact_position = previous + ray.Direction * query.CommittedRayT();
        return true;
    }
#endif
    return false;
}

void apply_moving_emitter_push(inout Particle p, EmitterParams emitter)
{
    float speed = length(emitter.emitter_velocity);
    if (speed < 3.0)
    {
        return;
    }

    float3 wake_dir = emitter.emitter_velocity / speed;
    float3 wake_center = emitter.position + wake_dir * 0.35;
    float3 rel = p.position - wake_center;
    float axial = dot(rel, wake_dir);
    if (axial < -2.2 || axial > 1.8)
    {
        return;
    }

    float3 radial = rel - wake_dir * axial;
    radial.y *= 0.65;
    float radial_len = length(radial);
    float push_radius = 1.25 + saturate(speed / 45.0) * 0.55;
    if (radial_len >= push_radius)
    {
        return;
    }

    float3 push_dir = safe_normalize(radial + float3(0.0, 0.12, 0.0), float3(0.0, 1.0, 0.0));
    float radial_t = saturate(1.0 - radial_len / push_radius);
    float axial_t = 1.0 - saturate(abs(axial) / 2.2);
    float strength = radial_t * radial_t * axial_t * saturate(speed / 28.0);
    float age_t = 1.0 - saturate(p.lifetime / max(p.max_lifetime, 0.0001));
    strength *= saturate(age_t * 3.0);

    float push = strength * (2.4 + speed * 0.045) * emitter.delta_time;
    p.velocity += push_dir * push;
    p.velocity -= wake_dir * dot(p.velocity, wake_dir) * strength * 0.04 * emitter.delta_time;
}

// height of the shear layer where the wall jet meets the still air above it
static const float rollup_layer_height = 0.55;
// how far downstream the shoulder vortices stay coherent
static const float wake_pair_length    = 4.0;

// smoking tire aerodynamics
//
// four mechanisms carry the look in real footage. the tread injects the smoke as a wall jet running
// backwards along the tarmac at a fraction of the slip speed. that jet decelerates into the still air
// above it and the shear layer between them rolls up, which is what stands the plume on end behind the
// tire. the smoke gasses off rubber near three hundred degrees so it climbs on its own. and once the
// car is moving the tread shoulders shed a counter rotating pair with streamwise axes that drags the
// wake outboard and lifts it.
//
// the tread also drags a boundary layer around itself by no slip, but that layer is thin and the
// tarmac blocks the bottom of the loop while separation kills it over the crown, so it is confined to
// the rear lower quadrant rather than being a free orbit around the axle
float3 apply_tire_aerodynamics(inout Particle p, EmitterParams emitter, float age_seconds, float3 air_velocity, float3 wind_velocity)
{
    if (emitter.vortex_strength == 0.0 &&
        p.birth_effect.z <= 0.0 &&
        p.birth_effect.x <= 0.0 &&
        p.wake_origin.w <= 0.0)
    {
        return 0.0;
    }

    float dt = emitter.delta_time;

    // the emitter lives in the contact patch, so its own height is the tarmac datum
    float  height     = max(p.position.y - p.wake_origin.y, 0.0);
    float3 axis       = safe_normalize(emitter.vortex_axis, float3(1.0, 0.0, 0.0));
    // Only jet momentum relative to the air can turn upward at the road.
    float3 horizontal = (p.velocity - air_velocity) * float3(1, 0, 1);
    float  jet_speed  = length(horizontal);
    float  tire_radius = emitter.vortex_radius;

    // tread boundary layer
    if (emitter.vortex_strength != 0.0 && tire_radius > 0.0)
    {
        float3 rel    = p.position - emitter.vortex_center;
        float  along  = dot(rel, axis);
        float3 radial = rel - axis * along;
        float  r      = length(radial);
        if (r > 0.0001)
        {
            // no slip carries air around the tread, the layer is thin so it decays off the surface
            float radial_fade = r <= tire_radius ? 1.0 : exp(-(r - tire_radius) / (tire_radius * 0.6));

            // the swirl is only as wide as the tread
            float axial_fade = saturate(1.0 - abs(along) / (tire_radius * 1.5));

            // without the crown clamp the circulation carries smoke forward over the top of the wheel,
            // which never happens because the flow has separated long before it gets there
            float crown_fade = saturate(1.0 - rel.y / tire_radius);

            float3 tangential = cross(axis, radial) / r;
            p.velocity += tangential * emitter.vortex_strength * radial_fade * axial_fade * crown_fade * dt;
        }
    }

    // shear rollup, emergent, this is the curl and it needs no hand placed vortex
    if (p.birth_effect.z > 0.0 && jet_speed > 0.001)
    {
        float ground_prox = saturate(1.0 - height / rollup_layer_height) * (1.0 - smoothstep(0.20, 1.10, age_seconds));
        float lift        = jet_speed * ground_prox * p.birth_effect.z;
        p.velocity.y += lift * dt;

        // the rise is bought with jet momentum, the sheet stalls as it stands up
        p.velocity -= horizontal * (1.0 - exp(-p.birth_effect.z * ground_prox * 0.35 * dt));

        // a wall jet cannot go down, so it fans sideways, and which way is decided by the side of the
        // tread the parcel already sits on
        float3 shed_axis = safe_normalize(cross(float3(0, 1, 0), p.wake_axis.xyz), axis);
        float side = dot(p.position - p.wake_origin.xyz, shed_axis) >= 0.0 ? 1.0 : -1.0;
        p.velocity += shed_axis * side * lift * 0.45 * dt;
    }

    // thermal, strong at birth then fading as cold air mixes in, the climb it already banked carries on
    if (p.birth_effect.x > 0.0)
    {
        // Cooling uses seconds, not a fraction of the authored lifetime. Mixing cools
        // large billows faster; a long-lived trail must not remain a hot chimney.
        float mixed = sqrt(saturate(p.start_size / max(p.size, 0.001)));
        p.velocity.y += p.birth_effect.x * exp(-age_seconds * p.birth_effect.y) * mixed * dt;
    }

    if (p.wake_origin.w <= 0.0 || p.wake_axis.w <= 0.0)
    {
        return 0.0;
    }

    // Superpose BOTH Lamb-Oseen cores. Selecting only the nearest core creates a
    // discontinuity across the tread centre. The finite core has no singularity.
    // Anchor the shed wake at birth so it survives lift-off and steering changes.
    float3 travel = p.wake_axis.xyz;
    float3 across = safe_normalize(cross(float3(0, 1, 0), travel), float3(1, 0, 0));
    float radius = p.wake_axis.w;
    float3 origin = p.wake_origin.xyz + wind_velocity * age_seconds * 0.5;
    float core_radius_sq = radius * radius * 0.30 + age_seconds * 0.045;
    float fade = exp(-age_seconds * 0.65);
    float3 flow = 0.0;
    [unroll] for (uint i = 0; i < 2; i++)
    {
        float side = i == 0 ? -1.0 : 1.0;
        float3 core = origin + across * side * (radius * 0.65 + age_seconds * 0.12)
            + float3(0, radius * 0.65 + age_seconds * 0.18, 0);
        float3 rel = p.position - core;
        float axial = dot(rel, travel);
        float3 radial = rel - travel * axial;
        float r2 = dot(radial, radial);
        float profile = (1.0 - exp(-r2 / core_radius_sq)) / max(r2, 0.0001);
        float envelope = exp(-axial * axial / (wake_pair_length * wake_pair_length));
        flow += cross(travel * side, radial) * profile * p.wake_origin.w * radius * 0.45 * fade * envelope;
    }
    return flow;
}

// Counter-rotating streamwise vortices shed behind moving bodies. Samples stay
// in world space, overlap smoothly, and lose circulation as the wake ages.
float3 body_wake_velocity(float3 position, EmitterParams emitter)
{
    if (emitter.rain_occluded != 0u) return 0;
    float3 flow = 0;
    float weights = 0;
    float strongest = 0;
    [loop] for (uint i = 0; i < 64; ++i)
    {
        ParticleWakeSample wake = particle_wake[i];
        float4 center = wake.center_strength;
        if (center.w <= 0) break; // CPU packs active samples contiguously
        float4 axis = wake.axis_length;
        float4 shape = wake.shape;
        float3 delta = position - center.xyz;
        float along = dot(delta, axis.xyz);
        float radius = shape.y + shape.z * 0.55;
        if (abs(along) > axis.w || abs(delta.y) > radius * 1.8) continue;
        float3 right = cross(float3(0, 1, 0), axis.xyz);
        float across = dot(delta, right);
        if (abs(across) > shape.x + radius * 1.8) continue;
        float envelope = 1.0 - smoothstep(0.25, 1.0, abs(along) / axis.w);
        envelope *= 1.0 - smoothstep(0.6, 1.8, abs(delta.y) / radius);
        envelope *= 1.0 - smoothstep(shape.x, shape.x + radius * 1.8, abs(across));
        float decay = pow(saturate(1.0 - shape.z / 1.8), 1.5);
        float strength = center.w * decay;
        float3 swirl = 0;
        [unroll] for (int side = -1; side <= 1; side += 2)
        {
            float3 radial = right * (across - side * shape.x) + float3(0, delta.y, 0);
            float r2 = dot(radial, radial) / (radius * radius);
            // Finite core: the pair lifts between vortices and rolls outward above.
            swirl -= side * cross(axis.xyz, radial) / radius * exp(-r2);
        }
        float3 local_flow = axis.xyz * 0.65 + swirl * 1.5 + float3(0, 0.32, 0);
        flow += local_flow * strength * envelope;
        weights += envelope;
        strongest = max(strongest, envelope);
    }
    // Overlapping trail samples must not multiply one car's energy.
    return flow * strongest / max(weights, 0.001);
}

static const float leaf_contact_offset = 0.01; // resting height of the blade above its support
static const float leaf_settle_speed   = 0.12; // below this a leaf in contact counts as stopped
static const float leaf_settle_time    = 0.35; // seconds stopped before it goes to sleep

// Slow gusts over a still mean wind, so a few resting leaves skitter instead of all or none.
float leaf_gust(float3 position, float time)
{
    return 0.5 + 1.5 * pow(curl_value_noise(position * 0.06 + float3(time * 0.35, time * 0.05, time * 0.2)), 3.0);
}

void write_dead(inout Particle p, uint index)
{
    p.lifetime = 0.0;
    particle_buffer_a[index] = p;
}

// How much open sky a leaf sees, so one blown under a roof is not lit like one on the open road.
// Two rays every eighth frame, filtered over time, is enough for a value that changes this slowly.
bool update_leaf_sky(inout Particle p, uint index, EmitterParams emitter)
{
    if (((emitter.frame + index) & 7u) != 0u)
    {
        return false;
    }

    // without ray tracing the shelter grid still knows whether a roof is overhead
    if (emitter.collision_traced == 0u)
    {
        p.birth_effect.w = lerp(p.birth_effect.w, under_cover(p.position) ? 0.15 : 1.0, 0.2);
        return true;
    }

#ifdef RAY_TRACING_ENABLED
    float3 up   = dot(p.ground_plane.xyz, p.ground_plane.xyz) > 0.5 ? p.ground_plane.xyz : float3(0, 1, 0);
    float open  = 0.0;
    [unroll]
    for (uint i = 0u; i < 2u; i++)
    {
        RayDesc ray;
        ray.Origin    = p.position + up * 0.03;
        ray.Direction = safe_normalize(up + random_direction(index * 9781u + emitter.frame * 31u + i * 7u), up);
        ray.TMin      = 0.001;
        ray.TMax      = 40.0;
        RayQuery<RAY_FLAG_CULL_NON_OPAQUE> query;
        query.TraceRayInline(tlas, RAY_FLAG_NONE, 0xFF, ray);
        while (query.Proceed()) {}
        open += query.CommittedStatus() == COMMITTED_NOTHING ? 0.5 : 0.0;
    }

    p.birth_effect.w = lerp(p.birth_effect.w, open, 0.2);
#endif
    return true;
}

// A leaf is a thin plate. It is one body for its whole life: it tumbles in the air, collides with
// whatever the depth buffer (or the ray traced scene, where the depth buffer cannot see) says is
// there, slides under gravity, wind and friction, and sleeps once it has stopped on a surface it can
// rest on. A sleeping leaf costs one depth fetch a frame and wakes up again when its support goes
// away or when the wind or a passing car can overcome its static friction.
void simulate_leaf(inout Particle p, uint index, EmitterParams emitter)
{
    float dt      = emitter.delta_time;
    float time    = fmod((float)buffer_frame.time, 600.0f);
    float3 camera = get_camera_position();
    bool traced   = emitter.collision_traced != 0u;
    bool litter   = emitter.render_mode == 5u;

    // the pool is bounded per neighbourhood, so it is distance that frees a leaf, never a timer
    if (distance(p.position, camera) > (litter ? 60.0 : 160.0) || dot(float4(p.position, 1.0), emitter.ground_plane) < -3.0)
    {
        write_dead(p, index);
        return;
    }

    float gravity  = max(-emitter.gravity_modifier, 0.0) * 9.81;
    float friction = 0.55 + 0.5 * rng(index + 617u);
    float k_normal = emitter.drag * 9.0;  // broadside drag, a falling leaf is a parachute
    float k_plane  = emitter.drag * 2.0;  // edge-on drag, the same leaf is a glider
    // walls and a roof keep the breeze out, a leaf drifting in through a door drops near it
    float sheltered = under_cover(p.position) ? 0.12 : lerp(0.12, 1.0, saturate(p.birth_effect.w));
    float3 wind     = buffer_frame.wind * emitter.wind_influence * leaf_gust(p.position, time) * sheltered;
    float3 body    = body_wake_velocity(p.position, emitter);

    float3 contact, normal;
    float height;

    // Litter is the carpet that was already there before anyone looked. It is laid on real triangles
    // where it cannot be seen appearing, a birth that would pop in nearby is dropped instead.
    if (litter && p.ground_plane.w == 0.0)
    {
        bool found = false;
        if (traced)
        {
            found = leaf_trace_contact(p.position, p.position - float3(0, 64, 0), emitter, contact, normal, true);
        }
        else
        {
            contact = float3(p.position.x, cover_height(p.position), p.position.z);
            normal  = float3(0, 1, 0);
            found   = contact.y > rain_height_exposed * 0.5 && contact.y < p.position.y;
        }

        if (!found || normal.y < 0.45)
        {
            write_dead(p, index);
            return;
        }
        else
        {
            float3 surface_point, surface_normal;
            float3 seat  = contact + normal * leaf_contact_offset;
            bool visible = leaf_depth_probe(seat, 0.05, true, surface_point, surface_normal, height) != leaf_probe_unknown;
            if (visible && distance(seat, camera) < 35.0 && emitter.seed_visible == 0u)
            {
                write_dead(p, index);
                return;
            }

            float3 tilt = safe_normalize(normal + random_direction(index * 7919u + 3u) * 0.12, normal);
            p.position          = seat;
            p.previous_position = seat;
            p.velocity          = 0.0;
            p.wake_axis         = float4(tilt, 1.0);
            p.wake_origin       = 0.0;
            p.birth_effect.xyz  = safe_normalize(cross(tilt, random_direction(index * 104729u + 5u)), float3(1, 0, 0));
            p.ground_plane      = float4(normal, visible ? 0.0001 : 30.0);
            particle_buffer_a[index] = p;
            return;
        }
    }

    float3 n       = safe_normalize(p.wake_axis.xyz, float3(0, 1, 0));
    float3 omega   = p.wake_origin.xyz;
    float3 support = p.ground_plane.xyz;

    if (p.wake_axis.w > 0.5)
    {
        // asleep, only the questions that can wake it are asked
        float3 surface_point, surface_normal;
        uint probe       = leaf_depth_probe(p.position, 0.06, traced, surface_point, surface_normal, height);
        bool unsupported = probe == leaf_probe_free;
        if (probe == leaf_probe_unknown && traced && ((emitter.frame + index) & 15u) == 0u)
        {
            unsupported = !leaf_trace_contact(p.position + support * 0.03, p.position - support * 0.06, emitter, contact, normal);
        }

        // ray traced and rasterized geometry disagree by a few centimetres on tessellated ground,
        // the leaf follows the surface it is drawn against instead of sinking under it
        bool sunk = probe == leaf_probe_contact && height < -0.004 && height > -0.05 && dot(surface_normal, support) > 0.8;

        float3 air     = wind * 0.5 + body;
        float air_n    = dot(air, support);
        float3 air_t   = air - support * air_n;
        float load     = gravity * max(support.y, 0.0);
        bool blown     = k_plane * length(air_t) > friction * load * (1.0 + rng(index + 211u) * 0.6) || k_normal * air_n > load * 1.5;

        bool fading_in = p.ground_plane.w < 1.0;
        if (fading_in)
        {
            p.ground_plane.w += dt;
        }
        bool sky_changed = update_leaf_sky(p, index, emitter);

        if (!unsupported && !blown)
        {
            if (sunk)
            {
                p.position          = surface_point + surface_normal * leaf_contact_offset;
                p.previous_position = p.position;
            }

            if (sunk || fading_in || sky_changed)
            {
                particle_buffer_a[index] = p;
            }
            return;
        }

        // wake into the same body, the air that lifted it sets it spinning
        p.wake_axis.w = 0.0;
        p.position   += support * 0.01;
        p.velocity    = air_t * 0.35 + support * (blown ? 0.3 + min(abs(air_n), 2.0) * 0.5 : 0.0);
        omega         = cross(support, safe_normalize(air_t, float3(1, 0, 0))) * (2.0 + length(air_t));
        p.wake_origin.w = 0.0;
    }

    p.ground_plane.w = min(p.ground_plane.w + dt, 30.0);
    bool touching    = dot(support, support) > 0.5;

    // the wind near a surface is slower, the boundary layer shelters anything lying in it
    float3 air = (touching ? wind * 0.5 : wind) + body;
    p.velocity.y -= gravity * dt;

    // plate drag, strong across the blade and weak along it, so a falling leaf glides sideways
    float3 relative = p.velocity - air;
    float rel_n     = dot(relative, n);
    float3 rel_t    = relative - n * rel_n;
    relative        = n * rel_n * exp(-k_normal * dt) + rel_t * exp(-k_plane * dt);
    p.velocity      = air + relative;
    p.velocity     += curl_turbulence(p.position, p.size, time) * emitter.turbulence_strength * dt;

    // aerodynamic torque turns the blade broadside to the flow it falls through, it overshoots,
    // and that overshoot plus small eddies is the pendulum flutter and tumble of a real leaf
    float rel_speed  = length(relative);
    float3 flow      = relative / max(rel_speed, 0.0001);
    float3 broadside = flow * (dot(n, flow) >= 0.0 ? 1.0 : -1.0);
    float3 eddy      = curl_potential(p.position * 1.3 + float3(rng(index) * 97.0, rng(index + 1u) * 97.0, time * 0.6)) - 0.5;
    float3 torque    = cross(n, broadside) * rel_speed * 6.0 + eddy * (3.0 + rel_speed * 4.0);
    omega            = (omega + torque * dt) * exp(-1.5 * dt);
    float spin       = length(omega);
    if (spin > 20.0)
    {
        omega *= 20.0 / spin;
    }

    float3 new_pos = p.position + p.velocity * dt;
    float travel   = length(new_pos - p.position);

    // the depth buffer answers for everything it can see, the ray traced scene for the rest
    float3 surface_point, surface_normal;
    uint probe = leaf_depth_probe(new_pos, travel + 0.08, traced, surface_point, surface_normal, height);
    bool hit   = probe == leaf_probe_contact;
    if (hit)
    {
        contact = surface_point;
        normal  = surface_normal;
    }
    else if (probe == leaf_probe_unknown && traced)
    {
        float3 reach_end = new_pos - (touching ? support * 0.03 : float3(0, 0, 0));
        hit = leaf_trace_contact(p.position, reach_end, emitter, contact, normal);
    }
    else if (probe == leaf_probe_unknown)
    {
        // no ray tracing: the shelter grid is a coarse collider for the roofs and ground nobody sees
        float top = cover_height(new_pos);
        if (p.position.y >= top - 0.02 && new_pos.y < top + leaf_contact_offset)
        {
            hit     = true;
            contact = float3(new_pos.x, top, new_pos.z);
            normal  = float3(0, 1, 0);
        }
    }

    float timer = p.wake_origin.w;
    if (hit)
    {
        float h_new = dot(new_pos - contact, normal);
        if (h_new > leaf_contact_offset + 0.04)
        {
            hit = false;
        }
    }

    if (hit)
    {
        float h_new = dot(new_pos - contact, normal);
        float into  = max(leaf_contact_offset - h_new, 0.0);

        // depenetration beyond the leaf's own approach is the surface moving into it, a bumper or a
        // door, and the leaf leaves with that surface's speed instead of being teleported out
        float approach      = max(-dot(new_pos - p.position, normal), 0.0);
        float surface_speed = min(max(into - approach - 0.01, 0.0) / max(dt, 0.0001), 25.0);
        new_pos += normal * into;

        float v_n = dot(p.velocity, normal);
        if (v_n < surface_speed)
        {
            p.velocity += normal * (surface_speed - v_n + max(-v_n, 0.0) * 0.1);
        }

        // Coulomb friction, gravity and wind pressing the blade down set how hard it grips
        float load   = gravity * max(normal.y, 0.0) + k_normal * max(-dot(air, normal), 0.0) * 0.1;
        float3 v_t   = p.velocity - normal * dot(p.velocity, normal);
        float v_t_len = length(v_t);
        if (v_t_len > 0.0)
        {
            p.velocity -= v_t * min(friction * load * dt / v_t_len, 1.0);
        }

        // contact lays the blade down on the surface and kills the tumble
        float side = dot(n, normal) >= 0.0 ? 1.0 : -1.0;
        n          = safe_normalize(lerp(n, normal * side, 1.0 - exp(-14.0 * dt)), n);
        omega     *= exp(-10.0 * dt);
        support    = normal;

        float speed = length(p.velocity - normal * surface_speed);
        bool still  = normal.y > 0.5 && speed < leaf_settle_speed && abs(dot(n, normal)) > 0.95 && surface_speed <= 0.0;
        timer       = still ? timer + dt : 0.0;
    }
    else
    {
        support = 0.0;
        timer   = 0.0;
    }

    // integrate the orientation, the tangent follows so the blade never twists on screen
    float3 t = p.birth_effect.xyz;
    n        = safe_normalize(n + cross(omega, n) * dt, n);
    t        = t + cross(omega, t) * dt;
    t        = safe_normalize(t - n * dot(t, n), safe_normalize(cross(n, float3(0, 1, 0)), float3(1, 0, 0)));

    p.position     = new_pos;
    p.birth_effect = float4(t, p.birth_effect.w);
    p.ground_plane = float4(support, p.ground_plane.w);
    p.color.a      = p.birth_color.a;
    update_leaf_sky(p, index, emitter);

    if (timer > leaf_settle_time)
    {
        p.velocity  = 0.0;
        p.wake_axis = float4(n, 1.0);
        p.wake_origin = 0.0;
        particle_buffer_a[index] = p;
        return;
    }

    p.wake_axis   = float4(n, 0.0);
    p.wake_origin = float4(omega, timer);
    particle_buffer_a[index] = p;
}

float4 clipping_turn(float4 q, float4 rotation)
{
    return normalize(float4(rotation.w * q.xyz + q.w * rotation.xyz + cross(rotation.xyz, q.xyz),
                            rotation.w * q.w - dot(rotation.xyz, q.xyz)));
}

void move_clipping(inout Particle p, float3 air, float drag, float dt)
{
    // A blade coasts edge-on but brakes and turns as its broad face catches
    // the air. The changing projected area feeds the tumble back into flight.
    p.wake_origin = p.wake_axis;
    float3 n = clipping_rotate(p.wake_axis, float3(0, 0, 1));
    float3 relative = p.velocity - air;
    float vn = dot(relative, n);
    float3 normal_flow = n * vn;
    float3 tangent_flow = relative - normal_flow;
    float resistance = drag * lerp(0.85, 1.2, p.birth_effect.w);
    p.velocity = air + tangent_flow * exp(-resistance * 0.56 * dt) +
                       normal_flow * exp(-resistance * (1.8 + 0.08 * abs(vn)) * dt);
    float3 torque = cross(n, tangent_flow) * (7.0 * clamp(vn, -1.0, 1.0));
    float3 omega = (p.birth_effect.xyz + torque * dt) * exp(-1.45 * dt);
    float speed = max(length(omega), 1e-5);
    float3 axis = omega / speed;
    speed = min(speed, 40.0);
    float angle = 0.5 * dt * speed;
    p.wake_axis = clipping_turn(p.wake_axis, float4(axis * sin(angle), cos(angle)));
    p.birth_effect.xyz = axis * speed;
}

[numthreads(256, 1, 1)]
void main_cs(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    EmitterParams emitter = particle_emitter[0];
    if (emitter.emitter_count == 0)
        return;

    uint index = dispatch_thread_id.x;
    if (index >= emitter.max_particles)
        return;

    Particle p = particle_buffer_a[index];

    // skip dead or uninitialized particles
    if (p.lifetime <= 0.0 || p.max_lifetime <= 0.0)
        return;

    // pull the params of the emitter that spawned this particle, clamp guards against
    // uninitialized slots whose emitter_index is garbage and would read out of bounds
    uint ei = min(p.emitter_index, emitter.emitter_count - 1);
    emitter = particle_emitter[ei];
    if (p.owner_id_low != emitter.owner_id_low || p.owner_id_high != emitter.owner_id_high ||
        index < emitter.range_start || index >= emitter.range_start + emitter.range_count)
    {
        p.lifetime = 0;
        particle_buffer_a[index] = p;
        return;
    }

    float dt = emitter.delta_time;

    p.previous_position = p.position;
    p.previous_size = p.size;

    if (is_leaf_mode(emitter.render_mode))
    {
        simulate_leaf(p, index, emitter);
        return;
    }

    const bool jet = emitter.render_mode == particle_water_jet;
    // Stagger births within this step to avoid beads separated by a frame
    // of travel. The subsequent trajectory integrates from that instant.
    if (jet && p.lifetime == p.max_lifetime)
        dt *= rng(index * 8963u + emitter.frame);
    const bool ballistic = dot(p.ground_plane.xyz, p.ground_plane.xyz) > 0.5;
    const bool clipping = emitter.render_mode == particle_grass_clipping;
    const bool is_nozzle_flame = emitter.lighting_mode == particle_lighting_emissive && emitter.blend_mode == particle_blend_additive && p.max_lifetime < 0.30;
    float3 body_flow = is_nozzle_flame ? 0.0 : body_wake_velocity(p.position, emitter);
    // Light smoke/dust curls strongly in passing car wakes; heavy sparks/gravel deflect subtly in slipstreams.
    float wake_sensitivity = (ballistic || emitter.gravity_modifier < -0.5) ? 0.28 : saturate(0.55 + emitter.drag * 0.45);
    body_flow *= wake_sensitivity;

    // the solved air around the car, where there is any. everything light enough to be carried feels it
    // through its drag, and smoke that also lives in the grid goes further and rides it as a tracer, so
    // the analytic stand ins for that same air further down are faded out by the same weight
    float  fluid_zone        = emitter.rain_occluded == 0u ? fluid_weight(p.position) : 0.0;
    float4 fluid_air         = fluid_zone > 0.0 ? fluid_sample_air(p.position) : 0.0;
    float3 fluid_velocity    = fluid_air.xyz;
    // the cells inside a body or a tire hold the speed of that surface, which is no air to be carried by,
    // a parcel born under the tread starts in one, and it coasts on what it was launched with until it
    // is out, riding the surface instead would take it along with the car and let it out at the nose
    float  fluid_weight_here = fluid_zone * saturate(1.0 - fluid_air.w * 1.5);
    float  tracer            = p.fluid_deposited != 0u ? fluid_weight_here : 0.0;
    float  tracer_zone       = p.fluid_deposited != 0u ? fluid_zone : 0.0;
    body_flow               *= 1.0 - tracer_zone;

    // integrate gravity
    p.velocity.y += emitter.gravity_modifier * 9.81 * dt;

    // Drag approaches the surrounding air velocity instead of accelerating with wind forever.
    // Exponential relaxation gives the same damping at different frame rates.
    const bool tread = is_tread_smoke(p, emitter.render_mode);
    float3 wind_velocity = tread && p.fluid_deposited != 0u ? fluid_ambient_velocity() : buffer_frame.wind * emitter.wind_influence;
    float3 air_velocity  = lerp(wind_velocity + body_flow, fluid_velocity, fluid_weight_here);
    float mixing = tread ? smoke_mixing() : 0.0;
    if (clipping)
        move_clipping(p, air_velocity, emitter.drag, dt);
    else
        p.velocity = lerp(air_velocity, p.velocity, exp(-(emitter.drag + mixing * 1.25) * dt));
    if (tracer > 0.0)
    {
        // a parcel of smoke has next to no inertia of its own, it is wherever the air took it
        p.velocity = lerp(p.velocity, fluid_velocity, tracer * (1.0 - exp(-fluid_tracer_rate * dt)));
    }

    // entrainment
    //
    // a turbulent parcel grows by dragging ambient air in across its own surface, and the rate it does
    // that at is set by how fast it is moving through that air. the air it swallows arrives with no
    // momentum of its own, so the parcel keeps the momentum it was born with spread across a cross
    // section that keeps growing, and the speed has to fall to pay for it. that coupling is what makes a
    // real plume shoot out, balloon and stall, and it is missing when a fixed size ramp runs beside a
    // fixed drag coefficient with neither knowing about the other, which is what produced a puff that
    // reached its final size on a timer regardless of what it was doing
    //
    // a shrinking authored ramp is a spark or a flame tapering out, not a gas entraining air, so that
    // keeps the plain interpolation and nothing here touches it
    bool entrains = !clipping && !jet && p.end_size > p.start_size;
    if (entrains)
    {
        // Subtract and restore the same air velocity. Omitting the car wake
        // here added the full wake velocity to the parcel every frame.
        float3 relative = p.velocity - air_velocity;
        float  size_old = max(p.size, 0.0001);
        float  size_new = size_old + (entrainment_rate * length(relative) + entrainment_diffusion) * dt;

        p.size = size_new;

        // a parcel in a jet, not an isolated puff, so momentum spreads over a cross section rather than a
        // volume and the exponent is one, an isolated puff would be three and stops far too abruptly
        p.velocity = air_velocity + relative * (size_old / size_new);
    }

    // divergence free turbulence, the plume shears and folds instead of inflating
    // the clock is wrapped because the drift offset is multiplied by the octave frequency and an
    // unwrapped one runs out of fractional precision after a while and the field starts to quantise
    // the fluid carries the eddies it can resolve, only what is finer than its cells is left to the noise
    float ts = fmod((float)buffer_frame.time, 600.0f);
    p.velocity += curl_turbulence(p.position, p.size, ts) * emitter.turbulence_strength * dt * lerp(1.0, fluid_tracer_turbulence, tracer);

    float age_for_collision = 1.0 - saturate(p.lifetime / max(p.max_lifetime, 0.0001));
    float age_seconds = max(p.max_lifetime - p.lifetime, 0.0);

    // the tread vortex, the rollup, the thermal and the shoulder pair are formulas for what the fluid
    // solves for real, smoke that lives in the grid takes none of them anywhere inside it
    float3 velocity_free = p.velocity;
    float3 wake_velocity = 0.0;
    if (!clipping)
        wake_velocity = apply_tire_aerodynamics(p, emitter, age_seconds, air_velocity, wind_velocity) * (1.0 - tracer_zone);
    p.velocity = lerp(p.velocity, velocity_free, tracer_zone);

    // the shoulder pair already models this wake properly, the generic radial push would double it
    // rain follows the camera, it must not be shoved aside by it
    if (!clipping && p.wake_origin.w <= 0.0 && emitter.rain_occluded == 0u && tracer_zone < 0.5)
    {
        apply_moving_emitter_push(p, emitter);
    }

    // Advect through the vortex field without accumulating its velocity as acceleration.
    // Collision sees the total transport velocity; the free velocity is restored afterwards.
    p.velocity += wake_velocity;
    float3 new_pos = p.position + p.velocity * dt;

    bool hide_streak = false;
    if (emitter.rain_occluded != 0u)
    {
        if (new_pos.y < cover_height(new_pos) || rain_hits_vehicle(new_pos, p.velocity, dt, p.size * 0.5, hide_streak))
        {
            p.lifetime = 0.0;
            particle_buffer_a[index] = p;
            return;
        }
    }

    if (jet)
    {
        // The waterline was captured at birth. Integrate gravity
        // at mid-step and split the flight at contact, even off screen.
        const float waterline = p.ground_plane.w;
        new_pos.y -= 0.5 * emitter.gravity_modifier * 9.81 * dt * dt;
        if (new_pos.y < waterline && p.velocity.y < 0.0)
        {
            uint seed = index * 7919u + emitter.frame * 104729u;
            float speed = -p.velocity.y;
            // Most drops merge immediately. Reuse a fraction of the slots
            // for smaller, low-energy secondary drops at the impact point.
            if (speed < emitter.start_speed * 0.5 || rng(seed) > 0.46)
            {
                write_dead(p, index);
                return;
            }
            float fraction = saturate((p.position.y - waterline) / max(p.position.y - new_pos.y, 1e-5));
            float remaining = (1.0 - fraction) * dt;
            float3 splash = random_in_cone(seed + 71u, float3(0,1,0), 1.12);
            p.velocity = splash * (speed * lerp(0.19, 0.38, rng(seed + 79u)));
            new_pos = lerp(p.position, new_pos, fraction) + p.velocity * remaining;
            new_pos.y += 0.5 * emitter.gravity_modifier * 9.81 * remaining * remaining;
            p.velocity.y += emitter.gravity_modifier * 9.81 * remaining;
            p.start_size *= 0.68;
            p.end_size *= 0.68;
        }
    }
    else if (ballistic)
    {
        bool  is_spark    = emitter.lighting_mode == particle_lighting_emissive && emitter.blend_mode == particle_blend_additive;
        float plane_dist  = dot(float4(new_pos, 1.0), p.ground_plane);
        bool  bounced     = false;
        float3 hit_pos    = new_pos;
        float3 hit_normal = p.ground_plane.xyz;

        if (plane_dist < (clipping ? 0.004 : 0.0))
        {
            hit_pos = new_pos - hit_normal * plane_dist;
            bounced = true;
        }
        else if (emitter.collision_traced != 0u && age_seconds > 0.025 && distance(p.position, get_camera_position()) < 35.0)
        {
            bounced = leaf_trace_contact(p.position, new_pos, emitter, hit_pos, hit_normal, false);
        }
        else if (clipping && age_seconds > 0.025)
        {
            float height;
            uint probe = leaf_depth_probe(new_pos, distance(p.position, new_pos), true, hit_pos, hit_normal, height);
            bounced = probe == leaf_probe_contact && height <= 0.0 && dot(p.position - hit_pos, hit_normal) >= 0.0;
        }

        if (bounced)
        {
            float3 n   = safe_normalize(hit_normal, float3(0, 1, 0));
            new_pos    = hit_pos + n * (clipping ? 0.004 : 0.015);
            float  v_n = dot(p.velocity, n);
            if (v_n < 0.0)
            {
                float3 v_t       = p.velocity - n * v_n;
                float  seed_hash = rng(index * 7919u + emitter.frame * 31u);
                float  restitution = is_spark ? lerp(0.42, 0.68, seed_hash) : lerp(0.28, 0.46, seed_hash);
                float  friction    = is_spark ? 0.84 : 0.64;
                float  scatter     = is_spark ? 0.28 : 0.16;
                if (clipping)
                {
                    // Supple fragments lose most of their speed on impact.
                    // Ease the nearer face onto the support as the spin dies.
                    float3 face = clipping_rotate(p.wake_axis, float3(0, 0, 1));
                    float3 target = dot(face, n) < 0.0 ? -n : n;
                    float4 turn = normalize(float4(cross(face, target), 1.0 + dot(face, target)));
                    float settle = 1.0 - 0.7 * smoothstep(0.3, 3.5, -v_n);
                    p.wake_axis = clipping_turn(p.wake_axis, lerp(float4(0, 0, 0, 1), turn, settle));
                    p.birth_effect.xyz *= 1.0 - settle;
                    restitution = lerp(0.06, 0.19, seed_hash);
                    friction = 0.54;
                    scatter = 0.1;
                }
                float3 jitter_dir  = random_direction(index * 1664525u + emitter.frame * 1013904223u);
                float3 tangent_jit = jitter_dir - n * dot(jitter_dir, n);
                if (!is_spark && abs(v_n) < 0.35 && length(v_t) < 0.45)
                {
                    p.velocity = 0.0;
                }
                else
                {
                    p.velocity = v_t * friction + n * (-v_n * restitution) + tangent_jit * (abs(v_n) * scatter);
                }
            }
        }
    }
    // Tire smoke is born against the road. A lifetime-relative grace period can
    // leave it without collision for a full second, allowing the wake to bury it.
    bool collision_ready = (clipping || emitter.render_mode == 1u || p.birth_effect.z > 0.0) ? age_seconds > 0.03 : age_for_collision > 0.18;
    if (!jet && !ballistic && emitter.rain_occluded == 0u && collision_ready && tracer_zone < 0.5 && distance(p.position, emitter.position) > emitter.collision_clearance)
    {
    #ifdef RAY_TRACING_ENABLED
        bool run_traced = emitter.collision_traced != 0u && distance(p.position, get_camera_position()) < 28.0 && (((emitter.frame + index) & 1u) == 0u);
        if (run_traced)
        {
            apply_traced_collision(p, new_pos, emitter);
        }
        else
    #endif
        {
            if (emitter.collision_traced == 0u || emitter.render_mode != 1u)
                apply_depth_collision(p, new_pos, emitter);
        }
    }

    // Tracer particles carry the trail past the fluid boundary. Sweep the actual
    // segment so even a thin oblique wall between alternating radial probes stops it.
    if (emitter.render_mode == 1u && !ballistic && collision_ready && emitter.collision_traced != 0u &&
        distance(p.position, emitter.position) > emitter.collision_clearance)
    {
        float3 contact, normal;
        if (leaf_trace_contact(p.position, new_pos, emitter, contact, normal))
        {
            float3 remaining = new_pos - contact;
            new_pos = contact + normal * collision_offset + remaining - normal * dot(remaining, normal);
            p.velocity -= normal * min(dot(p.velocity, normal), 0.0);
        }
    }

    if (!ballistic && emitter.render_mode == 1u && dt > 0.0 && collision_ready)
        deflect_vehicle_smoke(p, new_pos, dt);

    // The boxes above are coarse and only smoke meets them. Torn grass, dust, spray, dirt and leaves
    // slide along the real shell instead of flying through a door.
    float3 cabin_push;
    if (emitter.rain_occluded == 0u && car_cabin_contains(new_pos, 0.0f, cabin_push))
    {
        float3 wall = 0.0f;
        if (pass_uint(pass_particles_fluid::body_count) > 0u)
        {
            ParticleFluidRecord motion = particle_fluid_scene[fluid_body_offset + 1u];
            wall = motion.a.xyz + cross(motion.b.xyz, new_pos - motion.c.xyz);
        }
        float3 outward = safe_normalize(cabin_push, float3(0, 1, 0));
        new_pos       += cabin_push + outward * 0.02f;
        p.velocity    -= outward * min(dot(p.velocity - wall, outward), 0.0f);
    }

    // commit the new position
    p.position = new_pos;
    p.velocity -= wake_velocity;

    if (!all(isfinite(p.position)) || !all(isfinite(p.velocity)) || !isfinite(p.size))
    {
        write_dead(p, index);
        return;
    }

    // age the particle
    p.lifetime -= dt;
    if (p.lifetime <= 0.0)
    {
        p.lifetime = 0.0;
        particle_buffer_a[index] = p;
        return;
    }

    // normalized age: 0 = just born, 1 = about to die
    float t = 1.0 - saturate(p.lifetime / p.max_lifetime);

    // Crossing onto a new surface must leave both ends of the old plume's colour ramp intact.
    float te = entrains ? 1.0 - (1.0 - t) * (1.0 - t) : t;
    p.color.rgb = lerp(p.birth_color.rgb, particle_unpack_rgb9e5(p.end_rgb9e5), t);

    // for an entraining parcel the authored ramp is a floor rather than the answer, so an effect still
    // reaches the size it was authored to reach when it is moving too slowly to entrain its way there,
    // and there is deliberately no ceiling, a parcel still growing at the end of its life is exactly what
    // the tail of a dissipating trail looks like
    float size_ramp = lerp(p.start_size, p.end_size, te);
    p.size = entrains ? max(p.size, size_ramp) : size_ramp;
    float dilution = entrains ? pow(saturate(p.start_size / max(p.size, 0.001)), 0.65) : 1.0;
    float fade = entrains ? smoothstep(0.45, 1.0, t) : smoothstep(0.0, 1.0, t);
    // Integrate wind exposure even inside the grid, so a parcel that leaves
    // the solved region cannot restore density lost during an earlier gust.
    if (tread)
        p.birth_color.a *= exp(-smoke_dilution_rate(mixing, age_seconds) * dt);
    // A demoted emitter can still have density in the grid. Only draw
    // the part of each tracer that has left it, as in the volume splat.
    if (tread && emitter.render_mode == 0u)
        dilution *= 1.0 - tracer_zone;
    p.color.a = hide_streak ? 0.0 : lerp(p.birth_color.a, emitter.end_color.a, fade) * dilution;

    particle_buffer_a[index] = p;
}

#elif defined(RENDER)

// hardware rasterized billboards, the rop blends overlapping splats atomically so no two particles can
// race on the same pixel the way a compute read modify write does, this is what kills the checkerboard

struct ps_input
{
    float4 position       : SV_Position;
    float2 local          : TEXCOORD0; // quad local coords in the minus one to one range
    float3 color          : TEXCOORD1;
    float  alpha          : TEXCOORD2;
    float  lin_depth      : TEXCOORD3; // particle center linear depth
    float2 rot            : TEXCOORD4; // cos, sin of the per particle rotation
    float  use_tex        : TEXCOORD5;
    float3 position_world : TEXCOORD6;
    float  age_t          : TEXCOORD7;
    float4 render_params  : TEXCOORD8; // blend mode, lighting mode, emissive strength, soft depth
    float4 flipbook       : TEXCOORD9; // rows, columns, fps, random seed
    float  churn          : TEXCOORD10;
    float4 clip_current   : TEXCOORD11;
    float4 clip_previous  : TEXCOORD12;
    nointerpolation float2 emissive_shape : TEXCOORD13; // short flame, small spark
    nointerpolation float4 nature_shape : TEXCOORD14; // render mode, age in seconds, center light range
    // Blades use xyz for their face normal. Center-lit puffs use xyz for
    // ambient illumination and w for cloud transmission (negative if uncached).
    nointerpolation float4 surface_data : TEXCOORD15;
};

float3 particle_ambient_light()
{
    float3 sky = particle_sky_radiance(get_sky_fill_radiance() * particle_sky_fill * INV_PI);
    float3 night = night_sky_radiance(0.35) + night_airglow_rad * 0.8;
    return night + sky;
}

uint2 particle_light_range(float3 position_world)
{
    // Both eyes use the light grid built from the left view.
    float4 hp_left = mul(float4(position_world, 1.0), buffer_frame.view_projection);
    if (hp_left.w <= 0.0)
        return uint2(0u, 0u);

    float2 ndc = hp_left.xy / hp_left.w;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float view_z = mul(float4(position_world, 1.0), buffer_frame.view).z;
    return cluster_light_grid[cluster_flat(cluster_id_from_screen(uv, view_z))];
}

#ifdef RAY_TRACING_ENABLED
float particle_visibility(float3 origin, float3 direction, float t_max)
{
    RayDesc ray;
    ray.Origin    = origin;
    ray.Direction = direction;
    ray.TMin      = 0.001;
    ray.TMax      = max(t_max, 0.001);
    RayQuery<RT_TRIANGLE_FLAGS | RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> query;
    query.TraceRayInline(tlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0x11, ray);
    query.Proceed();
    return query.CommittedStatus() == COMMITTED_NOTHING ? 1.0 : 0.0;
}

// A vapor quad has a single world position. Its curved shading normal
// moves the shadow origin only within a 5-7.5 mm bias radius. Check the
// center and corners of that footprint and keep per-pixel rays at edges.
float vapor_sun_visibility(float3 center, float3 sun, float distance_camera)
{
    float bias = 0.005 + distance_camera * 0.0001;
    float3 x = normalize(cross(sun, abs(sun.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0)));
    float3 y = cross(sun, x);
    float visibility = particle_visibility(center + sun * bias, sun, 120.0);
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        float3 offset = ((i & 1u) ? x : -x) + ((i & 2u) ? y : -y);
        if (particle_visibility(center + offset * bias, sun, 120.0) != visibility)
            return -1.0;
    }
    return visibility;
}

// A sheet of spray is partly shaded by the arch and the car. Average rays
// across it so it dims as it crosses the shadow edge instead of popping.
float spray_sun_visibility(float3 center, float3 sun, float size)
{
    float3 x = normalize(cross(sun, abs(sun.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0)));
    float3 y = cross(sun, x);
    float visibility = 0.0;
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        float3 offset = ((i & 1u) ? x : -x) + ((i & 2u) ? y : -y);
        visibility += particle_visibility(center + offset * size * 0.24 + sun * 0.02, sun, 120.0);
    }
    return visibility * 0.25;
}
#endif

ps_input main_vs(uint vertex_id : SV_VertexID)
{
    uint  emitter_index = pass_uint(pass_particles::emitter_index);
    float use_texture   = pass_bool(pass_particles::use_texture) ? 1.0f : 0.0f;
    EmitterParams emitter = particle_emitter[emitter_index];

    uint index  = emitter.range_start + vertex_id / 6;
    uint corner = vertex_id % 6;

    ps_input o;
    // default to a degenerate off screen vertex so culled particles rasterize nothing
    o.position  = float4(2.0, 2.0, 2.0, 1.0);
    o.local     = 0.0;
    o.color     = 0.0;
    o.alpha     = 0.0;
    o.lin_depth = 0.0;
    o.rot       = float2(1.0, 0.0);
    o.use_tex   = use_texture;
    o.position_world = 0.0;
    o.age_t     = 0.0;
    o.render_params = float4((float)emitter.blend_mode, (float)emitter.lighting_mode, emitter.emissive_strength, emitter.soft_depth_scale);
    o.flipbook  = float4((float)emitter.flipbook_rows, (float)emitter.flipbook_columns, emitter.flipbook_fps, 0.0);
    o.churn     = 0.0;
    o.clip_current = o.clip_previous = float4(0, 0, 0, 1);
    o.emissive_shape = 0.0;
    o.nature_shape = float4((float)emitter.render_mode, 0.0, 0.0, 0.0);
    o.surface_data = float4(0.0, 0.0, 0.0, -1.0);

    Particle p = particle_buffer_a[index];
    bool leaf = is_leaf_mode(emitter.render_mode);
    bool clipping = emitter.render_mode == particle_grass_clipping;
    bool jet = emitter.render_mode == particle_water_jet;
    bool spray = is_spray_mode(emitter.render_mode);
    bool clod = emitter.render_mode == particle_clod;

    // skip dead, invisible or foreign emitter particles
    if (p.lifetime <= 0.0 || p.max_lifetime <= 0.0 || p.color.a <= 0.0 || p.emitter_index != emitter_index ||
        p.owner_id_low != emitter.owner_id_low || p.owner_id_high != emitter.owner_id_high)
    {
        return o;
    }

    float4 clip_c          = mul(float4(p.position, 1.0), buffer_frame.view_projection);
    float  camera_distance = distance(p.position, get_camera_position());

    // Early frustum, behind-camera, tiny-alpha, and opaque-depth occlusion cull before building quads to minimize overdraw
    if (clip_c.w <= 0.05 || p.color.a < 0.004)
    {
        return o;
    }
    float cull_pad = max(p.size * (emitter.velocity_stretch > 0.0 ? (1.5 + emitter.velocity_stretch * 2.5) : 1.5), 0.35);
    if (abs(clip_c.x) > clip_c.w * 1.15 + cull_pad || abs(clip_c.y) > clip_c.w * 1.15 + cull_pad)
    {
        return o;
    }
    if (emitter.render_mode >= 2u && !jet)
    {
        float max_dist = emitter.render_mode == 5u ? 60.0 : 160.0;
        if (camera_distance >= max_dist || (leaf && camera_distance <= 0.3) || (!leaf && camera_distance <= 0.45))
        {
            return o;
        }
    }
    else if (p.size < 0.35 && emitter.rain_occluded == 0u && emitter.lighting_mode != particle_lighting_emissive && emitter.velocity_stretch <= 0.25)
    {
        // Reject small non-luminous, non-stretched debris occluded behind opaque car bodies/barriers before rasterization
        float2 center_uv = (clip_c.xy / clip_c.w) * float2(0.5, -0.5) + 0.5;
        if (all(center_uv > 0.0) && all(center_uv < 1.0))
        {
            int2  px_center  = int2(center_uv * get_render_resolution_active());
            float scene_z    = linearize_depth(tex_depth.Load(int3(px_center, 0)).r);
            float particle_z = linearize_depth(clip_c.z / max(clip_c.w, 1e-6));
            if (particle_z > scene_z + p.size * 2.2 + 0.20)
            {
                return o;
            }
        }
    }

    // two triangles, corners laid out as a quad in the minus one to one range
    float2 quad[6] =
    {
        float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0),
        float2(-1.0,  1.0), float2(1.0, -1.0), float2( 1.0, 1.0)
    };
    float2 c = quad[corner];
    float age_t = 1.0 - saturate(p.lifetime / p.max_lifetime);
    bool luminous = emitter.lighting_mode == particle_lighting_emissive && emitter.blend_mode == particle_blend_additive;
    float taper = p.end_size / max(p.start_size, 0.001);
    bool flame = !leaf && !clipping && luminous && p.max_lifetime < 0.30 && taper > 0.10 && taper < 0.6;
    bool spark = !leaf && !clipping && luminous && p.start_size < 0.075 && taper <= 0.12;
    o.emissive_shape = float2(flame ? 1.0 : 0.0, spark ? 1.0 : 0.0);

    float3 world          = p.position;
    float3 previous_world = p.previous_position;
    float  streak_share   = 1.0;
    float  alignment      = 0.0;

    if (clipping)
    {
        // Short torn grass, occasionally two blades joined near the base.
        // Preserve the previous orientation for motion blur during a tumble.
        float width = lerp(0.18, 0.34, p.birth_effect.w);
        float3 local = float3(c.x * width, c.y, 0.0) * 0.5;
        world = p.position + clipping_rotate(p.wake_axis, local) * p.size;
        previous_world = p.previous_position + clipping_rotate(p.wake_origin, local) * p.previous_size;
        float3 normal = clipping_rotate(p.wake_axis, float3(0, 0, 1));
        o.surface_data.xyz = dot(normal, get_camera_position() - p.position) < 0.0 ? -normal : normal;
    }
    else if (leaf)
    {
        // a leaf is drawn in its own simulated plane in flight and at rest alike, so landing is not a
        // switch between two looks, and it is lit two sided from the face the camera sees
        float3 normal    = safe_normalize(p.wake_axis.xyz, float3(0, 1, 0));
        float3 tangent   = safe_normalize(p.birth_effect.xyz - normal * dot(p.birth_effect.xyz, normal), safe_normalize(cross(float3(0, 0, 1), normal), float3(1, 0, 0)));
        float3 leaf_offset = (tangent * c.x + cross(normal, tangent) * c.y) * p.size * 0.5;
        world            = p.position + leaf_offset;
        previous_world   = p.previous_position + leaf_offset;
        o.surface_data.xyz = dot(normal, get_camera_position() - p.position) < 0.0 ? -normal : normal;
    }
    else
    {
        // screen aligned billboard basis, optionally stretched along the authored plume direction
        float3 right = safe_normalize(buffer_frame.camera_right, float3(1.0, 0.0, 0.0));
        float3 up    = safe_normalize(cross(buffer_frame.camera_forward, right), float3(0.0, 1.0, 0.0));
        float3 flow_velocity = p.velocity - emitter.emitter_velocity * emitter.velocity_inheritance;
        // the streak a drop draws on the sensor is its motion relative to the camera, so driving into the rain tilts it
        // toward the lens and stretches it, the same relative velocity that sets how hard the lens and the body get hit
        if (emitter.rain_occluded != 0u)
        {
            flow_velocity = rain_camera_velocity(p.velocity);
        }
        float  velocity_len  = length(flow_velocity);
        float3 velocity_dir  = velocity_len > 0.05 ? flow_velocity / velocity_len : emitter.emission_direction;
        float3 flow_axis     = flame ? safe_normalize(lerp(emitter.emission_direction, flow_velocity, 0.35), emitter.emission_direction) : velocity_dir;
        float3 velocity_axis = flow_axis - buffer_frame.camera_forward * dot(flow_axis, buffer_frame.camera_forward);
        float projected_flow_length = length(velocity_axis);
        velocity_axis = safe_normalize(velocity_axis, right);
        float stretch = saturate(velocity_len * (spark ? 0.16 : 0.08)) * emitter.velocity_stretch;
        if (jet || spray) stretch *= projected_flow_length;
        alignment = (flame || spark || jet || spray) ? 1.0 : saturate(stretch);
        right = safe_normalize(lerp(right, velocity_axis, alignment), right);
        up    = safe_normalize(cross(buffer_frame.camera_forward, right), up);
        float half_size_x = p.size * (spark ? (0.5 + stretch * 3.8) : (0.5 + stretch * 1.5));
        float half_size_y = p.size * (spark ? 0.34 : (0.5 - saturate(stretch) * 0.2));
        // Cap non-luminous billboard screen footprint when very close to the camera to bound pixel overdraw
        if (!luminous && emitter.rain_occluded == 0u)
        {
            float max_half = max(camera_distance * 0.45, 0.12);
            half_size_x    = min(half_size_x, max_half);
            half_size_y    = min(half_size_y, max_half);
        }
        // A flame starts at its nozzle and extends downstream. Centred, fully
        // stretched quads put half the jet back over the bumper in a chase view.
        // Preserve foreshortening when looking along the exhaust direction.
        if (flame)
            half_size_x *= max(projected_flow_length, 0.2);
        // a raindrop is a couple of millimetres across, what the eye sees is the streak it draws during one exposure:
        // the segment from where it was relative to the camera one exposure ago to where it is now, drawn in world space
        // so perspective does the rest, drops the camera drives into come at the lens and grow, corners sweep them sideways
        float3 streak_center = p.position;
        if (emitter.rain_occluded != 0u)
        {
            float3 trail     = flow_velocity * rain_exposure_seconds;
            float3 to_camera = safe_normalize(get_camera_position() - p.position, -buffer_frame.camera_forward);
            right            = safe_normalize(trail, float3(0.0, -1.0, 0.0));
            up               = safe_normalize(cross(right, to_camera), up);
            half_size_x      = max(length(trail) * 0.5, p.size);
            half_size_y      = p.size * 0.5;
            streak_center    = p.position - trail * 0.5;

            // a drop is a couple of millimetres across, a streak thinner than a pixel and a half is drawn that wide and as much fainter,
            // so a distant one fades into the downpour instead of flickering as a bright line
            float depth   = max(dot(streak_center - get_camera_position(), buffer_frame.camera_forward), 0.05);
            float pixels  = p.size * buffer_frame.projection[1][1] * buffer_frame.resolution_render.y * 0.5 / depth;
            streak_share  = saturate(pixels / 1.5);
            half_size_y  /= max(streak_share, 0.05);

            // Fade into the lens simulation up close. Spread the drop's opacity
            // over its projected trail instead of shading the entire streak as solid.
            float travel = length(cross(trail, to_camera));
            streak_share *= smoothstep(0.5, 2.0, camera_distance) * clamp(4.0 * p.size / max(travel, 1e-5), 0.1, 1.0);

            // The untextured streak's alpha is bounded by peak * (1 - r^2).
            // Fit the quad to that disc before rasterization. Keep a margin
            // below the pixel cutoff for interpolation and subpixel rounding.
            if (emitter.render_mode <= 1u && !luminous && use_texture == 0.0 && !is_tread_smoke(p, emitter.render_mode))
            {
                float peak = p.color.a * saturate(age_t / 0.2) * streak_share;
                if (peak < 0.00598)
                    return o;
                if (depth > half_size_x + half_size_y + 0.1)
                    c *= min(1.0, sqrt(1.0 - 0.00598 / peak) + 0.01);
            }
        }
        float longitudinal = c.x + (flame ? 1.0 : 0.0);
        world = streak_center + right * longitudinal * half_size_x + up * c.y * half_size_y;

        if (emitter.rain_occluded != 0u)
        {
            previous_world = world + p.previous_position - p.position;
        }
        else
        {
            float3 previous_right = normalize(float3(buffer_frame.view_previous[0][0], buffer_frame.view_previous[1][0], buffer_frame.view_previous[2][0]));
            float3 previous_up = normalize(float3(buffer_frame.view_previous[0][1], buffer_frame.view_previous[1][1], buffer_frame.view_previous[2][1]));
            float3 previous_forward = normalize(cross(previous_right, previous_up));
            float3 previous_projected_flow = flow_axis - previous_forward * dot(flow_axis, previous_forward);
            float3 previous_axis = safe_normalize(previous_projected_flow, previous_right);
            previous_right = safe_normalize(lerp(previous_right, previous_axis, alignment), previous_right);
            previous_up = safe_normalize(cross(previous_forward, previous_right), previous_up);
            float previous_length_scale = flame ? max(length(previous_projected_flow), 0.2) : 1.0;
            float prev_scale_x = spark ? (0.5 + stretch * 3.8) : (0.5 + stretch * 1.5);
            float prev_scale_y = spark ? 0.34 : (0.5 - saturate(stretch) * 0.2);
            previous_world = p.previous_position + previous_right * longitudinal * p.previous_size * prev_scale_x * previous_length_scale
                + previous_up * c.y * p.previous_size * prev_scale_y;
        }
    }

    float4 clip = mul(float4(world, 1.0), buffer_frame.view_projection);

    // age driven fade in, rotation and spin, matches the old compute look
    o.nature_shape.y = max(p.max_lifetime - p.lifetime, 0.0);
    // negative marks a leaf drawn in its own plane, minus two when the camera sees its underside
    if (leaf) o.nature_shape.y = dot(p.wake_axis.xyz, get_camera_position() - p.position) < 0.0 ? -2.0 : -1.0;
    float fade_in  = saturate(age_t / (luminous || clipping || jet || spray || clod || emitter.render_mode == 6u ? 0.04 : 0.2));
    if (is_tread_smoke(p, emitter.render_mode))
    {
        // A billboard integrates through the puff. Beyond its reference
        // diameter, cap optical mass as its projected area grows. The
        // simulation already accounts for 0.65 of the area exponent.
        float reference = lerp(p.start_size, p.end_size, 0.60);
        float spread = saturate(reference / max(p.size, 0.001));
        float thickness = min(p.size, reference) * pow(spread, 1.35);
        fade_in = smoothstep(0.0, 0.08, o.nature_shape.y) * saturate(0.17 * emitter.volume_density * thickness);
    }
    if (leaf) fade_in = saturate(p.ground_plane.w / 0.75);
    float alpha = p.color.a * fade_in * streak_share;
    // Individual drops become visible as the stream breaks up, while
    // the dense rising column retains a translucent centre.
    if (jet)
        alpha *= lerp(1.45, 0.90, smoothstep(0.0, 0.75, p.velocity.y / max(emitter.start_speed, 0.01)));
    if (emitter.render_mode >= 2u && !jet)
    {
        // Airborne details dissolve near the lens, keeping cockpit/road views clear.
        if (!leaf) alpha *= smoothstep(0.45, 1.4, camera_distance);
        if (!leaf) alpha *= 1.0 - smoothstep(0.85, 1.0, age_t);
        if (leaf)
        {
            // only a leaf brushing the lens fades, the far edge matches the spatial cull
            alpha *= smoothstep(0.3, 0.9, camera_distance);
            alpha *= emitter.render_mode == 5u ? 1.0 - smoothstep(50.0, 60.0, camera_distance) : 1.0 - smoothstep(140.0, 160.0, camera_distance);
        }
    }
    if (alpha <= 0.0 || (emitter.render_mode == 6u && use_texture == 0.0 && !luminous && alpha < 0.000499))
    {
        return o;
    }

    float base_ang = rng(index * 2654435761u) * 6.28318530718;
    float spin     = (rng(index * 40503u + 13u) * 2.0 - 1.0) * 1.2;
    float ang      = base_ang + spin * age_t;
    // The texture's flame tip points along the jet; random full rotations read as
    // disconnected fire stickers. A little angular variation keeps the edge alive.
    bool animated_directional_flipbook = (emitter.flipbook_rows * emitter.flipbook_columns) > 1u && emitter.flipbook_fps >= 0.05 && emitter.directional_blend > 0.7;
    if (flame)
        ang = -1.57079633 + spin * 0.16;
    else if (animated_directional_flipbook)
        ang = (alignment > 0.5 ? -1.57079633 : 3.14159265) + spin * 0.18;

    o.clip_current = mul(float4(world, 1), (pass_is_right_eye() ? buffer_frame.view_projection_unjittered_right : buffer_frame.view_projection_unjittered));
    o.clip_previous = mul(float4(previous_world, 1), get_view_projection_previous_unjittered());
    // Sports cameras freeze thrown water and soil with a much shorter exposure than
    // the one that blurs the road. Shorten the motion the blur pass sees, so that
    // drops and crumbs stay crisp instead of melting into smoke.
    bool drop = emitter.render_mode == 0u && emitter.rain_occluded == 0u && emitter.lighting_mode == particle_lighting_lit &&
        emitter.velocity_stretch >= 1.0 && use_texture == 0.0;
    if ((spray || clod || drop) && o.clip_current.w > 0.05 && o.clip_previous.w > 0.05)
    {
        float2 screen_now    = o.clip_current.xy / o.clip_current.w;
        float2 screen_before = o.clip_previous.xy / o.clip_previous.w;
        o.clip_previous.xy   = lerp(screen_now, screen_before, thrown_shutter_scale) * o.clip_previous.w;
    }
    o.position  = clip;
    o.local     = c;
    o.color     = p.color.rgb;
    o.alpha     = alpha;
    o.lin_depth = linearize_depth(clip_c.z / max(clip_c.w, 1e-6));
    // A rain streak spans a range of depths. Testing its head alone leaks its
    // far end through nearby opaque surfaces when looking across a moving car.
    if (leaf || clipping || emitter.rain_occluded != 0u) o.lin_depth = linearize_depth(clip.z / max(clip.w, 1e-6));
    o.rot       = float2(cos(ang), sin(ang));
    o.use_tex   = use_texture;
    o.position_world = p.position;
    if (leaf || clipping || emitter.rain_occluded != 0u) o.position_world = world;
    // Smoke and vapor shade at one world position. The curved normal,
    // light response and fog sample stay at each covered pixel.
    [branch] if ((emitter.render_mode <= 1u || emitter.render_mode == 6u || spray || clod) &&
        emitter.rain_occluded == 0u && emitter.lighting_mode == particle_lighting_lit &&
        buffer_frame.cluster_light_count > 0u)
    {
        Light primary;
        primary.Load(0u);
        // The open sky does not reach in under a roof. Without this, exhaust in a
        // garage glows brighter than the walls around it.
        o.surface_data.xyz = particle_ambient_light() * lerp(0.15, 1.0, rain_exposure_at(p.position, 0.25));
        o.surface_data.w = 1.0;
        if (primary.is_directional())
        {
            o.surface_data.w = cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), p.position,
                normalize(-primary.forward), get_camera_position());
#ifdef RAY_TRACING_ENABLED
            if (spray && primary.has_shadows() && camera_distance <= 40.0 &&
                (is_ray_traced_shadows_enabled() || is_restir_pt_enabled()))
            {
                o.surface_data.w *= spray_sun_visibility(p.position, normalize(-primary.forward), p.size);
            }
            else if (emitter.render_mode == 6u && primary.has_shadows() && camera_distance <= 25.0 &&
                (is_ray_traced_shadows_enabled() || is_restir_pt_enabled()))
            {
                float visibility = vapor_sun_visibility(p.position, normalize(-primary.forward), camera_distance);
                if (visibility >= 0.0)
                {
                    o.surface_data.w *= visibility;
                    o.nature_shape.y = -1.0; // vapor uses age_t, leaving this lane for shadow validity
                }
            }
#endif
        }
        // The cluster list has fewer than 2^24 entries. Both integers are
        // exactly representable in the unused lanes of this flat varying.
        if (buffer_frame.cluster_light_count > 1u)
            o.nature_shape.zw = float2(particle_light_range(p.position));
    }
    o.age_t     = age_t;
    o.render_params = float4((float)emitter.blend_mode, (float)emitter.lighting_mode, p.birth_effect.w, emitter.soft_depth_scale);
    if (leaf) o.render_params.w = 1000.0;
    o.flipbook  = float4((float)emitter.flipbook_rows, (float)emitter.flipbook_columns, emitter.flipbook_fps, rng(index * 1664525u + 1013904223u));
    if (clipping)
    {
        o.use_tex = 0.0;
        o.flipbook.w = p.birth_effect.w;
        o.color *= lerp(float3(0.76, 0.89, 0.68), float3(1.48, 1.08, 0.82), frac(p.birth_effect.w * 23.7));
        if (emitter.lighting_mode == particle_lighting_lit)
            o.render_params.z = under_cover(p.position) ? 0.18 : 1.0;
        else
            o.render_params.z = emitter.emissive_strength;
    }
    o.churn     = emitter.churn_strength;
    return o;
}

float3 get_particle_normal(float2 local)
{
    float z      = sqrt(saturate(1.0 - dot(local, local)));
    float3 right = safe_normalize(buffer_frame.camera_right, float3(1.0, 0.0, 0.0));
    float3 up    = safe_normalize(cross(buffer_frame.camera_forward, right), float3(0.0, 1.0, 0.0));

    return safe_normalize(right * local.x + up * local.y - buffer_frame.camera_forward * z, -buffer_frame.camera_forward);
}

Surface build_particle_surface(float3 position_world, float3 albedo, uint2 pixel, float2 local)
{
    Surface surface;
    surface.flags                  = 0;
    surface.albedo                 = albedo;
    surface.alpha                  = 1.0;
    surface.roughness              = 0.9;
    surface.roughness_alpha        = surface.roughness * surface.roughness;
    surface.metallic               = 0.0;
    surface.clearcoat              = 0.0;
    surface.clearcoat_roughness    = 0.0;
    surface.anisotropic            = 0.0;
    surface.anisotropic_rotation   = 0.0;
    surface.sheen                  = 0.0;
    surface.sheen_color            = 0.0f;
    surface.sheen_roughness        = 0.0f;
    surface.subsurface_scattering  = 0.0;
    surface.subsurface_radius      = 0.0;
    surface.flake_weight           = 0.0;
    surface.occlusion              = 1.0;
    surface.emissive               = 0.0;
    surface.F0                     = 0.04;
    surface.pos                    = pixel;
    surface.uv                     = (float2(pixel) + 0.5) / buffer_frame.resolution_render;
    surface.depth                  = 0.0;
    surface.position               = position_world;
    surface.camera_to_pixel        = position_world - get_camera_position();
    surface.camera_to_pixel_length = length(surface.camera_to_pixel);
    surface.camera_to_pixel        = safe_normalize(surface.camera_to_pixel, buffer_frame.camera_forward);
    surface.normal                 = get_particle_normal(local);
    surface.bent_normal            = surface.normal;
    surface.diffuse_energy         = 1.0;

    return surface;
}

#ifdef RAY_TRACING_ENABLED
float trace_particle_shadow_ray(Light light, Surface surface)
{
    if (!is_ray_traced_shadows_enabled() && !is_restir_pt_enabled())
    {
        return 1.0;
    }

    // Beyond 25 m particles are tiny screen footprints and already carry open-sky occlusion.
    if (surface.camera_to_pixel_length > 25.0)
    {
        return surface.occlusion;
    }

    float bias    = 0.005 + surface.camera_to_pixel_length * 0.0001;
    float3 origin = surface.position + surface.normal * bias;
    float3 direction;
    float t_max;

    if (light.is_directional())
    {
        direction = normalize(-light.forward);
        t_max     = 120.0;
    }
    else
    {
        float3 target = light.is_area() ? light.compute_closest_point_on_area(surface.position) : light.position;
        float3 to_light = target - origin;
        float dist = length(to_light);
        if (dist <= 0.0001)
        {
            return 1.0;
        }

        direction = to_light / dist;
        t_max     = max(dist - bias * 2.0, 0.001);
    }

    if (dot(surface.normal, direction) <= 0.0)
    {
        return 1.0;
    }

    return particle_visibility(origin, direction, t_max);
}
#endif

// a smoke quad covers a large part of the screen and puffs stack many deep, so a ray query per light
// per pixel multiplies into billions of traversals, only the primary light is allowed to trace and
// the local lights stay unshadowed, the atlas is not rendered with ray traced shadows
// translucency > 0 marks a solid blade (a leaf): its bent_normal is the geometric face, its normal
// carries the fold and veins, it gets a waxy specular lobe, and a light behind it shines through
float3 evaluate_particle_light(uint light_index, Surface surface, bool allow_ray_traced_shadow, float translucency, float cloud_transmission)
{
    Light light;
    light.Build(light_index, surface);

    bool transmitted = translucency > 0.0 && dot(surface.bent_normal, light.to_pixel) > 0.0;
    Surface shadow_surface = surface;
    if (translucency > 0.0)
    {
        shadow_surface.normal = transmitted ? -surface.bent_normal : surface.bent_normal;
    }
    if (transmitted)
    {
        light.Build(light_index, shadow_surface);
    }

    // A shadow can only attenuate the light. Test the final side of the
    // leaf first, before tracing a ray or sampling either shadow texture.
    [branch] if (!any(light.radiance > 0.0))
        return 0.0;

    if (light.has_shadows())
    {
        float shadow = 1.0;
    #ifdef RAY_TRACING_ENABLED
        if (is_ray_traced_shadows_enabled() || is_restir_pt_enabled())
        {
            if (allow_ray_traced_shadow)
            {
                shadow = trace_particle_shadow_ray(light, shadow_surface);
            }
        }
        else
    #endif
        {
            shadow = compute_shadow(shadow_surface, light);
        }

        light.radiance *= shadow;
    }

    if (light.is_directional())
    {
        [branch] if (cloud_transmission < 0.0)
            cloud_transmission = cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), surface.position, normalize(-light.forward), get_camera_position());
        light.radiance *= cloud_transmission;
    }

    // light through a thin blade is filtered twice by its pigment, so it comes out deeper and warmer
    if (transmitted)
    {
        return surface.albedo * saturate(surface.albedo * 2.2) * light.radiance * translucency * INV_PI;
    }

    if (!any(light.radiance > 0.0))
    {
        return 0.0;
    }

    AngularInfo angular_info;
    angular_info.Build(light, surface);

    if (translucency > 0.0 || surface.is_water())
    {
        float3 specular = BRDF_Specular_Isotropic(surface, angular_info);
        return (BRDF_Diffuse(surface, angular_info) * surface.diffuse_energy + specular) * light.radiance;
    }

    return BRDF_Diffuse(surface, angular_info) * light.radiance;
}

float3 evaluate_particle_lighting(Surface surface, float translucency, bool litter, float4 surface_data, float2 center_range, bool shadow_cached)
{
    const bool center_lit = surface_data.w >= 0.0;
    float3 ambient;

    // a leaf is an opaque surface, not a puff of scattering medium, so it takes the skylight the
    // ground around it takes, more from above than from the ground bounce below
    [branch] if (center_lit)
    {
        ambient = surface.albedo * surface_data.xyz;
    }
    else if (litter)
    {
        // Match the road's sky irradiance, including dry overcast weather.
        float3 sky_sh[9];
        sh_load_l2(tex5, sky_sh);
        ambient = surface.albedo * sh_irradiance_l2(surface.bent_normal, sky_sh, surface.occlusion) * INV_PI;
    }
    else if (translucency > 0.0)
    {
        float hemisphere = surface.occlusion * (0.55 + 0.45 * surface.normal.y);
        ambient = surface.albedo * (night_sky_radiance(surface.normal.y) + night_airglow_rad + particle_sky_radiance(get_sky_fill_radiance() * leaf_sky_fill * INV_PI)) * hemisphere;
    }
    else
    {
        ambient = surface.albedo * particle_ambient_light();
    }

    float3 result  = ambient;
    uint total_lights = buffer_frame.cluster_light_count;

    if (total_lights > 0u)
    {
        result += evaluate_particle_light(0u, surface, !shadow_cached, translucency, surface_data.w);
    }

    if (total_lights > 1u)
    {
        uint2 range;
        [branch] if (center_lit)
            range = uint2(center_range);
        else
            range = particle_light_range(surface.position);

        const uint max_local_lights = 6u;
        uint light_count = min(range.y, max_local_lights);
        for (uint k = 0u; k < light_count; k++)
        {
            uint light_index = cluster_light_indices[range.x + k];
            result += evaluate_particle_light(light_index, surface, false, translucency, -1.0);
        }
    }

    // Subtle self-shadowing on non-leaf lit billboards (top/rim lit, darker underside core)
    if (translucency <= 0.0)
    {
        float core_shade = lerp(0.72, 1.08, saturate(surface.normal.y * 0.5 + 0.5));
        result *= core_shade;
    }

    return max(result, ambient * 0.65);
}

struct particle_output
{
    float4 color : SV_Target0;
    float4 velocity : SV_Target1;
    float4 reactivity : SV_Target2;
};

float leaf_hash(float2 p)
{
    return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
}

float leaf_noise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(leaf_hash(i), leaf_hash(i + float2(1, 0)), f.x), lerp(leaf_hash(i + float2(0, 1)), leaf_hash(i + float2(1, 1)), f.x), f.y);
}

// One scale of drops. A cell holds at most one, and the frequency along the flight
// is lower than across it, so each drop is drawn out in the direction it travels.
float spray_drops(float2 p, float2 smear, float density, float seed)
{
    float2 rate  = fwidth(p);
    float  pixel = max(max(rate.x, rate.y), max(smear.x, smear.y));
    // Slide every row by its own amount, otherwise the cells line up as a grid.
    p.x += leaf_hash(float2(floor(p.y), seed)) * 23.0;
    float2 cell   = floor(p);
    float  radius = lerp(0.08, 0.38, pow(leaf_hash(cell + seed), 3.0));
    float2 center = lerp(radius, 1.0 - radius, float2(leaf_hash(cell + seed + 17.1), leaf_hash(cell + seed + 41.7)));
    float  exists = step(leaf_hash(cell + seed + 71.3), density);
    float  dist   = length(p - cell - center) / radius;
    float  edge   = clamp(pixel / radius, 0.22, 1.0);
    float  drop   = exists * (1.0 - smoothstep(1.0 - edge, 1.0 + edge * 0.35, dist));
    // Drops finer than a pixel become an even veil instead of a sparkle.
    return lerp(drop, density * 0.12, smoothstep(0.25, 0.60, pixel));
}

// Coverage of a thrown sheet at one point of its quad. The envelope has no outline
// of its own, so overlapping sprites merge into one body of spray. The structure is
// in the streaks, which thin out along the flight and leave separate drops.
float spray_coverage(float2 local, float2 motion, float seed, float age, bool liquid, out float body)
{
    float2 shift = float2(seed * 61.7, frac(seed * 13.7) * 47.3);
    float2 warp  = float2(leaf_noise(local * 1.7 + shift), leaf_noise(local * 1.7 + shift + 31.0)) - 0.5;
    float2 p     = local + warp * float2(0.30, 0.38);

    // Motion blur spaces a few taps along the exposure. Detail finer than one step
    // would repeat as a row of dots, so it is averaged out before the pass sees it.
    float2 smear = abs(ddx(local) * motion.x + ddy(local) * motion.y);

    float r     = length(p);
    float lobes = leaf_noise(p * float2(1.5, 3.0) + shift.yx);
    body        = saturate(1.0 - r * r);
    body       *= body * smoothstep(0.05, 0.75, lobes + 0.40 * (1.0 - r));
    body       *= 1.0 - smoothstep(0.62, 0.97, length(local));

    float breakup = smoothstep(0.02, 0.60, age);
    float coarse  = leaf_noise(p * float2(2.1, 8.0) + shift * 1.7);
    float fine    = leaf_noise(p * float2(4.8, 23.0) + shift * 2.3);
    float grain   = leaf_noise(float2(p.x * 11.0 + p.y * 9.0, p.y * 29.0 - p.x * 5.0) + shift * 1.1) * 0.5 + leaf_noise(float2(p.x * 15.0 - p.y * 13.0, p.y * 21.0 + p.x * 8.0) + shift * 2.9) * 0.5;
    coarse        = lerp(coarse, 0.5, 0.55 * smoothstep(0.35, 1.0, dot(smear, float2(2.1, 8.0))));
    fine          = lerp(fine, 0.5, smoothstep(0.35, 1.0, dot(smear, float2(4.8, 23.0))));
    grain         = lerp(grain, 0.5, smoothstep(0.35, 1.0, dot(smear, float2(15.0, 29.0))));
    float web     = coarse * 0.48 + fine * 0.34 + grain * 0.18;
    float tear    = lerp(0.20, 0.50, breakup);
    float sheet   = smoothstep(tear, tear + lerp(0.32, 0.46, breakup), web + body * 0.14) * body;

    float near_drops = spray_drops(p * float2(6.0, 12.0) + shift, smear * float2(6.0, 12.0), body * 0.34, 3.1);
    float mid_drops  = spray_drops(p * float2(13.0, 25.0) + shift * 1.3, smear * float2(13.0, 25.0), body * 0.46, 11.9);
    float drops      = max(near_drops, mid_drops * 0.80);
    if (liquid)
    {
        // Surface tension gathers the sheet into threads before it lets go of drops.
        float thread_a = 1.0 - abs(2.0 * coarse - 1.0);
        float thread_b = 1.0 - abs(2.0 * fine - 1.0);
        thread_a      *= thread_a;
        thread_b      *= thread_b;
        float threads  = saturate(thread_a * thread_a * 0.75 + thread_b * thread_b * 0.60) * smoothstep(0.02, 0.45, body);
        float beads    = spray_drops(p * float2(24.0, 40.0) + shift * 0.7, smear * float2(24.0, 40.0), body * 0.55, 23.3);
        float veil     = sheet * lerp(0.72, 0.20, breakup);
        float detail   = max(threads * lerp(0.62, 0.42, breakup), max(drops, beads * 0.85) * lerp(0.55, 1.0, breakup));
        return saturate(veil + detail * (1.0 - veil * 0.6));
    }

    // Soil has no surface tension. It is grains and crumbs in a haze of fines.
    float crumbs = spray_drops(p * float2(19.0, 25.0) + shift * 0.7, smear * float2(19.0, 25.0), body * 0.62, 23.3);
    float haze   = sheet * lerp(0.66, 0.30, breakup);
    float grit   = max(drops, crumbs * 0.90) * lerp(0.62, 1.0, breakup);
    return saturate(haze + grit * (1.0 - haze * 0.5));
}
// Drops and fines are a scattering medium, not a surface. They glow against the
// light, keep some of it at every other angle, and shade themselves where thick.
float3 spray_lighting(ps_input input, float3 albedo, float body, bool liquid)
{
    float3 position = input.position_world;
    float3 view     = safe_normalize(position - get_camera_position(), buffer_frame.camera_forward);
    float3 sky      = input.surface_data.w >= 0.0 ? input.surface_data.xyz : particle_ambient_light();
    float3 result   = albedo * sky * lerp(1.25, 0.80, body);
    float  forward  = liquid ? 0.52 : 0.10;
    float  even     = liquid ? 0.100 : 0.200;
    uint   total    = buffer_frame.cluster_light_count;
    if (total == 0u)
        return result;

    uint2 range = input.surface_data.w >= 0.0 ? uint2(input.nature_shape.zw) : particle_light_range(position);
    uint  count = 1u + (total > 1u ? min(range.y, 6u) : 0u);
    [loop] for (uint i = 0u; i < count; ++i)
    {
        uint light_index = i == 0u ? 0u : cluster_light_indices[range.x + i - 1u];
        Light light;
        light.Load(light_index);
        float3 to_light = light.is_directional() ? normalize(-light.forward) : safe_normalize(light.position - position, -view);
        Surface surface = build_particle_surface(position, albedo, uint2(input.position.xy), input.local);
        surface.normal = surface.bent_normal = to_light;
        light.Build(light_index, surface);
        float3 radiance = light.radiance;
        if (light.is_directional())
            radiance *= input.surface_data.w >= 0.0 ? input.surface_data.w : 1.0;
        else
            radiance /= 1.0 + max(radiance.r, max(radiance.g, radiance.b)) * 0.02;

        float cosine = dot(view, to_light);
        float g      = 0.62;
        float base   = 1.0 + g * g - 2.0 * g * cosine;
        float peak   = (1.0 - g * g) / (4.0 * PI * base * sqrt(base));
        // The side of the sheet turned to the light is brighter than its back.
        float facing = saturate(dot(get_particle_normal(input.local * 0.8), to_light) * 0.5 + 0.5);
        result += albedo * radiance * (even * lerp(0.62, 1.30, facing) * lerp(1.15, 0.80, body) + forward * peak * lerp(1.0, 0.45, body));
    }
    return result;
}

// Burning fuel leaving a pipe. x runs from the nozzle to the tip. Blue where it is
// still premixed, white in the hot core, then orange and torn as it cools.
float exhaust_flame(float2 local, float seed, float age, out float3 color)
{
    float u     = local.x * 0.5 + 0.5;
    float shift = seed * 57.3;
    float bend  = leaf_noise(float2(u * 2.6 - age * 2.4 + shift, shift)) - 0.5;
    float curl  = leaf_noise(float2(u * 6.5 - age * 5.0 + shift, local.y * 2.6 + shift)) - 0.5;
    float y     = local.y + (bend * 0.60 + curl * 0.42) * u;
    float width = 0.17 + 0.60 * pow(u, 0.75) * (1.0 - u * u * 0.75);
    float body  = saturate(1.0 - abs(y) / max(width, 0.02));
    float tongue = leaf_noise(float2(u * 4.2 - age * 5.5 + shift, y * 4.6 + shift * 1.7)) * 0.62
                 + leaf_noise(float2(u * 9.5 - age * 9.0 + shift, y * 10.5 + shift)) * 0.38;
    float tear  = u * 0.72 + age * 0.42;
    float heat  = body * smoothstep(tear - 0.30, tear + 0.22, tongue + body * 0.45) * (1.0 - smoothstep(0.74, 1.0, u));
    // A tongue that has left the pipe has no nozzle to hide its flat root.
    heat       *= lerp(1.0, smoothstep(0.0, 0.30, u), smoothstep(0.0, 0.25, age));

    color = lerp(float3(0.85, 0.13, 0.015), float3(1.0, 0.43, 0.085), smoothstep(0.05, 0.38, heat));
    color = lerp(color, float3(1.0, 0.83, 0.52), smoothstep(0.36, 0.78, heat));
    color = lerp(color, float3(0.26, 0.45, 1.0), (1.0 - smoothstep(0.04, 0.30, u)) * (1.0 - smoothstep(0.55, 0.95, heat)) * 0.72);
    return heat * (0.35 + 0.65 * heat);
}

particle_output main_ps(ps_input input)
{
#ifdef LIT_VAPOR
    // Fixed by the emitter selection. This strips the leaf, texture, jet and
    // emissive paths while sharing soft depth, density, lighting and motion.
    input.nature_shape.x = 6.0;
    input.use_tex = 0.0;
    input.emissive_shape = 0.0;
    input.render_params.xy = float2(particle_blend_alpha, particle_lighting_lit);
#endif
    uint nature = (uint)round(input.nature_shape.x);
    float alpha_cutoff = nature == 6u ? 0.0005 : 0.006;
    // radial disc, discard outside the unit circle so the quad never reads as a square
    float dist = length(input.local);
    if (dist > 1.0 && nature != particle_grass_clipping)
    {
        discard;
    }

    // an untextured particle gets its whole shape from this radial ramp, but a textured one already
    // carries a silhouette in its alpha and multiplying the ramp over the top of it rounds every puff
    // back into a smooth ball, which is what makes a dense plume read as a heap of spheres, so a
    // textured particle only gets a thin edge feather to hide the circular cut
    bool  textured = input.use_tex > 0.5 && all(input.emissive_shape < 0.5);
    float falloff  = textured ? saturate((1.0 - dist) * 3.0) : (1.0 - dist * dist);

    // a puff outside the door is wide enough to reach the seats, cut it at the shell
    // the quad is flat to the view, so its pixels lie at the depth of its centre
    float3 quad_ray = get_position(0.5f, (input.position.xy) / get_render_resolution_active()) - get_camera_position();
    float3 view_dir = float3(buffer_frame.view[0][2], buffer_frame.view[1][2], buffer_frame.view[2][2]);
    if (car_cabin_contains(get_camera_position() + quad_ray * (input.lin_depth / max(dot(quad_ray, view_dir), 1e-5f)), 0.0f))
    {
        discard;
    }

    // soft depth test against the scene so billboards do not bleed through surfaces
    int2  pixel        = int2(input.position.xy);
    float linear_scene = linearize_depth(tex_depth.Load(int3(pixel, 0)).r);
    float soft_factor  = saturate((linear_scene - input.lin_depth) * input.render_params.w);
    if (soft_factor <= 0.0)
    {
        discard;
    }

    float3 base_color = input.color;
    float alpha_mask  = 1.0;
    float leaf_height = 0.0;
    bool leaf_blade   = false;
    float spray_body  = 0.0;
    float3 clod_normal = 0.0;
    if (nature == particle_grass_clipping)
    {
        // A bent midrib, tapered edges and an oblique, sometimes split cut.
        // Keep all detail in blade space so it turns with the fragment.
        float seed = input.flipbook.w;
        float t = input.local.y * 0.5 + 0.5;
        float bend = (frac(seed * 17.3) - 0.5) * 2.4 * t * (1.0 - t);
        float x = input.local.x - bend;
        float half_width = lerp(0.28, 0.50, frac(seed * 31.7)) * (1.0 - 0.76 * t * t);
        float cut = t - 0.92 + x * (frac(seed * 8.9) - 0.5) * 0.36;
        float edge = max(abs(x) - half_width, max(cut, 0.055 - t - x * 0.07) * 3.0);
        if (seed > 0.57)
        {
            float side = seed > 0.78 ? -1.0 : 1.0;
            float second = abs(input.local.x - side * (t * 0.98 + 0.03) + bend * 0.38);
            edge = min(edge, max(second - 0.22 * (1.0 - t), max(0.085 - t, t - (0.48 + 0.3 * frac(seed * 13.4))) * 3.0));
        }
        float feather = clamp(fwidth(edge), 0.025, 1.0);
        alpha_mask = saturate(0.5 - edge / feather);
        falloff = 1.0;
        float rib = saturate(1.0 - abs(x) / max(half_width, 0.01));
        leaf_blade = true;
        leaf_height = 0.014 * rib;
        base_color *= lerp(0.70, 1.12, t) * (1.0 + rib * rib * 0.24);
    }
    else if (nature == particle_water_jet)
    {
        // A translucent centre and a sharper reflecting rim, feathered
        // over the outer pixel as the drop shrinks into the distance.
        float edge = clamp(fwidth(dist), 0.06, 0.7);
        falloff = (1.0 - smoothstep(1.0 - edge, 1.0, dist)) * (0.39 + 0.50 * dist * dist);
    }
    else if (is_spray_mode(nature))
    {
        bool liquid = nature == particle_water_spray;
        falloff     = 1.0;
        float2 motion = (input.clip_current.xy / max(input.clip_current.w, 1e-5) - input.clip_previous.xy / max(input.clip_previous.w, 1e-5)) * buffer_frame.resolution_render * 0.5;
        motion     *= 0.0025 / max(buffer_frame.delta_time_real, 0.001);
        alpha_mask  = spray_coverage(input.local, motion, input.flipbook.w, input.age_t, liquid, spray_body);
        // The authored opacity thins as the sheet spreads. The gaps that open in
        // it already do that, so the drops that remain keep more of their body.
        alpha_mask *= 1.7;
        if (!liquid)
            base_color *= lerp(0.70, 1.22, leaf_noise(input.local * float2(9.0, 15.0) + input.flipbook.w * 71.0));
    }
    else if (nature == particle_clod)
    {
        // A tumbling crumb with a broken outline and facets that catch the light.
        float seed   = input.flipbook.w * 83.0;
        float angle  = input.flipbook.w * 6.2831853 + input.age_t * (input.flipbook.w - 0.5) * 38.0;
        float2 q     = float2(input.local.x * cos(angle) - input.local.y * sin(angle), input.local.x * sin(angle) + input.local.y * cos(angle));
        q.y         *= lerp(1.0, 1.55, frac(input.flipbook.w * 7.7));
        float2 ring  = q / max(length(q), 0.001);
        float radius = 0.50 + 0.42 * leaf_noise(ring * 1.5 + seed) + 0.10 * leaf_noise(ring * 4.5 + seed);
        float inside = length(q) / radius;
        float edge   = clamp(fwidth(inside), 0.05, 0.8);
        falloff      = 1.0 - smoothstep(1.0 - edge, 1.0, inside);
        float2 facet = float2(leaf_noise(q * 2.7 + seed), leaf_noise(q * 2.7 + seed + 19.0)) - 0.5;
        clod_normal  = get_particle_normal(clamp(input.local * 0.8 + facet * 1.1, -0.68, 0.68));
        base_color  *= lerp(0.55, 1.20, leaf_noise(q * 3.4 + seed + 7.0));
    }
    else if (nature == 6u)
    {
        // Noise can only attenuate this outer feather. Skip both noise
        // evaluations if even a fully dense untextured puff would be discarded.
        float feather = 1.0 - smoothstep(0.76, 1.0, dist);
        float age = input.age_t;
        float displacement = 0.24 + age * 0.52;
        float densest = 1.0 - smoothstep(0.0, 0.98, dist - 0.5 * displacement);
        [branch] if (!textured && input.alpha * soft_factor * feather * densest < 0.000499)
        {
            discard;
            return (particle_output)0;
        }

        // Keep the density field attached to the puff. Shear its outer layers
        // around the core as it expands, without screen-space or frame jitter.
        float seed = input.flipbook.w;
        float angle = seed * 6.2831853 + (seed - 0.5) * age * (2.0 + 5.0 * dist);
        float2 q = float2(dot(input.local, float2(cos(angle), -sin(angle))),
                          dot(input.local, float2(sin(angle),  cos(angle))));
        float2 flow = q * 1.65 + float2(seed * 37.0, age * 0.85);
        float billow = leaf_noise(flow);
        float fold = leaf_noise(flow * 2.1 + float2(billow, -age));
        float density = lerp(billow, fold, 0.26);
        float radius = dist + (0.5 - density) * displacement;
        falloff = 1.0 - smoothstep(0.0, 0.98, radius);
        falloff *= feather;
        alpha_mask = lerp(1.0, smoothstep(0.12, 0.72, density), smoothstep(0.05, 0.85, age));
    }
    else if (nature >= 2u)
    {
        float phase = input.flipbook.w * 6.2831853;
        float seconds = max(input.nature_shape.y, 0.0);
        float angle = phase + seconds * (0.7 + input.flipbook.w);
        float2 q = float2(input.local.x * cos(angle) - input.local.y * sin(angle),
                          input.local.x * sin(angle) + input.local.y * cos(angle));
        falloff = 1.0;
        if ((nature == 2u || nature == 5u))
        {
            // blade outline, each leaf with its own width, taper and serration, around a slightly bent midrib
            float seed   = input.flipbook.w;
            float center = 0.08 * sin(q.y * 3.0 + phase);
            float dx     = q.x - center;
            float along  = q.y / 0.78; // minus one at the stem end, one at the tip
            float taper  = lerp(1.1, 2.0, frac(seed * 7.13));
            float width  = lerp(0.24, 0.42, seed) * saturate(1.0 - pow(abs(along), taper));
            width       *= 1.0 + 0.07 * sin(atan2(dx, q.y) * lerp(14.0, 28.0, frac(seed * 5.31)));
            float edge   = max(abs(dx) - width, abs(q.y) - 0.78);
            float aa     = max(fwidth(edge), 0.008);
            float blade  = 1.0 - smoothstep(-aa, aa, edge);
            float stem   = (1.0 - smoothstep(0.009, 0.025, abs(dx))) * (1.0 - smoothstep(0.80, 0.93, abs(q.y)));
            alpha_mask   = max(blade, stem);
            float vein   = exp(-abs(dx) * 110.0);
            float ribs   = pow(saturate(cos((q.y - abs(dx) * 0.8) * 22.0)), 6.0);

            // height over the blade in quad units: the halves rise from a creased midrib, the blade
            // cups or arches, the tip and rim curl, and the side veins stand slightly proud
            leaf_height = abs(dx) * 0.28 + dx * dx * lerp(-0.4, 0.7, frac(seed * 11.1)) + along * along * 0.07 + ribs * 0.012 - vein * 0.015;
            leaf_blade  = true;

            // Shade the ridges, rim and veins while retaining the blade's birth hue.
            if (alpha_mask > 0.001)
            {
                float2 nq    = q * 2.5 + seed * 37.0;
                float blotch = leaf_noise(nq) * 0.65 + leaf_noise(nq * 2.9 + 5.0) * 0.35;
                float rim    = smoothstep(-0.10, 0.0, edge);
                float3 tint  = base_color * lerp(1.06, 0.86, along * 0.5 + 0.5);
                tint         = lerp(tint, tint * 0.48, smoothstep(0.55, 0.85, blotch) * 0.85);
                tint         = lerp(tint, tint * 0.58, rim * 0.7);
                tint        *= 1.0 - 0.45 * pow(leaf_noise(q * 15.0 + seed * 91.0), 6.0);
                tint        *= 1.0 + vein * 0.18 - ribs * 0.06;
                if (input.nature_shape.y < -1.5)
                {
                    tint = lerp(tint, dot(tint, float3(0.3, 0.59, 0.11)) * float3(1.05, 1.0, 0.9), 0.3) * 1.12;
                }
                base_color = tint;
            }
        }
        else if (nature == 3u)
        {
            float2 tuft = q - float2(0, 0.12);
            float r = length(tuft);
            float a = atan2(tuft.y, tuft.x);
            float filament = pow(abs(cos(a * 7.0 + phase)), 22.0);
            float halo = exp(-r * r * 9.0);
            float stem = exp(-q.x * q.x * 1800.0) * (1.0 - smoothstep(0.25, 0.65, abs(q.y + 0.15)));
            alpha_mask = saturate(halo * (0.12 + 0.8 * filament) + stem * 0.65);
        }
        else if (nature == 4u)
        {
            float freq  = 1.7 + 1.5 * input.flipbook.w;
            float pulse = pow(0.5 + 0.5 * sin(seconds * freq + phase), 3.5);
            float r2    = dot(q, q);
            float core  = exp(-r2 * 42.0);
            float halo  = exp(-r2 * 6.5) * 0.30;
            alpha_mask  = saturate((core + halo) * (0.14 + 0.86 * pulse));
            base_color  = lerp(base_color, float3(1.0, 1.0, 0.82), saturate(core * 0.75));
        }
    }
    if (input.emissive_shape.x > 0.5)
    {
        float3 flame_color;
        falloff     = 1.0;
        alpha_mask  = exhaust_flame(input.local, input.flipbook.w, input.age_t, flame_color);
        base_color *= flame_color;
    }
    else if (input.emissive_shape.y > 0.5)
    {
        // Molten metal grain with a bright leading head and a tapering incandescent streak behind it.
        float along = input.local.x * 0.5 + 0.5;
        float tail  = smoothstep(0.0, 0.72, along) * (1.0 - smoothstep(0.72, 1.0, along));
        float core  = exp(-input.local.y * input.local.y * 55.0) * tail;
        float head  = exp(-((input.local.x - 0.45) * (input.local.x - 0.45) * 18.0 + input.local.y * input.local.y * 24.0));
        alpha_mask  = saturate(core + head * 0.85);
        base_color  = lerp(base_color, float3(1.0, 0.98, 0.90), saturate(head * 0.75));
    }
    if (textured)
    {
        // rotate the sample coords so each particle shows the texture at its own angle
        float2 r_xy   = float2(input.local.x * input.rot.x - input.local.y * input.rot.y,
                               input.local.x * input.rot.y + input.local.y * input.rot.x);
        float2 tex_uv = r_xy * 0.5 + 0.5;

        // churn, drag the sample coords around with a scrolling field so the inside of the puff boils
        // while its outline holds, a still texture can only rotate and scale which is what makes smoke
        // read as ambient fog no matter how good the flow field moving it is
        if (input.churn > 0.0)
        {
            // the per particle seed offsets the phase, without it every puff in the plume boils in step
            float  t    = (float)buffer_frame.time * churn_speed + input.flipbook.w * 6.28318530718;
            float2 w    = tex_uv * churn_frequency;
            float2 warp = float2(sin(w.y + t)       + cos(w.x * 1.7 - t * 0.8),
                                 sin(w.x * 1.3 - t) + cos(w.y * 0.8 + t * 0.9));

            // the boil coarsens as the puff expands and its fine structure is torn apart
            tex_uv = saturate(tex_uv + warp * input.churn * (0.6 + input.age_t * 0.7));
        }

        float rows    = max(input.flipbook.x, 1.0);
        float columns = max(input.flipbook.y, 1.0);
        float frames  = rows * columns;
        float4 sample;
        if (frames > 1.0)
        {
            // Inset inside each tile so bilinear filtering never bleeds neighboring atlas cells.
            float2 cell_uv = lerp(0.015, 0.985, saturate(tex_uv));
            if (input.flipbook.z > 0.0 && input.flipbook.z < 0.05)
            {
                // Static random tile variant per particle (e.g., snowflake or spray droplet atlas).
                float frame_index  = floor(frac(input.flipbook.w * 0.9999) * frames);
                float column_index = fmod(frame_index, columns);
                float row_index    = floor(frame_index / columns);
                float2 uv0         = (cell_uv + float2(column_index, row_index)) / float2(columns, rows);
                sample             = tex.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv0, 0);
            }
            else
            {
                // Smoothly blended flipbook playback: looping at fps when >= 0.05, or once over life when 0.
                float seconds        = max(input.nature_shape.y, 0.0);
                bool  looping        = input.flipbook.z >= 0.05;
                float frame_pos      = looping ? fmod(seconds * input.flipbook.z + input.flipbook.w * frames, frames) : saturate(input.age_t) * (frames - 1.0);
                float frame0         = floor(frame_pos);
                float frame1         = looping ? fmod(frame0 + 1.0, frames) : min(frame0 + 1.0, frames - 1.0);
                float blend          = frac(frame_pos);
                float2 uv0           = (cell_uv + float2(fmod(frame0, columns), floor(frame0 / columns))) / float2(columns, rows);
                float2 uv1           = (cell_uv + float2(fmod(frame1, columns), floor(frame1 / columns))) / float2(columns, rows);
                float4 s0            = tex.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv0, 0);
                float4 s1            = tex.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv1, 0);
                sample               = lerp(s0, s1, blend);
            }
        }
        else
        {
            sample = tex.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), tex_uv, 0);
        }

        base_color   *= sample.rgb;
        alpha_mask    = sample.a;
        // Procedural multi-octave wispy erosion for distant/demoted smoke & dust billboards so they never look like repeating cotton sprites
        if (input.churn > 0.0)
        {
            // Erosion multiplies alpha by a number in [0, 1]. Transparent
            // texels on the smoke atlas cannot become visible here.
            if (nature <= 1u && alpha_mask * input.alpha * soft_factor * falloff <= alpha_cutoff)
                discard;
            float2 wuv   = tex_uv * 3.8 + float2(input.flipbook.w * 29.3, input.age_t * 1.4);
            float  wisp  = leaf_noise(wuv) * 0.65 + leaf_noise(wuv * 2.4 + 4.1) * 0.35;
            alpha_mask  *= smoothstep(0.16 + input.age_t * 0.18, 0.78, wisp);
        }
    }

    // Only blades use relief. The flat emitter mode is uniform across each
    // primitive, so these derivatives still run together before alpha discard.
    float3 dpdx = 0.0, dpdy = 0.0;
    float relief_dx = 0.0, relief_dy = 0.0;
    [branch] if (is_leaf_mode(nature) || nature == particle_grass_clipping)
    {
        dpdx = ddx(input.position_world);
        dpdy = ddy(input.position_world);
        float local_rate = length(ddx(input.local)) + length(ddy(input.local));
        float relief = leaf_height * (length(dpdx) + length(dpdy)) / max(local_rate, 1e-6);
        relief_dx = ddx(relief);
        relief_dy = ddy(relief);
    }

    // Discard near-transparent quad margin pixels AFTER screen derivatives and BEFORE lighting / RT shadow rays.
    float alpha = saturate(alpha_mask * input.alpha * soft_factor * falloff);
    if (alpha <= alpha_cutoff)
    {
        discard;
        return (particle_output)0;
    }

#if defined(API_D3D12) && !defined(API_METAL) && defined(RAY_TRACING_ENABLED)
    // Derivatives are complete. Thin rain streaks leave many helper lanes
    // which can now skip lighting, shadow traversal and fog.
    if (IsHelperLane())
        return (particle_output)0;
#endif
    uint lighting_mode = (uint)round(input.render_params.y);
    float3 lit_color = base_color;
    if (lighting_mode == particle_lighting_lit && is_spray_mode(nature))
    {
        lit_color = spray_lighting(input, base_color, spray_body, nature == particle_water_spray);
    }
    else if (lighting_mode == particle_lighting_lit)
    {
        Surface surface = build_particle_surface(input.position_world, base_color, uint2(pixel), input.local);
        if (nature == particle_water_jet)
        {
            surface.flags = 1u << 13;
            surface.ior = 1.333;
            surface.F0 = 0.02037;
            surface.albedo *= 0.57;
            surface.roughness = 0.23;
            surface.roughness_alpha = surface.roughness * surface.roughness;
        }
        if (input.surface_data.w < 0.0 && dot(input.surface_data.xyz, input.surface_data.xyz) > 0.5)
        {
            surface.normal = input.surface_data.xyz;
            surface.bent_normal = input.surface_data.xyz;
        }
        if (nature == particle_clod)
            surface.normal = surface.bent_normal = clod_normal;
        float translucency = 0.0;
        if (leaf_blade)
        {
            float3 face = surface.normal;
            float3 r1   = cross(dpdy, face);
            float3 r2   = cross(face, dpdx);
            float det   = dot(dpdx, r1);
            float3 grad = sign(det) * (relief_dx * r1 + relief_dy * r2);
            surface.normal          = safe_normalize(abs(det) * face - grad, face);
            surface.bent_normal     = face;
            surface.roughness       = nature == 5u || input.nature_shape.y < -1.5 ? 0.8 : 0.55; // waxy top only on fresh leaves
            surface.roughness_alpha = surface.roughness * surface.roughness;
            surface.occlusion       = lerp(0.3, 1.0, saturate(input.render_params.z)); // open sky fraction, a covered leaf still gets the bounce
            translucency            = leaf_translucency;
        }
        bool shadow_cached = nature == 6u && input.nature_shape.y < 0.0;
        lit_color = evaluate_particle_lighting(surface, translucency, nature == 5u, input.surface_data, input.nature_shape.zw, shadow_cached);
        if (nature == 6u)
        {
            // Thin vapor scatters a fraction of the incident light. Roll off
            // unoccluded sky fill in dark interiors without clipping its hue.
            float peak_nits = radiometric_to_photometric(max(lit_color.r, max(lit_color.g, lit_color.b)));
            lit_color *= 0.25 / (1.0 + peak_nits * get_effective_exposure());
        }
    }
    else if (lighting_mode == particle_lighting_emissive)
    {
        lit_color = base_color * max(input.render_params.z, 1.0);
        if (input.emissive_shape.x > 0.5)
            lit_color *= lerp(1.0, 0.22, smoothstep(0.20, 1.0, input.age_t));
    }

    float camera_distance = distance(input.position_world, get_camera_position());
    float2 fog_resolution;
    tex_depth.GetDimensions(fog_resolution.x, fog_resolution.y);
    FogTransport fog = sample_fog_volume(render_uv_to_screen_uv(input.position.xy / fog_resolution), camera_distance);
    uint blend_mode = (uint)round(input.render_params.x);
    lit_color *= fog.transmittance;
    if (blend_mode != particle_blend_additive)
        lit_color += fog.scattering;
    particle_output result;
    float2 velocity       = input.clip_current.xy / max(input.clip_current.w, 1e-5) - input.clip_previous.xy / max(input.clip_previous.w, 1e-5);
    float luma            = dot(lit_color, float3(0.2126f, 0.7152f, 0.0722f));
    float visual_strength = blend_mode == particle_blend_additive
        ? saturate(alpha * (0.5f + luma))
        : saturate(alpha);
    // Per-target blend: RT1 blends xy velocity by vel_weight (preserving zw), RT2 takes Max in RG.
    // Visible cores (including bright additive dust motes & sparks) write pure particle velocity,
    // while .g records this frame's particle mask so vacated pixels reject stale history next frame.
    float vel_weight      = smoothstep(0.06f, 0.16f, visual_strength);
    float reactivity      = smoothstep(0.01f, 0.18f, visual_strength);
    result.color          = float4(lit_color, alpha);
    result.velocity       = float4(velocity, 0.0f, vel_weight);
    result.reactivity     = float4(reactivity, reactivity, 0.0f, 0.0f);
    if (blend_mode == particle_blend_additive)
    {
        result.color = float4(lit_color * alpha, 0.0f);
    }
    else if (blend_mode == particle_blend_premultiplied)
    {
        result.color.rgb *= alpha;
    }
    return result;
}

#endif
