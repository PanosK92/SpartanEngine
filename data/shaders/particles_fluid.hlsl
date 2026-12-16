/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// The smoke fluid solver.
//
// Smoke is carried by air, and air around a car is anything but still: the tread drags a layer of it
// around the tire, the body shoves it aside and pulls a wake in behind, hot gas climbs through it and
// every one of those motions folds the others over. Particles pushed by a handful of analytic vortices
// cannot do that, each parcel only knows about the formulas and never about its neighbours, which is
// why a plume made of them reads as separate puffs. Here the air itself is solved on a grid as an
// incompressible fluid, so whatever stirs it stirs all the smoke standing in it at once.
//
// one step, in the order the kernels run:
//   advect      carries last frame's velocity and smoke along the flow, then adds heat lift, the
//               emitters and the drag of the surfaces the air touches
//   vorticity   measures how much the air is spinning
//   confine     hands back the small eddies the advection smeared out
//   divergence  measures where the air is being squeezed or pulled apart, solids included
//   pressure    relaxes the pressure that undoes it, run several times
//   project     removes the pressure gradient, which leaves a flow that goes around things

#include "common.hlsl"
#include "common_particle_fluid.hlsl"

Texture3D<float4> tex_fluid_aux      : register(t53); // vorticity kernels: xyz = curl, w = its length, pressure kernels: r = divergence, g = wall mask
Texture3D<float>  tex_fluid_pressure : register(t54);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fluid_velocity_uav : register(u77);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fluid_scalar_uav   : register(u78);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fluid_aux_uav      : register(u79);
[[vk::image_format("unknown")]] RWTexture3D<float>  tex_fluid_pressure_uav : register(u80);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fluid_color_uav    : register(u82);

// keep in sync with the record layout of particle_fluid in ParticleFluid.h and Renderer::Pass_Particles_Fluid
static const uint fluid_wheel_offset  = 16u;
static const uint fluid_source_offset = 32u;

// the share of the wind the air near the ground actually moves with, matches what the particles take
static const float fluid_wind_influence   = 0.35f;
// how fast stirred air comes back to rest, the eddies of a burnout die down over a few seconds
static const float fluid_settle_rate      = 0.22f;
// heat is stored as the lift it gives in metres per second squared, it mixes away as the plume entrains
// cold air and the grid already does that on its own, so this is only what radiates and conducts
static const float fluid_cooling_rate     = 1.1f;
// smoke thins as it spreads below what the grid can hold, this is the tail of that
static const float fluid_dissipation_rate = 0.14f;
// the emitters hand over the smoke their particles would have carried, a parcel thins out by fading over
// its life while the grid keeps what it is given, this is the share of it that stays visible
static const float fluid_source_gain      = 0.38f;
// seconds over which the age that drives the detail noise runs from zero to one
static const float fluid_age_span         = 6.0f;
// vorticity confinement, scales the force that spins existing eddies back up
static const float fluid_confinement      = 3.0f;
// thickness in cells of the layer of air a surface carries with it
static const float fluid_boundary_cells   = 1.6f;
// the gap between a tread and its arch in cells, narrower than the grid can hold air in and the tire would
// be sealed in, and how far past the faces of the tire the arch runs in metres
static const float fluid_arch_cells       = 1.3f;
static const float fluid_arch_reach       = 0.30f;
// how fast the air in that layer takes up the speed of the surface, per second at the surface itself
static const float fluid_grip_ground      = 3.0f;
static const float fluid_grip_body        = 16.0f;
static const float fluid_grip_wheel       = 9.0f;
static const float fluid_speed_max        = 55.0f;
// wall mask, one bit per neighbour that is solid, and one for a cell that is solid itself
static const uint  fluid_mask_solid       = 64u;

static const int3 fluid_neighbours[6] =
{
    int3(-1, 0, 0), int3(1, 0, 0),
    int3(0, -1, 0), int3(0, 1, 0),
    int3(0, 0, -1), int3(0, 0, 1)
};

bool fluid_in_grid(int3 cell)
{
    return all(cell >= 0) && all(cell < int3(fluid_resolution));
}

float fluid_neighbour_pressure(int3 cell, uint i, uint mask, float centre)
{
    int3 neighbour = cell + fluid_neighbours[i];
    // D3D texture loads already yield zero beyond an open face.
#if !defined(API_D3D12)
    if (!fluid_in_grid(neighbour) && (mask & (1u << i)) == 0u)
        return 0.0f;
#endif
    return (mask & (1u << i)) != 0u ? centre : tex_fluid_pressure.Load(int4(neighbour, 0));
}

