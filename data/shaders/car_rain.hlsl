/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/


// The car's glass and paint share one persistent population. The surface maps
// are immutable. A step consumes the previous splat and commits the swept
// film before new impacts. No count, particle, or texel is read back.
#include "car_rain_common.hlsl"

struct RainParticle
{
    float3 position;
    float mass;
    float3 velocity;
    float seed;
    float steer;
    float course;
    float remaining;
    uint face;
    float3 lean;
    float radius;
};

// Same layout as the draw data read by common_rain.hlsl.
struct CarRainDropData
{
    float2 uv;
    float radius;
    float seed;
    float3 lean;
    float speed;
};

struct RainLoad
{
    float3 color;
    float mass;
    float coarse;
};

[[vk::image_format("rg32f")]] RWTexture2D<float2> tex_car_rain_micro_uav : register(u73);
[[vk::image_format("r32ui")]] RWTexture2D<uint> tex_car_rain_ids_uav     : register(u74);
// Linear scratch permits atomic accumulation on backends without texture atomics.
RWStructuredBuffer<uint> rain_film : register(u82);
RWStructuredBuffer<CarRainDropData> rain_draw : register(u76);
RWStructuredBuffer<RainParticle> rain_particles : register(u77);
RWStructuredBuffer<uint> rain_pool : register(u78);
RWStructuredBuffer<uint4> rain_links : register(u79);
RWStructuredBuffer<RainLoad> rain_loads : register(u80);

static const uint rain_none = 0xffffffffu;
static const float rain_glass_bead_mg = 0.24f;

// First word is the number of slots in use, followed by the free stack,
// then a spatial hash. Allocation and release always run in separate passes.
uint rain_bucket(uint2 grid)
{
    return 1u + CAR_RAIN_CAPACITY + ((grid.x + 521u * grid.y) & (CAR_RAIN_GRID_SIZE - 1u));
}

void rain_release(uint index)
{
    uint count;
    InterlockedAdd(rain_pool[0], 0xffffffffu, count);
    rain_pool[count] = index;
    rain_particles[index].mass = 0.0f;
}

float2 rain_micro(uint2 cell) { return tex_car_rain_micro_uav[cell]; }
uint rain_index(uint2 cell) { return cell.y * rain_width() + cell.x; }
float rain_residue() { return buffer_frame.rain_car_micro.y; }
float rain_mg(uint2 cell, float clock)
{
    float2 m = rain_micro(cell);
    float mg = m.x < 0.0f ? float(uint(-m.x) >> 16u) * (rain_residue() / 255.0f) : m.x;
    return mg * saturate(1.0f - (clock - m.y) / buffer_frame.rain_car_micro.x);
}

#if defined(SPAWN) || defined(RAIN_WIPE)
uint rain_allocate()
{
    uint slot;
    InterlockedAdd(rain_pool[0], 1u, slot);
    if (slot < CAR_RAIN_CAPACITY)
        return rain_pool[slot + 1u];
    InterlockedAdd(rain_pool[0], 0xffffffffu);
    return rain_none;
}
#endif

#if defined(SIMULATE) || defined(RAIN_SPATIAL)
#include "car_rain_sediment.hlsl"
#endif

#if defined(SIMULATE)
float rain_snag(uint2 cell)
{
    if (pass_uint(pass_car_rain::dirty) == 0u)
        return 0.0f;
    uint wear = tex_car_dirt_wear_uav[cell];
    uint color;
#if defined(API_WEBGPU)
    color = tex_car_dirt_color_uav[cell];
#else
    InterlockedOr(tex_car_dirt_color_uav[cell], 0u, color);
#endif
    return saturate((float(color >> 24u) * 0.9f + float(wear & 255u) * 0.8f + float(wear >> 24u) * 0.4f) / 255.0f);
}

