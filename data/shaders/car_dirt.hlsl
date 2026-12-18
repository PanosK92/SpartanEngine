/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "car_rain_common.hlsl"

// common_car_dirt.hlsl reads RGB as sqrt(linear albedo), A as coverage.
// Each state word holds a wet-until time at 16 Hz and a packed material byte.
uint dirt_byte(float value)
{
    return uint(saturate(value) * 255.0f + 0.5f);
}

uint dirt_deadline(float seconds)
{
    return uint(min((buffer_frame.car_dirt.x + seconds) * 16.0f, 16777215.0f));
}

#ifdef CAR_ERODE

// Fractional erosion and rust are usually smaller than one byte per visit.
// Stochastic rounding keeps the mean rate independent of frame rate.
uint dirt_round(float value, uint seed)
{
    return uint(saturate(value) * 255.0f + hash_unit_high24(hash_mix(seed)));
}

[numthreads(128, 1, 1)]
void main_cs(uint3 tid : SV_DispatchThreadID)
{
    uint seed = pass_uint(pass_car_rain::seed);
    uint id = tid.x * 16u + (seed & 15u);
    float dt = pass_float(pass_car_rain::dt) * 16.0f;
    if (id >= pass_uint(pass_car_rain::paint_count) || dt <= 0.0f)
        return;

    uint2 cell = rain_cell(rain_paint[id]);
    uint color = tex_car_dirt_color_uav[cell];
    uint wear = tex_car_dirt_wear_uav[cell];
    float cut = float(wear & 255u) / 255.0f;
    bool steel = cut >= 0.85f && (wear >> 24) < 255u;
    if ((color >> 24) == 0u && !steel)
        return;

    float3 n = rain_normal(cell);
    float3 air = pass_float3(pass_car_rain::air);
    float open = (1.0f - rain_shelter(cell)) * (1.0f - 0.6f * cut);
    float edge = rain_convexity(cell);
    uint state = tex_car_dirt_state_uav[cell];
    float coarse = dirt_coarse(state);
    bool wet = float(state >> 8) > buffer_frame.car_dirt.x * 16.0f;
    float coverage = float(color >> 24) / 255.0f;

    // Only actual bead paths exchange wet sediment. Never infer a wash
    // across a panel from the weather scalar or its normal.
    float rate = 0.0f;
    if (!wet)
    {
        float flow = dot(n, air);
        float shear = length(air - n * flow) * drop_boundary_layer * (flow > 0.2f * length(air) ? 0.25f : 1.0f);
        rate += 0.0012f * max(0.0f, shear - 5.0f) * (1.0f - 0.75f * coarse) * open * open;
    }
    uint key = id + seed * 0x9e3779b9u;
    if (rate > 0.0f && coverage > 0.0f)
    {
        float left = coverage * exp(-rate * (1.0f + edge) * dt);
        tex_car_dirt_color_uav[cell] = (color & 0x00ffffffu) | (dirt_round(left, key) << 24);
    }
    if (steel && wet)
    {
        float rust = float(wear >> 24) / 255.0f + dt / 240.0f * (1.0f + coverage);
        tex_car_dirt_wear_uav[cell] = (wear & 0x00ffffffu) | (dirt_round(rust, key ^ 0x577b87a1u) << 24);
    }
}

#elif defined(CAR_DEPOSIT)

// One group per vehicle-local command. See SurfaceDirtCommand in surface_water.h.
struct DirtCommand
{
    float4 position;
    float4 normal;
    float4 velocity;
    float4 color;
};

StructuredBuffer<DirtCommand> car_dirt_commands : register(t92);
static const uint dirt_group_size = 128u;

// Storage image atomics are unavailable on WebGPU.
#if defined(API_WEBGPU)
    #define DIRT_READ(src, dst) dst = src
    #define DIRT_COMMIT(dst, old, value, actual) { actual = old; dst = value; }