float3 fluid_cell_center(uint3 cell)
{
    return fluid_origin() + (float3(cell) + 0.5f) * fluid_cell_size();
}

float3 fluid_ambient_velocity()
{
    return buffer_frame.wind * fluid_wind_influence;
}

#if defined(FLUID_ADVECT)

struct FluidSolid
{
    float  distance; // metres to the nearest surface, negative inside it
    float3 velocity; // of that surface at this point
    float  grip;     // how fast the air touching it is brought up to its speed, per second
    bool   ground;
    float3 air_motion; // displacement flow ahead of and behind passing cars
    uint   wheel;      // nearest tread in range, zero outside the wheel arches
};

#include "particle_fluid_obstacles.hlsl"

float fluid_box_distance(float3 local, float3 extents)
{
    float3 q = abs(local) - extents;
    return length(max(q, 0.0f)) + min(max(q.x, max(q.y, q.z)), 0.0f);
}

// The pressure solve sees a moving solid once it occupies a cell. A fast
// bumper can cross several cells in a frame, so push the incoming smoke around
// its leading edge during the trace too. The broad side leads during a drift.
float3 fluid_body_flow(ParticleFluidRecord shape, float3 velocity, float3 rel)
{
    float3 up = shape.c.xyz;
    float3 planar = velocity - up * dot(up, velocity);
    float speed = length(planar);
    if (speed < 0.5f)
        return 0.0f;

    float3 travel = planar / speed;
    float3 across = cross(up, travel);
    float2 heading = abs(float2(dot(travel, shape.b.xyz), dot(travel, shape.d.xyz)));
    float2 extents = float2(shape.b.w, shape.d.w);
    float front = dot(heading, extents);
    float width = dot(heading.yx, extents);
    float x = dot(rel, across);
    float y = dot(rel, up);
    float z = dot(rel, travel);
    float wind = min(speed, fluid_speed_max);
    float reach = 1.0f + wind * 0.045f;
    float3 flow = 0.0f;
    if (abs(z - front) < reach)
    {
        float nose = 1.0f - smoothstep(0.0f, reach, abs(z - front));
        nose *= 1.0f - smoothstep(width, width + 0.8f, abs(x));
        nose *= 1.0f - smoothstep(shape.c.w, shape.c.w + 0.7f, abs(y));
        // Widen the stagnation region for long steps so tracing back cannot
        // pull smoke from the other side of the bumper.
        float centre = max(0.2f, 0.70f * wind * pass_float(pass_particles_fluid::delta_time));
        float side = x * rsqrt(x * x + centre * centre);
        float lift = smoothstep(-shape.c.w * 0.6f, shape.c.w, y);
        flow = (across * side * 0.65f + up * lift * 0.52f) * nose;
    }

    // Opposite circulation on the two separated shear layers. Close to the
    // road the pair spreads smoke outwards, then rolls it up the sides.
    float behind = -z - front;
    float wake_length = min(2.0f + wind * 0.16f, 7.0f);
    if (behind > -0.5f && behind < wake_length)
    {
        float wake = smoothstep(-0.5f, 0.2f, behind) * (1.0f - smoothstep(0.0f, wake_length, behind));
        float core = max(0.38f, shape.c.w * 0.95f) + max(behind, 0.0f) * 0.10f;
        [unroll]
        for (int side = -1; side <= 1; side += 2)
        {
            float2 radial = float2(x - side * width * 0.80f, y + shape.c.w * 0.28f) / core;
            float profile = exp(-dot(radial, radial));
            flow += (up * radial.x - across * radial.y) * (side * profile * wake * 0.28f);
        }
    }
    return flow * wind;
}