// Each droplet has one centre, even when its cap covers several cells.
bool rain_neighbour(uint2 cell, uint index, out float3 position, out float radius)
{
    position = 0.0f;
    radius = 0.0f;
    uint id = tex_car_rain_ids_uav[cell] & 0x1ffffu;
    if (id == 0u || id == index + 1u)
        return false;
    CarRainDropData d = rain_draw[id - 1u];
    if (any(uint2(d.uv) != cell))
        return false;
    uint face = rain_face(rain_normal(cell));
    position = rain_position(face, cell, frac(d.uv) - 0.5f);
    radius = d.radius;
    return true;
}

// A single winning contact picks up this cell's micro water. Keep the old
// film immutable during movement so neighbouring threads see the same ridge.
bool rain_claim(uint2 cell, uint value)
{
    uint previous;
    InterlockedCompareExchange(rain_film[rain_index(cell)], 0u, value, previous);
    return previous == 0u;
}

void rain_settle(uint2 cell, float mass, float clock)
{
    float mg = rain_mg(cell, clock) + mass * 1e6f;
    rain_claim(cell, asuint(mg));
}

void rain_sweep(uint index, inout RainParticle d, uint2 cell, float3 direction, float clock)
{
    uint axis = d.face / 2u;
    float radius = drop_radius(d.mass);
    float pitch = rain_pitch();
    float2 v = float2(direction[rain_axis_u(axis)], direction[rain_axis_v(axis)]);
    bool vertical = abs(v.y) >= abs(v.x);
    float tilt = vertical ? -v.x / v.y : -v.y / v.x;
    uint q = uint(0.5f + 15.0f * (1.0f + tilt));
    tilt = float(q) / 15.0f - 1.0f;
    float2 perp = vertical ? float2(1.0f, tilt) : float2(tilt, 1.0f);
    uint width = uint(clamp(radius * 2000.0f, 1.0f, 8.0f) + 0.5f) - 1u;
    uint ridge = q | (vertical ? 0u : 32u) | (width << 13u);
    float2 origin = 0.5f - frac(rain_uv(d.face, d.position));
    int4 rect = int4(buffer_frame.rain_car_faces[d.face]);
    float reach = radius + 0.5f * pitch;
    int extent = radius > 0.5f * pitch ? 1 : 0;
    float residue = rain_residue();
    bool glass = rain_windshield(cell);
    [loop]
    for (int y = -extent; y <= extent; ++y)
    {
        [loop]
        for (int x = -extent; x <= extent; ++x)
        {
            int2 tap = int2(cell) + int2(x, y);
            if (any(tap < rect.xy) || any(tap >= rect.xy + rect.zw))
                continue;
            uint2 t = uint2(tap);
            float2 delta = origin + float2(x, y);
            if (x != 0 || y != 0)
            {
                float h = asfloat(rain_geometry_at(t).x) - d.position[axis];
                if (rain_kind(t) != 1u || dot(delta, delta) * pitch * pitch + h * h > reach * reach)
                    continue;
            }
            // The end-of-step merge grid cannot see a pinned bead left far
            // behind by fast runoff. Record actual crossings along this path
            // in the link field freed after last frame's neighbour search.
            uint id = tex_car_rain_ids_uav[t] & 0x1ffffu;
            if (id != 0u && id != index + 1u)
            {
                CarRainDropData bead = rain_draw[id - 1u];
                float2 lateral = delta + frac(bead.uv) - 0.5f;
                float contact = (bead.radius + radius) / pitch;
                if (bead.speed < 0.01f && all(uint2(bead.uv) == t) && dot(lateral, lateral) <= contact * contact)
                {
                    uint key = (min(uint(radius * 1e6f), 32767u) << 17u) | (index + 1u);
                    InterlockedMax(rain_links[id - 1u].x, key);
                }
            }
            float gathered = rain_mg(t, clock);
            uint bias = uint(clamp(dot(delta, perp) * 42.0f + 63.0f, 0.0f, 126.0f) + 0.5f);
            uint mass = uint(255.0f * saturate((d.mass * 1e6f + gathered - 0.05f) / residue) + 0.5f);
            // A narrow contact line leaves much less water. Thin sections
            // of the neck pinch off into beads instead of painting a stripe.
            bool bead = false;
            if (glass)
            {
                float neck = hash_unit_high24(hash_mix(rain_index(t) ^ asuint(d.seed)));
                float load = smoothstep(0.0005f, 0.0026f, radius);
                mass = min(mass, uint(255.0f * lerp(0.15f, 0.95f, load) * lerp(0.45f, 1.0f, neck)));
                bead = mass != 0u && neck < lerp(0.5f, 0.15f, load);
            }
            float film = bead ? float(mass) * (residue / 255.0f) : -float(ridge | (bias << 6u) | (mass << 16u));
            if (rain_claim(t, asuint(film)))
            {
                d.mass += (gathered - float(mass) * (residue / 255.0f)) * 1e-6f;
                rain_wash(t, index, 0u, 0u);
            }
        }
    }
}