#else
    #define DIRT_READ(src, dst) InterlockedOr(src, 0u, dst)
    #define DIRT_COMMIT(dst, old, value, actual) InterlockedCompareExchange(dst, old, value, actual)
#endif

float3 dirt_albedo(uint color)
{
    float3 rgb = float3(uint3(color, color >> 8, color >> 16) & 255u) / 255.0f;
    return rgb * rgb;
}

uint dirt_pack(float3 albedo, float coverage)
{
    uint3 rgb = uint3(sqrt(saturate(albedo)) * 255.0f + 0.5f);
    return rgb.x | (rgb.y << 8) | (rgb.z << 16) | (dirt_byte(coverage) << 24);
}

// Plumes from different wheels can hit the same texel concurrently.
// Retry the actual packed blend against the winning sample without spinning.
void dirt_deposit(uint2 cell, float4 material, float amount, float moisture, float open, uint layer)
{
    uint wear;
    DIRT_READ(tex_car_dirt_wear_uav[cell], wear);
    float hold = lerp(open, 1.0f, sqrt(rain_shelter(cell))) * (1.0f - 0.45f * rain_convexity(cell));
    hold = clamp(hold + 0.8f * float(wear & 255u) / 255.0f, 0.05f, 1.0f);
    uint previous;
    DIRT_READ(tex_car_dirt_color_uav[cell], previous);
    float share = 0.0f;
    [loop]
    for (uint attempt = 0u; attempt < 8u; ++attempt)
    {
        float coverage = float(previous >> 24) / 255.0f;
        float added = min(hold, amount) * saturate(1.0f - coverage / hold);
        if (added <= 0.0f)
            return;
        share = added / max(coverage + added, 1e-6f);
        uint mixed = dirt_pack(lerp(dirt_albedo(previous), material.rgb, share), coverage + added);
        uint actual;
        DIRT_COMMIT(tex_car_dirt_color_uav[cell], previous, mixed, actual);
        if (actual == previous)
            break;
        if (attempt == 7u)
            return;
        previous = actual;
    }

    uint until = moisture > 0.0f ? dirt_deadline(moisture * 150.0f) : 0u;
    DIRT_READ(tex_car_dirt_state_uav[cell], previous);
    [loop]
    for (uint i = 0u; i < 8u; ++i)
    {
        float coarse = dirt_coarse(previous);
        uint source = share > 0.33f ? layer : dirt_layer(previous);
        uint state = (max(previous >> 8, until) << 8) | dirt_grain(lerp(coarse, material.w, share), source);
        uint actual;
        DIRT_COMMIT(tex_car_dirt_state_uav[cell], previous, state, actual);
        if (actual == previous)
            return;
        previous = actual;
    }
}

float3 dirt_size()
{
    // X faces span YZ, Y faces span XZ. Exclude the maps' one-cell borders.
    return (float3(buffer_frame.rain_car_faces[2].z, buffer_frame.rain_car_faces[0].zw) - 2.0f) * rain_pitch();
}

// Recover the actual exterior surface near a collision mesh point. Prefer the
// supplied normal, then probe the other projections as a panel curves away.
bool dirt_contact(float3 p, float3 n, float tolerance, out uint face, out uint2 cell)
{
    face = rain_face(n);
    cell = 0u;
    [loop]
    for (uint i = 0u; i < 3u; ++i)
    {
        uint axis = ((rain_face(n) >> 1) + i) % 3u;
        if (abs(n[axis]) < 0.05f)
            continue;
        face = axis * 2u + (n[axis] < 0.0f ? 1u : 0u);
        float2 offset;
        if (!rain_locate(face, p, cell, offset))
            continue;
        if (rain_kind(cell) != 1u)
            continue;
        if (abs(rain_position(face, cell, offset)[axis] - p[axis]) <= tolerance)
            return true;
    }
    return false;
}