FluidSolid fluid_solid_at(float3 position)
{
    FluidSolid solid = (FluidSolid)0;
    float4 plane   = pass_float4(pass_particles_fluid::ground_plane);
    solid.distance = dot(plane.xyz, position) + plane.w;
    solid.velocity = 0.0f;
    solid.grip     = fluid_grip_ground;
    solid.ground   = true;

    // the wheels, and around each of them the arch the body leaves for it, which is the wheel grown by
    // the gap the tire turns in, long enough across to come out through the side of the car
    float arch        = 1e6f;
    float arch_gap    = max(0.10f, fluid_cell_size() * fluid_arch_cells);
    float nearest     = fluid_cell_size() * 4.0f;
    uint  wheel_count = pass_uint(pass_particles_fluid::wheel_count);
    [loop]
    for (uint w = 0u; w < wheel_count; w++)
    {
        ParticleFluidRecord wheel = particle_fluid_scene[fluid_wheel_offset + w];
        float3 rel    = position - wheel.a.xyz;
        float  reach  = wheel.a.w + wheel.b.w + max(fluid_cell_size() * 4.0f, fluid_arch_reach);
        if (dot(rel, rel) > reach * reach)
            continue;

        float  along  = dot(rel, wheel.b.xyz);
        float3 radial = rel - wheel.b.xyz * along;
        float2 q      = float2(length(radial) - wheel.a.w, abs(along) - wheel.b.w);
        float  d      = length(max(q, 0.0f)) + min(max(q.x, q.y), 0.0f);
        if (d < nearest)
        {
            nearest = d;
            solid.wheel = fluid_wheel_offset + w;
        }
        if (d < solid.distance)
        {
            // The cylinder's normal motion is the hub velocity alone. Putting
            // spin in solid cells turns tangential motion into large normal
            // impulses at voxel steps. Apply the rotating boundary below.
            solid.distance = d;
            solid.velocity = wheel.c.xyz;
            solid.grip     = fluid_grip_wheel;
            solid.ground   = false;
        }

        float2 q_arch = q - float2(arch_gap, fluid_arch_reach);
        arch          = min(arch, length(max(q_arch, 0.0f)) + min(max(q_arch.x, q_arch.y), 0.0f));
    }

    // the bodies, a box each with the arches hollowed out of it, a box without them would bury the tires
    // and one cut away along its whole length would be a duct for the treads to blow smoke forward through
    uint body_count = pass_uint(pass_particles_fluid::body_count);
    [loop]
    for (uint b = 0u; b < body_count; b++)
    {
        ParticleFluidRecord shape  = particle_fluid_scene[fluid_body_offset + b * 2u];
        float3 rel   = position - shape.a.xyz;
        float3 local = float3(dot(rel, shape.b.xyz), dot(rel, shape.c.xyz), dot(rel, shape.d.xyz));
        if (abs(local.y) > shape.c.w + 2.0f)
            continue;

        // Only cut away the outer, lower part of a body. Another car's
        // nearby wheel must never open a hole through the passenger cell.
        float cut = max(arch, max(shape.b.w * 0.55f - abs(local.x), local.y - shape.c.w * 0.12f));
        float d = max(fluid_box_distance(local, float3(shape.b.w, shape.c.w, shape.d.w)), -cut);
        ParticleFluidRecord motion = particle_fluid_scene[fluid_body_offset + b * 2u + 1u];
        if (d > 0.0f && d < 7.5f)
            solid.air_motion += fluid_body_flow(shape, motion.a.xyz, rel);
        if (d < solid.distance)
        {
            solid.distance = d;
            solid.velocity = motion.a.xyz + cross(motion.b.xyz, position - motion.c.xyz);
            solid.grip     = fluid_grip_body;
            solid.ground   = false;
        }
    }

    fluid_scene_obstacles(position, solid);
    return solid;
}

float3 fluid_previous_uvw(float3 position)
{
    return (position - pass_float3(pass_particles_fluid::origin_previous)) / fluid_size();
}

// Pressure prevents flow into neighbouring solid cells. A long trace can
// cross an entire wall in one step, so clip it against the previous mask.
float3 fluid_clip_trace(float3 position, float3 from)
{
    float3 step_cells = abs(from - position) / fluid_cell_size();
    float distance_cells = max(step_cells.x, max(step_cells.y, step_cells.z));
    if (distance_cells <= 1.0f)
        return from;

    uint steps = min(24u, (uint)ceil(distance_cells));
    float3 delta = (from - position) / (float)steps;
    [loop]
    for (uint i = 1u; i < steps; ++i)
    {
        float3 point_uvw = fluid_previous_uvw(position + delta * i);
        int3 cell = int3(floor(point_uvw * float3(fluid_resolution)));
        if (fluid_in_grid(cell) && tex_fluid_velocity.Load(int4(cell, 0)).w > 0.5f)
            return position + delta * (i - 1u);
    }
    return from;
}