#include "car_rain_motion.hlsl"

[numthreads(64, 1, 1)]
void main_cs(uint3 tid : SV_DispatchThreadID)
{
    uint i = tid.x;
    if (i >= CAR_RAIN_CAPACITY || rain_particles[i].mass <= 0.0f)
        return;
    RainParticle d = rain_particles[i];
    rain_move(i, d, pass_float(pass_car_rain::dt), pass_float3(pass_car_rain::specific),
        pass_float3(pass_car_rain::air), pass_float(pass_car_rain::dryness), buffer_frame.rain_car_origin.w);
    if (d.mass <= 0.0f)
        rain_release(i);
    else
        rain_particles[i] = d;
}

#elif defined(CLEAR)
// Commit the winning ridge, clear the old splats and rebuild empty grid heads.
// A wash removes soil and carried sediment independently of paint damage.
[numthreads(8, 8, 1)]
void main_cs(uint3 tid : SV_DispatchThreadID)
{
    uint2 cell = tid.xy;
    uint reset = pass_uint(pass_car_rain::reset);
    uint i = cell.y * ((rain_width() + 7u) & ~7u) + cell.x;
    if (i < CAR_RAIN_GRID_SIZE)
        rain_pool[CAR_RAIN_CAPACITY + 1u + i] = rain_none;
    if (i < CAR_RAIN_CAPACITY)
    {
        if ((reset & 1u) != 0u)
        {
            if (i == 0u)
                rain_pool[0] = 0u;
            rain_particles[i].mass = 0.0f;
            rain_pool[i + 1u] = i;
        }
        if ((reset & 3u) != 0u)
            rain_loads[i] = (RainLoad)0;
    }
    if (any(cell >= uint2(buffer_frame.rain_car_atlas.xy)))
        return;
    tex_car_rain_ids_uav[cell] = 0u;
    uint film = rain_film[rain_index(cell)];
    if ((reset & 1u) != 0u)
        tex_car_rain_micro_uav[cell] = 0.0f;
    else if (film != 0u)
        tex_car_rain_micro_uav[cell] = float2(asfloat(film), buffer_frame.rain_car_origin.w);
    if (film != 0u || (reset & 1u) != 0u)
        rain_film[rain_index(cell)] = 0u;
    if ((reset & 2u) != 0u)
    {
        tex_car_dirt_color_uav[cell] = 0u;
        tex_car_dirt_state_uav[cell] = 0u;
    }
    if ((reset & 4u) != 0u)
        tex_car_dirt_wear_uav[cell] = 0u;
}

#elif defined(RAIN_WIPE)
#include "car_rain_wipe.hlsl"