// The world simulation already intersected the posed mesh. Start a bead
// only when the impact also lies on the exterior rain simulation surface.
void dirt_runoff(DirtCommand cmd, inout uint seed)
{
    float3 p = cmd.position.xyz;
    float3 n = cmd.normal.xyz;
    uint face;
    uint2 cell;
    if (!dirt_contact(p, n, 0.006f, face, cell) || dot(n, rain_normal(cell)) < 0.65f)
        return;
    float3 tangent = cmd.velocity.xyz - n * dot(n, cmd.velocity.xyz);
    float energy = cmd.normal.w;
    // Reserve space for glass and blade runoff as the rain spawner does.
    uint used;
    InterlockedOr(rain_pool[0], 0u, used);
    if (used >= CAR_RAIN_CAPACITY - 8192u)
        return;
    uint i = rain_allocate();
    if (i == rain_none)
        return;
    RainParticle d = (RainParticle)0;
    d.position = p;
    d.face = rain_face(n);
    d.mass = (1.4f + 6.0f * drop_random(seed)) * energy * 1e-6f;
    d.seed = drop_random(seed);
    d.velocity = tangent * min(0.08f, 0.55f / max(length(tangent), 0.001f));
    d.lean = d.velocity * 2.0f;
    rain_particles[i] = d;
    RainLoad load;
    load.mass = cmd.velocity.w;
    load.color = cmd.color.rgb * load.mass;
    load.coarse = cmd.color.w * load.mass;
    rain_loads[i] = load;
}

// A cut ploughs grit out to its shoulder. A later pass deepens the cut and
// changes the direction of its strands only if the scraper is still biting.
void dirt_cut(uint face, uint2 cell, float3 heading, float depth, float strands, float3 shoulder)
{
    if (depth <= 0.0f)
        return;
    uint state, color;
    DIRT_READ(tex_car_dirt_state_uav[cell], state);
    DIRT_READ(tex_car_dirt_color_uav[cell], color);
    float coarse = dirt_coarse(state);
    float coverage = float(color >> 24) / 255.0f;
    depth = saturate(depth * (1.0f + 1.2f * coverage * (0.4f + coarse)));
    if (coverage > 0.0f)
    {
        uint actual;
        uint clean = (color & 0x00ffffffu) | (dirt_byte(coverage * 0.3f) << 24);
        DIRT_COMMIT(tex_car_dirt_color_uav[cell], color, clean, actual);
        if (actual == color)
        {
            uint berm_face;
            uint2 berm;
            if (dirt_contact(shoulder, rain_normal(cell), 0.03f, berm_face, berm))
                dirt_deposit(berm, float4(dirt_albedo(color), coarse), 0.7f * coverage, 0.3f, 1.0f, dirt_layer(state));
        }
    }

    uint axis = face >> 1;
    float angle = atan2(heading[rain_axis_v(axis)], heading[rain_axis_u(axis)]);
    uint direction = uint(frac(angle / drop_pi) * 256.0f) & 255u;
    uint wear;
    DIRT_READ(tex_car_dirt_wear_uav[cell], wear);
    [loop]
    for (uint k = 0; k < 8u; ++k)
    {
        float old = float(wear & 255u) / 255.0f;
        uint grain = depth >= old * 0.5f ? direction : ((wear >> 8) & 255u);
        uint strand = max((wear >> 16) & 255u, dirt_byte(strands));
        uint next = dirt_byte(lerp(old, 1.0f, depth)) | (grain << 8) | (strand << 16) | (wear & 0xff000000u);
        uint actual;
        DIRT_COMMIT(tex_car_dirt_wear_uav[cell], wear, next, actual);
        if (actual == wear)
            break;
        wear = actual;
    }
}