// what stood at a point last frame, anything from beyond the grid arrives as clean ambient air
float3 fluid_previous_velocity(float3 position, float3 ambient)
{
    float3 uvw = fluid_previous_uvw(position);
    if (!all(isfinite(uvw)) || any(uvw < 0.0f) || any(uvw > 1.0f))
    {
        return ambient;
    }

    float3 velocity = tex_fluid_velocity.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw, 0.0f).xyz;
    return all(isfinite(velocity)) ? velocity : ambient;
}

float4 fluid_previous_scalar(float3 position)
{
    float3 uvw = fluid_previous_uvw(position);
    if (!all(isfinite(uvw)) || any(uvw < 0.0f) || any(uvw > 1.0f))
    {
        return 0.0f;
    }

    float4 scalar = tex_fluid_scalar.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw, 0.0f);
    return all(isfinite(scalar)) ? scalar : 0.0f;
}

float3 fluid_previous_color(float3 position)
{
    float3 uvw = fluid_previous_uvw(position);
    if (!all(isfinite(uvw)) || any(uvw < 0.0f) || any(uvw > 1.0f))
    {
        return float3(0.85f, 0.85f, 0.85f);
    }

    float3 color = tex_fluid_color.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw, 0.0f).rgb;
    return all(isfinite(color)) ? saturate(color) : float3(0.85f, 0.85f, 0.85f);
}

float fluid_free_density(int3 cell)
{
    float4 sample_value = tex_fluid_scalar.Load(int4(cell, 0));
    return max(sample_value.r - sample_value.a, 0.0f);
}

// Linear interpolation adds diffusion proportional to f * (1 - f) on
// each axis. Undo part of that error on occupied cells only, limiting
// the correction to the previous neighbourhood so wisps cannot ring.
float fluid_transport_density(float3 from, float density)
{
    float3 grid = fluid_previous_uvw(from) * float3(fluid_resolution) - 0.5f;
    int3 cell = int3(round(grid));
    if (any(cell < 1) || any(cell >= int3(fluid_resolution) - 1))
        return density;

    float centre = fluid_free_density(cell);
    float low = min(centre, density);
    float high = max(centre, density);
    float3 f = frac(grid);
    float correction = 0.0f;
    [unroll]
    for (uint axis = 0u; axis < 3u; ++axis)
    {
        float a = fluid_free_density(cell + fluid_neighbours[axis * 2u]);
        float b = fluid_free_density(cell + fluid_neighbours[axis * 2u + 1u]);
        low = min(low, min(a, b));
        high = max(high, max(a, b));
        correction += f[axis] * (1.0f - f[axis]) * (2.0f * centre - a - b);
    }
    return clamp(density + correction * 0.25f, low, min(high, density * 1.25f));
}