#elif defined(SPAWN)
[numthreads(64, 1, 1)]
void main_cs(uint3 tid : SV_DispatchThreadID)
{
    uint samples = pass_uint(pass_car_rain::count);
    if (tid.x >= samples)
        return;
    uint seed = pass_uint(pass_car_rain::seed);
    uint count = pass_uint(pass_car_rain::paint_count);
    // Walk a permutation of the exposed texels. Independent strata avoid
    // two impacts racing on the same bit of film, including at startup.
    uint first = uint(float(tid.x) * (float(count) / float(samples)));
    uint last = uint(float(tid.x + 1u) * (float(count) / float(samples)));
    uint rng = hash_mix(tid.x ^ hash_mix(seed));
    uint pick = (first + rng % max(1u, last - first) + hash_mix(seed) % count) % count;
    uint entry = rain_paint[pick];
    uint face = entry >> 24u;
    uint2 cell = rain_cell(entry);
    float3 n = rain_normal(cell);
    float3 down = normalize(pass_float3(pass_car_rain::gravity));
    float3 relative = down * 7.0f + pass_float3(pass_car_rain::air);
    float mean = -dot(n, relative);
    float approach = max(mean, 0.0f);
    if (dot(n, down) <= 0.3f)
        approach = lerp(0.5f * (mean + sqrt(mean * mean + 2.25f)), approach, rain_shelter(cell));
    float intensity = pass_float(pass_car_rain::rain);
    // Split the same incident volume into more, smaller impacts on glass.
    bool glass = rain_windshield(cell);
    float spectrum = glass ? 0.64f : 1.0f;
    float diameter = 0.001f * spectrum * (0.7f + 0.3f * intensity);
    float area = rain_pitch() * rain_pitch() / max(abs(n[face / 2u]), 0.3f);
    float flux = (25.0f / 3.6e6f / 7.0f) * intensity * pass_float(pass_car_rain::exposure);
    float mean_volume = drop_pi * diameter * diameter * diameter * drop_rain_retained;
    float duration = pass_uint(pass_car_rain::warmup) != 0u ? 8.0f : pass_float(pass_car_rain::dt);
    float expected = flux * approach * area * duration * (float(count) / float(samples)) / mean_volume;
    uint hits = uint(expected + drop_random(rng));
    float clock = buffer_frame.rain_car_origin.w;
    if (hits == 0u)
    {
        // Revisit old rivulets as part of the stratified rain sampling.
        // Surface tension draws the remaining film back into isolated caps.
        if (glass)
        {
            float2 m = rain_micro(cell);
            if (m.x < 0.0f && clock - m.y > 1.0f + 3.0f * drop_random(rng))
                tex_car_rain_micro_uav[cell] = float2(float(uint(-m.x) >> 16u) * (rain_residue() / 255.0f), m.y);
        }
        return;
    }
    float mass = rain_mg(cell, clock) * 1e-6f;
    [loop]
    for (uint h = 0u; h < min(hits, 16u); ++h)
        mass += drop_mass_sample(diameter, 0.005f * spectrum, drop_random(rng)) * drop_rain_retained;

    if (mass >= (glass ? rain_glass_bead_mg * 1e-6f : 7.0e-7f))
    {
        // The glass prefix is empty on bodies without a windshield binding.
        // Leave headroom for impacts and blade runoff in prolonged rain.
        // Check before allocating so every thread observes the same hard
        // limit when it increments (or rolls back) the free-stack counter.
        uint used = 0u;
        if (!glass && rain_windshield(rain_cell(rain_paint[0])))
            InterlockedOr(rain_pool[0], 0u, used);
        uint i = rain_none;
        if (used < CAR_RAIN_CAPACITY - 8192u)
            i = rain_allocate();
        if (i != rain_none)
        {
            RainParticle d = (RainParticle)0;
            d.face = face;
            d.mass = mass;
            d.seed = drop_random(rng);
            float2 offset;
            offset.x = drop_random(rng) - 0.5f;
            offset.y = drop_random(rng) - 0.5f;
            d.position = rain_position(face, cell, offset);
            if (glass && pass_uint(pass_car_rain::warmup) == 0u)
            {
                // The cap retains part of the glancing impact and recoils
                // laterally as the rest of the splash leaves the pane.
                float3 splash = 0.0f;
                splash[rain_axis_u(face / 2u)] = offset.x;
                splash[rain_axis_v(face / 2u)] = offset.y;
                float3 kick = relative * 0.025f + splash * min(0.35f, approach * 0.04f);
                kick -= n * dot(n, kick);
                d.velocity = kick * min(1.0f, 0.25f / max(length(kick), 1e-5f));
                d.lean = d.velocity * 4.0f;
            }
            rain_particles[i] = d;
            rain_loads[i] = (RainLoad)0;
            mass = 0.0f;
        }
    }
    // A prewarmed pane has no simultaneous splash across all its texels.
    float stamp = glass && pass_uint(pass_car_rain::warmup) != 0u ? clock - duration : clock;
    tex_car_rain_micro_uav[cell] = float2(mass * 1e6f, stamp);
}