// Uneven pressure along a scrape, with narrow cutting edges across its width.
// Measure in metres so the profile survives changes of atlas resolution.
float dirt_bite(float distance_m, float across_m, float span, float pitch, uint seed)
{
    float x = distance_m * 14.0f;
    uint k = uint(x);
    float a = hash_unit_high24(hash_mix(seed + k));
    float b = hash_unit_high24(hash_mix(seed + k + 1u));
    float pressure = lerp(a, b, smoothstep(0.0f, 1.0f, frac(x)));
    float grit = hash_unit_high24(hash_mix(seed ^ asuint(int(round(across_m / pitch)))));
    float e = saturate((distance_m + 0.5f * pitch) / max(span, pitch));
    float taper = smoothstep(0.0f, 0.07f, e) * smoothstep(0.0f, 0.23f, 1.0f - e);
    return taper * (0.72f + 0.38f * pressure) * (0.4f + 0.85f * grit);
}

// A strip follows the contact along the surface tangent. Only short gaps
// can be bridged, otherwise a scrape would jump across to the next panel.
void dirt_scrape(DirtCommand cmd, uint lane, uint seed)
{
    float pitch = rain_pitch();
    float width = cmd.color.w;
    float offset = (int(lane) - int(ceil(width / pitch))) * pitch;
    if (abs(offset) > width)
        return;

    float3 p = cmd.position.xyz;
    float3 n = cmd.normal.xyz;
    float3 t = cmd.velocity.xyz;
    float side = offset < 0.0f ? -1.0f : 1.0f;
    float window = sqrt(saturate(1.0f - offset * offset / max(width * width, 1e-8f)));
    float gap = 0.0f;
    float span = min(cmd.velocity.w, 2.0f * length(dirt_size()));
    [loop]
    for (float walked = 0.0f; walked <= span; walked += pitch)
    {
        uint face;
        uint2 cell;
        if (dirt_contact(p, n, 0.03f, face, cell))
        {
            gap = 0.0f;
            n = rain_normal(cell);
            p += n * dot(rain_position(face, cell, 0.0f) - p, n);
            t = cmd.velocity.xyz - n * dot(cmd.velocity.xyz, n);
            if (dot(t, t) < 1e-6f)
                break;
            t = normalize(t);
            float3 b = cross(n, t);
            if (dirt_contact(p + b * offset, n, 0.03f, face, cell))
            {
                float bite = cmd.normal.w * window * dirt_bite(walked, offset, span, pitch, seed);
                dirt_cut(face, cell, t, bite, 0.2f + width * 18.0f, p + b * side * (width + 1.5f * pitch));
            }
        }
        else
        {
            gap += pitch;
            if (gap > 0.4f)
                break;
        }
        p += t * pitch;
    }
}

// The two authoring controls use the same body maps and packing as live events.
// Soil approximates repeated passes through dust and spray without replaying a drive.
void dirt_soil(DirtCommand cmd, uint lane)
{
    float target = cmd.normal.w;
    float wet = cmd.velocity.w;
    float3 size = dirt_size();
    float3 center = buffer_frame.rain_car_box.xyz + size * float3(0.5f, 0.0f, 0.5f);
    uint count = pass_uint(pass_car_rain::paint_count);
    [loop]
    for (uint i = lane; i < count; i += dirt_group_size * 128u)
    {
        uint entry = rain_paint[i];
        uint2 cell = rain_cell(entry);
        if (target < 0.0f)
        {
            float value = target < -1.5f ? rain_convexity(cell) : rain_shelter(cell);
            tex_car_dirt_color_uav[cell] = 0x00b0c8e0u | (dirt_byte(value) << 24);
            continue;
        }

        float3 pos = rain_position(entry >> 24, cell, 0.0f);
        float3 n = rain_normal(cell);
        float3 wheel = center + sign(pos - center) * float3(size.x * 0.5f - 0.15f, 0.0f, size.z * 0.3f);
        float low = exp(-max(0.0f, pos.y - center.y) / 0.35f);
        float facing = 0.25f + 0.6f * saturate(-n.z) + 0.4f * abs(n.x) + 0.5f * saturate(-n.y);
        float reach = exp(-length(pos.xz - wheel.xz) / (pos.z < wheel.z ? 0.9f : 0.35f));
        float splash = low * reach * facing * (0.45f + rain_shelter(cell));
        float4 material = float4(cmd.color.rgb * lerp(1.4f, 1.0f, wet), 0.6f);
        dirt_deposit(cell, material, saturate(target) * splash * 3.0f, wet, 0.9f, wet > 0.5f ? 1u : 0u);
    }
}