// Smoke clinging to a tire travels with the moving hub and rotates in the
// axle frame. Only this part uses the circular trace. As it peels away it
// joins the free density and is transported by the air on subsequent steps.
float fluid_tread_transport(uint wheel_id, float3 position, float dt, bool history,
                            inout float3 velocity, inout float4 scalar, inout float3 color_rgb)
{
    ParticleFluidRecord wheel = particle_fluid_scene[wheel_id];
    float3 up = pass_float4(pass_particles_fluid::ground_plane).xyz;
    float3 axis = wheel.b.xyz;
    float3 rel = position - wheel.a.xyz;
    float along = dot(rel, axis);
    float3 radial = rel - axis * along;
    float r = max(length(radial), 0.001f);
    float radius = wheel.a.w;
    float spin = wheel.c.w;
    float speed = abs(spin) * radius;
    float hub_speed = length(wheel.c.xyz);
    float capture = saturate((speed - 1.4f) / (speed + 5.5f));
    float rate = sign(spin) * min(abs(spin) * capture * 0.26f, 7.6f);
    float3 tangent = cross(axis, radial) / r;
    float crown = dot(radial, up) / r;
    float climbing = dot(tangent, up) * sign(spin);
    float2 gap = float2(abs(r - radius), max(abs(along) - wheel.b.w, 0.0f));
    float shell = 1.0f - smoothstep(1.25f, 3.25f, length(gap) / fluid_cell_size());
    shell *= smoothstep(0.25f * radius, 0.75f * radius, r);

    // Crossflow strips the tread earlier during a high speed slide. Smoke
    // releases on lockup, reversal or approach to the crown. Surface drag
    // still accelerates clean air when the tire rolls through an old cloud.
    float exposure = saturate((hub_speed + abs(dot(wheel.c.xyz, axis))) / 44.0f);
    float attached = shell * smoothstep(-0.60f, -0.12f, climbing);
    attached *= 1.0f - smoothstep(0.28f, 0.94f, crown + exposure * 0.48f);
    attached *= smoothstep(0.2f, 2.4f, abs(rate));
    float3 shoulder = axis * wheel.d.x;
    float3 surface_flow = tangent * (rate * radius);
    float tangential_slip = rate * radius - dot(velocity - wheel.c.xyz * 0.12f, tangent);
    velocity += tangent * tangential_slip * (1.0f - exp(-fluid_grip_wheel * dt)) * attached;
    if (history)
    {
        float sine, cosine;
        sincos(rate * dt, sine, cosine);
        float3 departure = position - wheel.c.xyz * dt + radial * (cosine - 1.0f) - tangent * (r * sine);
        departure -= shoulder * (0.32f * capture * dt);
        float4 previous = fluid_previous_scalar(departure);
        float carried = min(previous.r, previous.a);
        if (carried > 0.0001f)
        {
            float retain = exp(-(0.75f + (1.0f - attached) * 28.0f) * dt);
            float detached = carried * (1.0f - retain);
            float3 release = surface_flow * 0.64f + shoulder * 0.75f + wheel.c.xyz * 0.12f;
            velocity = lerp(velocity, release, 1.0f - exp(-detached * 1.4f));
            color_rgb = lerp(color_rgb, fluid_previous_color(departure), carried / (scalar.r + carried));
            scalar.r += carried;
            scalar.a = carried * retain;
            scalar.g = max(scalar.g, min(previous.g, detached * 12.0f));
        }
    }

    // Only fresh smoke on the lower part of the wheel can attach.
    return 0.80f * capture * shell * (1.0f - smoothstep(-0.55f, 0.10f, crown)) * (1.0f - exposure * 0.62f);
}