#elif defined(RAIN_SPATIAL)
// One link per live particle. Keep the grid separate from the visible splat
// so a large cap cannot hide smaller neighbours from a physical merge.
void rain_insert(uint3 tid)
{
    uint i = tid.x;
    if (i >= CAR_RAIN_CAPACITY)
        return;
    RainParticle d = rain_particles[i];
    uint next = rain_none;
    if (d.mass > 0.0f)
    {
        uint2 cell;
        float2 offset;
        rain_locate(d.face, d.position, cell, offset);
        rain_particles[i].radius = drop_radius(d.mass);
        InterlockedExchange(rain_pool[rain_bucket(cell >> 1u)], i, next);
    }
    uint hit = (pass_uint(pass_car_rain::reset) & 1u) != 0u ? 0u : (rain_links[i].x & 0x1ffffu);
    rain_links[i] = uint4(next, d.mass > 0.0f ? i : rain_none, rain_none, hit);
}

// Rank by mass then id so links can never form a cycle. Search in atlas
// space but test contact on the curved body in metres.
void rain_target(uint3 tid)
{
    uint i = tid.x;
    if (i >= CAR_RAIN_CAPACITY || rain_particles[i].mass <= 0.0f)
        return;
    RainParticle d = rain_particles[i];
    uint2 cell;
    float2 offset;
    rain_locate(d.face, d.position, cell, offset);
    uint target = i;
    float largest = d.mass;
    uint hit = rain_links[i].w;
    if (hit != 0u)
    {
        RainParticle parent = rain_particles[hit - 1u];
        // A bead that fell off may already have lent its slot to a new impact.
        if (parent.mass > largest && dot(parent.velocity, parent.velocity) > 0.0f)
        {
            target = hit - 1u;
            largest = parent.mass;
        }
    }
    [loop]
    for (int y = -1; y <= 1; ++y)
    {
        [loop]
        for (int x = -1; x <= 1; ++x)
        {
            uint j = rain_pool[rain_bucket((cell >> 1u) + int2(x, y))];
            [loop]
            while (j != rain_none)
            {
                RainParticle other = rain_particles[j];
                if (other.mass > largest || (other.mass == largest && j > target))
                {
                    float3 delta = d.position - other.position;
                    float reach = d.radius + other.radius;
                    // A fast bead can pass over the contact circle in one frame.
                    float3 travel = (d.velocity - other.velocity) * pass_float(pass_car_rain::dt);
                    delta -= travel * saturate(dot(delta, travel) / max(dot(travel, travel), 1e-10f));
                    if (dot(delta, delta) < reach * reach)
                    {
                        largest = other.mass;
                        target = j;
                    }
                }
                j = rain_links[j].x;
            }
        }
    }
    if (target != i)
    {
        uint next;
        InterlockedExchange(rain_links[target].z, i, next);
        rain_links[i].y = target;
        rain_links[i].w = next;
    }
}