void dirt_sideswipe(float amount, uint lane, uint seed)
{
    float3 size = dirt_size();
    float3 lo = buffer_frame.rain_car_box.xyz;
    float pitch = rain_pitch();
    uint strokes = 2u + uint(5.0f * amount);
    [loop]
    for (uint k = 0; k < strokes + (amount >= 0.5f ? 1u : 0u); ++k)
    {
        bool gouge = k == strokes;
        float y = lo.y + size.y * (gouge ? 0.45f : 0.22f + 0.38f * drop_random(seed));
        float z = lo.z + size.z - (gouge ? 0.45f : size.z * 0.35f * drop_random(seed));
        float rise = gouge ? -0.2f : (drop_random(seed) - 0.5f) * 0.1f;
        float span = gouge ? 0.35f : size.z * (0.35f + 0.4f * min(amount, 1.5f)) * (0.6f + 0.4f * drop_random(seed));
        float width = gouge ? 0.012f : 0.003f + 0.035f * amount * pow(drop_random(seed), 2.0f);
        float depth = gouge ? 1.5f * amount : 0.15f + 0.6f * amount * drop_random(seed);
        float3 heading = normalize(float3(0.0f, rise, -1.0f));
        int reach = int(width / pitch);
        [loop]
        for (uint i = lane; i * pitch <= span; i += dirt_group_size)
        {
            float d = i * pitch;
            float3 probe = float3(0.0f, y + rise * d, z - d);
            uint2 cell;
            float2 offset;
            if (!rain_locate(0u, probe, cell, offset))
                continue;
            if (rain_kind(cell) != 1u)
                continue;
            float3 p = rain_position(0u, cell, offset);
            if (!gouge && p.x < lo.x + 0.75f * size.x)
                continue;
            float3 n = rain_normal(cell);
            float3 b = normalize(cross(n, heading));
            [loop]
            for (int j = -reach; j <= reach; ++j)
            {
                uint face;
                uint2 target;
                if (dirt_contact(p + b * (j * pitch), n, 0.03f, face, target))
                {
                    float r = j * pitch / width;
                    float side = j < 0 ? -1.0f : 1.0f;
                    float bite = depth * dirt_bite(d, j * pitch, span, pitch, seed);
                    dirt_cut(face, target, heading, bite * sqrt(saturate(1.0f - r * r)), 0.2f + width * 18.0f, p + b * side * (width + 1.5f * pitch));
                }
            }
        }
    }
}

[numthreads(128, 1, 1)]
void main_cs(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    if (group.x >= pass_uint(pass_car_rain::count) || pass_uint(pass_car_rain::paint_count) == 0u)
        return;

    DirtCommand cmd = car_dirt_commands[pass_uint(pass_car_rain::offset) + group.x];
    if (group.y > 0u && cmd.position.w != 3.0f)
        return;
    uint seed = hash_mix(pass_uint(pass_car_rain::seed) * 0x9e3779b9u + group.x);
    switch (uint(cmd.position.w))
    {
        case 1u: if (lane == 0u) dirt_runoff(cmd, seed); break;
        case 2u: dirt_scrape(cmd, lane, seed); break;
        case 3u:
        {
            uint sample_id = group.y * dirt_group_size + lane;
            dirt_soil(cmd, sample_id);
            break;
        }
        case 4u: dirt_sideswipe(cmd.normal.w, lane, seed); break;
    }
}
#endif