[numthreads(8, 8, 4)]
void main_cs(uint3 id : SV_DispatchThreadID)
{
    if (any(id >= fluid_resolution))
    {
        return;
    }

    float  h        = fluid_cell_size();
    float  dt       = pass_float(pass_particles_fluid::delta_time);
    bool   history  = pass_bool(pass_particles_fluid::history_valid);
    float3 position = fluid_cell_center(id);
    float3 ambient  = fluid_ambient_velocity();

    FluidSolid solid = fluid_solid_at(position);
    if (solid.distance < 0.0f)
    {
        // the filter reads across the surface, a floor holding nothing would bleed the smoke lying on
        // it away one sample at a time, so the ground keeps a copy of what rests on top of it
        float4 resting       = 0.0f;
        float3 resting_color = float3(0.85f, 0.85f, 0.85f);
        if (solid.ground && history && solid.distance >= -h)
        {
            float3 normal = pass_float4(pass_particles_fluid::ground_plane).xyz;
            float3 above  = position + normal * (floor(-solid.distance / h) + 1.0f) * h;
            resting       = fluid_previous_scalar(above);
            resting.r    -= resting.a;
            resting.a     = 0.0f;
            resting_color = fluid_previous_color(above);
        }

        tex_fluid_velocity_uav[id] = float4(solid.velocity, 1.0f);
        tex_fluid_scalar_uav[id]   = resting;
        tex_fluid_color_uav[id]    = float4(resting_color, 1.0f);
        return;
    }

    // semi lagrangian, follow the flow back to where this parcel of air came from and take what was
    // there, a midpoint step so a parcel going around a tire is traced around it rather than through it
    float3 velocity  = ambient;
    float4 scalar    = 0.0f;
    float3 color_rgb = float3(0.85f, 0.85f, 0.85f);
    if (history)
    {
        float3 v0   = fluid_previous_velocity(position, ambient);
        float3 v1   = fluid_previous_velocity(position - v0 * dt * 0.5f, ambient);
        float3 from = fluid_clip_trace(position, position - (v1 + solid.air_motion) * dt);
        velocity    = fluid_previous_velocity(from, ambient);
        scalar      = max(fluid_previous_scalar(from), 0.0f);
        color_rgb   = fluid_previous_color(from);
        // The tread fraction has a separate departure point.
        scalar.r    = max(scalar.r - scalar.a, 0.0f);
        scalar.a    = 0.0f;
        [branch]
        if (scalar.r > 0.0005f && solid.distance > h)
        {
            float density = fluid_transport_density(from, scalar.r);
            scalar.b *= density / scalar.r;
            scalar.r = density;
        }
    }

    // The jet first spreads along the ground, then lifts as it clears the tire.
    float age = scalar.b * fluid_age_span / max(scalar.r, 0.0001f);
    float ground_gap = dot(pass_float4(pass_particles_fluid::ground_plane), float4(position, 1.0f));
    float lift = max(smoothstep(0.06f, 0.50f, age), smoothstep(0.08f, 0.45f, ground_gap));
    velocity.y += scalar.g * lerp(0.30f, 1.0f, lift) * dt;
    scalar.g   *= exp(-fluid_cooling_rate * dt);

    velocity += solid.air_motion * (1.0f - exp(-3.5f * dt));
    velocity = lerp(ambient, velocity, exp(-fluid_settle_rate * dt));

    // The carried fraction stays young until released into the air.
    scalar.b += scalar.r * dt / fluid_age_span;
    float capture = 0.0f;
    if (solid.wheel != 0u)
        capture = fluid_tread_transport(solid.wheel, position, dt, history, velocity, scalar, color_rgb);

    float fade = fluid_dissipation_rate + pass_float(pass_particles_fluid::fade_rate);
    scalar.rba *= exp(-fade * dt);

    // emitters
    uint source_count = pass_uint(pass_particles_fluid::source_count);
    [loop]
    for (uint s = 0u; s < source_count; s++)
    {
        ParticleFluidRecord source = particle_fluid_scene[fluid_source_offset + s];

        // the emitter travelled from d to a over the step, depositing along the whole segment keeps a
        // fast car from laying a row of separate blobs
        float3 start   = source.d.xyz;
        float3 travel  = source.a.xyz - start;
        float  length2 = dot(travel, travel);
        float  along   = length2 > 1e-8f ? saturate(dot(position - start, travel) / length2) : 1.0f;
        float3 delta   = position - (start + travel * along);
        float  radius  = source.a.w;
        float  d2      = dot(delta, delta) / (radius * radius);
        if (d2 > 9.0f)
        {
            continue;
        }

        // divided by the volume of the kernel, so what arrives is the same whatever its width
        float  falloff    = exp(-0.5f * d2);
        float  volume     = 15.75f * radius * radius * radius + sqrt(length2) * 6.283f * radius * radius;
        float  deposit    = source.b.w * fluid_source_gain * dt * falloff / volume;
        float3 source_rgb = saturate(float3(source.c.y, source.c.w, source.d.w));
        float  old_d      = scalar.r;

        scalar.r += deposit;
        color_rgb = (color_rgb * old_d + source_rgb * deposit) / max(scalar.r, 0.0001f);
        // A negative coupling marks tire smoke. Exhaust and other sources
        // pass the same wheel without being picked up by the tread.
        float bound = source.c.z < 0.0f ? capture : 0.0f;
        scalar.a += deposit * bound;
        scalar.g  = max(scalar.g, source.c.x * falloff);
        velocity  = lerp(velocity, source.b.xyz, 1.0f - exp(-falloff * abs(source.c.z) * (1.0f - bound) * dt));
    }

    // no slip for the ground and translating surfaces
    float layer = fluid_boundary_cells * h;
    if (solid.distance < layer)
    {
        float touch = 1.0f - solid.distance / layer;
        velocity    = lerp(velocity, solid.velocity, 1.0f - exp(-solid.grip * touch * touch * dt));
    }

    // the open faces let ambient air in and the flow out without a wall to bounce off
    float3 size  = fluid_size();
    float3 local = position - fluid_origin();
    float  edge  = min(min(local.x, size.x - local.x), min(local.z, size.z - local.z));
    edge         = min(edge, size.y - local.y);
    velocity     = lerp(velocity, ambient, (1.0f - saturate(edge / (4.0f * h))) * saturate(dt * 8.0f));

    float speed = length(velocity);
    if (speed > fluid_speed_max)
    {
        velocity *= fluid_speed_max / speed;
    }

    if (!all(isfinite(velocity)))
    {
        velocity = ambient;
    }

    if (!all(isfinite(scalar)) || scalar.r < 0.0005f)
    {
        scalar.rba = 0.0f;
        if (!isfinite(scalar.g))
        {
            scalar.g = 0.0f;
        }
    }

    if (!all(isfinite(color_rgb)))
    {
        color_rgb = float3(0.85f, 0.85f, 0.85f);
    }

    tex_fluid_velocity_uav[id] = float4(velocity, 0.0f);
    tex_fluid_scalar_uav[id]   = scalar;
    tex_fluid_color_uav[id]    = float4(saturate(color_rgb), 1.0f);
}