void rain_splat(uint i, RainParticle d)
{
    CarRainDropData g;
    g.uv     = buffer_frame.rain_car_faces[d.face].xy + rain_uv(d.face, d.position);
    g.radius = d.radius;
    g.seed   = d.seed;
    g.lean   = d.lean;
    g.speed  = length(d.velocity);
    if (rain_windshield(uint2(g.uv)))
    {
        // The tail follows the moving contact line through a force reversal.
        float3 path = d.velocity + cross(rain_normal(uint2(g.uv)), d.velocity) * d.steer;
        g.lean = lerp(g.lean, path / max(g.speed, 0.04f), smoothstep(0.0f, 0.15f, g.speed) * 0.8f);
        g.speed *= smoothstep(0.0f, 0.35f, length(g.lean));
    }
    rain_draw[i] = g;

    uint key = (min(uint(g.radius * 1.0e6f), 32767u) << 17u) | (i + 1u);
    float reach = g.radius / rain_pitch() + 0.75f;
    int extent = min(4, int(ceil(reach)));
    int2 centre = int2(floor(g.uv));
    [loop]
    for (int y = -extent; y <= extent; ++y)
    {
        [loop]
        for (int x = -extent; x <= extent; ++x)
        {
            int2 t = centre + int2(x, y);
            float2 gap = float2(t) + 0.5f - g.uv;
            if (any(t < 0) || any(t >= int2(buffer_frame.rain_car_atlas.xy)) || dot(gap, gap) > reach * reach)
                continue;
#if defined(API_WEBGPU)
            if (key > tex_car_rain_ids_uav[t])
                tex_car_rain_ids_uav[t] = key;
#else
            InterlockedMax(tex_car_rain_ids_uav[t], key);
#endif
        }
    }
}

void rain_merge(uint3 tid)
{
    uint i = tid.x;
    if (i >= CAR_RAIN_CAPACITY)
        return;
    rain_links[i].x = 0u;
    uint target = rain_links[i].y;
    if (target == rain_none)
        return;
    // Only roots consume direct children. A grandchild stays live until
    // the next frame. Every position, momentum and load has a single writer.
    if (target != i && rain_links[target].y == target)
        return;
    RainParticle d = rain_particles[i];
    if (target == i && rain_links[i].z != rain_none)
    {
        float3 moment = d.position * d.mass;
        float3 momentum = d.velocity * d.mass;
        float3 strain = d.lean * d.mass;
        uint j = rain_links[i].z;
        [loop]
        while (j != rain_none)
        {
            RainParticle child = rain_particles[j];
            moment += child.position * child.mass;
            momentum += child.velocity * child.mass;
            strain += child.lean * child.mass;
            d.mass += child.mass;
            rain_wash(uint2(0, 0), i, j, 1u);
            rain_release(j);
            j = rain_links[j].w;
        }
        d.radius = drop_radius(d.mass);
        d.velocity = momentum / d.mass;
        d.remaining = 0.0f;
        uint face = d.face;
        float3 p = moment / d.mass;
        uint2 cell;
        float3 n;
        if (rain_project(face, p, cell, n))
        {
            if (rain_windshield(cell))
            {
                // Off-centre coalescence deforms the cap while its centre
                // of mass continues with the combined momentum.
                float3 shift = p - d.position;
                shift -= n * dot(n, shift);
                d.lean = strain / d.mass + shift * (0.65f / max(d.radius, length(shift)));
                d.lean -= n * dot(n, d.lean);
            }
            d.position = p;
            d.face = face;
            d.velocity -= n * dot(n, d.velocity);
        }
        rain_particles[i] = d;
    }
    rain_splat(i, d);
}

[numthreads(64, 1, 1)]
void main_cs(uint3 tid : SV_DispatchThreadID)
{
    switch (pass_uint(pass_car_rain::phase))
    {
        case pass_car_rain::insert: rain_insert(tid); break;
        case pass_car_rain::target: rain_target(tid); break;
        case pass_car_rain::merge:  rain_merge(tid);  break;
    }
}
#endif