#elif defined(FLUID_VORTICITY)

float3 fluid_load_velocity(int3 cell)
{
    return tex_fluid_velocity.Load(int4(clamp(cell, 0, int3(fluid_resolution) - 1), 0)).xyz;
}

[numthreads(8, 8, 4)]
void main_cs(uint3 id : SV_DispatchThreadID)
{
    if (any(id >= fluid_resolution))
    {
        return;
    }

    int3 cell = int3(id);
    float3 x0 = fluid_load_velocity(cell + fluid_neighbours[0]);
    float3 x1 = fluid_load_velocity(cell + fluid_neighbours[1]);
    float3 y0 = fluid_load_velocity(cell + fluid_neighbours[2]);
    float3 y1 = fluid_load_velocity(cell + fluid_neighbours[3]);
    float3 z0 = fluid_load_velocity(cell + fluid_neighbours[4]);
    float3 z1 = fluid_load_velocity(cell + fluid_neighbours[5]);

    float3 curl = float3((y1.z - y0.z) - (z1.y - z0.y),
                         (z1.x - z0.x) - (x1.z - x0.z),
                         (x1.y - x0.y) - (y1.x - y0.x)) * (0.5f / fluid_cell_size());

    tex_fluid_aux_uav[id] = float4(curl, length(curl));
}

#elif defined(FLUID_CONFINE)

float fluid_load_spin(int3 cell)
{
    return tex_fluid_aux.Load(int4(clamp(cell, 0, int3(fluid_resolution) - 1), 0)).w;
}

// the advection averages neighbouring cells every step, and what that erases first is the smallest
// eddies, exactly the ones that make smoke curl, the gradient of the spin points at the middle of an
// eddy and pushing the air around that middle winds it back up without inventing any motion that was
// not there
[numthreads(8, 8, 4)]
void main_cs(uint3 id : SV_DispatchThreadID)
{
    if (any(id >= fluid_resolution))
    {
        return;
    }

    int3   cell     = int3(id);
    float4 velocity = tex_fluid_velocity.Load(int4(cell, 0));
    if (velocity.w < 0.5f)
    {
        float  h    = fluid_cell_size();
        float3 curl = tex_fluid_aux.Load(int4(cell, 0)).xyz;
        float3 gradient = float3(fluid_load_spin(cell + fluid_neighbours[1]) - fluid_load_spin(cell + fluid_neighbours[0]),
                                 fluid_load_spin(cell + fluid_neighbours[3]) - fluid_load_spin(cell + fluid_neighbours[2]),
                                 fluid_load_spin(cell + fluid_neighbours[5]) - fluid_load_spin(cell + fluid_neighbours[4]));
        float steepness = length(gradient);
        if (steepness > 1e-4f)
        {
            velocity.xyz += cross(gradient / steepness, curl) * fluid_confinement * h * pass_float(pass_particles_fluid::delta_time);
        }
    }

    tex_fluid_velocity_uav[id] = velocity;
}

#elif defined(FLUID_DIVERGENCE)

[numthreads(8, 8, 4)]
void main_cs(uint3 id : SV_DispatchThreadID)
{
    if (any(id >= fluid_resolution))
    {
        return;
    }

    int3   cell   = int3(id);
    float  h      = fluid_cell_size();
    float4 centre = tex_fluid_velocity.Load(int4(cell, 0));
    if (centre.w > 0.5f)
    {
        tex_fluid_aux_uav[id]      = float4(0.0f, (float)fluid_mask_solid, 0.0f, 0.0f);
        tex_fluid_pressure_uav[id] = 0.0f;
        return;
    }

    // a solid neighbour contributes the speed of its own surface, so a body moving through the air
    // shows up as squeezing in front of it and suction behind, an open face contributes no change
    uint   mask = 0u;
    float3 v[6];
    [unroll]
    for (uint i = 0u; i < 6u; i++)
    {
        int3 neighbour = cell + fluid_neighbours[i];
        v[i] = centre.xyz;
        if (fluid_in_grid(neighbour))
        {
            float4 value = tex_fluid_velocity.Load(int4(neighbour, 0));
            v[i] = value.xyz;
            if (value.w > 0.5f)
            {
                mask |= 1u << i;
            }
        }
        else if (i == 2u)
        {
            // nothing leaves through the floor of the box
            v[i]  = 0.0f;
            mask |= 1u << i;
        }
    }

    float divergence = ((v[1].x - v[0].x) + (v[3].y - v[2].y) + (v[5].z - v[4].z)) * (0.5f / h);
    tex_fluid_aux_uav[id] = float4(divergence, (float)mask, 0.0f, 0.0f);

    // the pressure changes little from one frame to the next, starting the relaxation from last frame's
    // answer is worth several times the iterations it then runs, the grid scrolls in whole cells so the
    // old answer is an exact lookup
    float pressure = 0.0f;
    if (pass_bool(pass_particles_fluid::history_valid))
    {
        int3 previous = cell + int3(round((fluid_origin() - pass_float3(pass_particles_fluid::origin_previous)) / h));
        if (fluid_in_grid(previous))
        {
            pressure = tex_fluid_pressure.Load(int4(previous, 0));
        }
    }
    tex_fluid_pressure_uav[id] = pressure;
}

#elif defined(FLUID_PRESSURE)

[numthreads(8, 8, 4)]
void main_cs(uint3 id : SV_DispatchThreadID)
{
    if (any(id >= fluid_resolution))
    {
        return;
    }

    int3   cell = int3(id);
    float  h    = fluid_cell_size();
    float2 aux  = tex_fluid_aux.Load(int4(cell, 0)).xy;
    uint   mask = (uint)(aux.y + 0.5f);
    if (mask >= fluid_mask_solid)
    {
        tex_fluid_pressure_uav[id] = 0.0f;
        return;
    }

    // a wall pushes back exactly as hard as it is pushed, so it reads as the cell's own pressure, and
    // the air beyond an open face is at rest
    float centre = tex_fluid_pressure.Load(int4(cell, 0));
    float sum    = 0.0f;
    [unroll]
    for (uint i = 0u; i < 6u; i++)
    {
        sum += fluid_neighbour_pressure(cell, i, mask, centre);
    }

    tex_fluid_pressure_uav[id] = (sum - h * h * aux.x) / 6.0f;
}

#elif defined(FLUID_PROJECT)

[numthreads(8, 8, 4)]
void main_cs(uint3 id : SV_DispatchThreadID)
{
    if (any(id >= fluid_resolution))
    {
        return;
    }

    int3   cell     = int3(id);
    float  h        = fluid_cell_size();
    float4 velocity = tex_fluid_velocity.Load(int4(cell, 0));
    if (velocity.w > 0.5f)
    {
        tex_fluid_velocity_uav[id] = velocity;
        return;
    }

    uint  mask   = (uint)(tex_fluid_aux.Load(int4(cell, 0)).y + 0.5f);
    float centre = tex_fluid_pressure.Load(int4(cell, 0));
    float p[6];
    [unroll]
    for (uint i = 0u; i < 6u; i++)
    {
        p[i] = fluid_neighbour_pressure(cell, i, mask, centre);
    }

    float3 flow = velocity.xyz - float3(p[1] - p[0], p[3] - p[2], p[5] - p[4]) * (0.5f / h);

    // the relaxation is never run to the end, so what is left could still carry air into a wall, and air
    // cannot go into a wall, it may leave one freely and the pressure is what then fills in behind it
    [unroll]
    for (uint axis = 0u; axis < 3u; axis++)
    {
        if ((mask & (1u << (axis * 2u))) != 0u)
        {
            int3 neighbour = cell + fluid_neighbours[axis * 2u];
            float wall = fluid_in_grid(neighbour) ? tex_fluid_velocity.Load(int4(neighbour, 0))[axis] : 0.0f;
            flow[axis] = max(flow[axis], wall);
        }
        if ((mask & (1u << (axis * 2u + 1u))) != 0u)
        {
            float wall = tex_fluid_velocity.Load(int4(cell + fluid_neighbours[axis * 2u + 1u], 0))[axis];
            flow[axis] = min(flow[axis], wall);
        }
    }

    tex_fluid_velocity_uav[id] = float4(flow, 0.0f);
}

#endif
