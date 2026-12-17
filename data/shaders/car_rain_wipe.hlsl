/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// A moving line constraint on the curved pane. Project the lip onto the local
// tangent plane, so the bow of the glass doesn't open a gap under the rubber.
struct RainBlade
{
    float3 a0, b0, a1, b1;
};

float3 rain_blade_velocity(RainBlade blade, float u, float3 n)
{
    float3 travel = lerp(blade.a1 - blade.a0, blade.b1 - blade.b0, u);
    float3 across = normalize(cross(n, blade.b1 - blade.a1));
    float speed = dot(travel, across) / max(pass_float(pass_car_rain::dt), 1e-5f);
    // The constraint supplies displacement. Only a fraction survives as
    // free motion after the meniscus separates from the rubber.
    return across * clamp(speed * 0.25f, -0.45f, 0.45f);
}

bool rain_blade_contact(RainBlade blade, float3 n, float radius, inout float3 p, out float u)
{
    float3 old_edge = blade.b0 - blade.a0;
    float3 new_edge = blade.b1 - blade.a1;
    float3 old_side = normalize(cross(n, old_edge));
    float3 new_side = normalize(cross(n, new_edge));
    float before = dot(p - blade.a0, old_side);
    float after  = dot(p - blade.a1, new_side);
    float travel = before - after;
    float direction = travel > 0.0f ? 1.0f : -1.0f;
    float reach = 0.001f + radius;
    u = 0.0f;
    // Test the whole sweep, including fast frames. On reversal the ridge
    // beyond the old lip stays behind and can now run down the glass.
    if (abs(travel) < 1e-6f || before * direction < -0.0005f || after * direction >= reach)
        return false;

    float time = saturate(before / travel);
    float3 edge = lerp(old_edge, new_edge, time);
    edge -= n * dot(n, edge);
    u = dot(p - lerp(blade.a0, blade.a1, time), edge) / max(dot(edge, edge), 1e-8f);
    if (u < 0.0f || u > 1.0f)
        return false;
    p += new_side * (direction * reach - after);
    return true;
}

// A fast tip can travel many texels in one step. Re-seat the contact on the
// height map, following face changes but never transferring to the bodywork.
bool rain_blade_project(inout uint face, inout float3 p, out uint2 cell, out float3 normal)
{
    normal = 0.0f;
    [unroll]
    for (uint step = 0; step < 2; ++step)
    {
        float2 offset;
        if (!rain_locate(face, p, cell, offset) || rain_kind(cell) == 0u)
            return false;
        normal = rain_normal(cell);
        uint axis = face / 2u;
        p[axis] = rain_depth(cell, axis, offset, normal);
        if (rain_windshield(cell))
            return true;
        face = rain_face(normal);
    }
    return false;
}

void rain_push_drop(uint i, RainBlade blade)
{
    RainParticle d = rain_particles[i];
    if (d.mass <= 0.0f)
        return;
    uint2 cell;
    float2 offset;
    if (!rain_locate(d.face, d.position, cell, offset) || !rain_windshield(cell))
        return;

    float3 n = rain_normal(cell);
    float3 p = d.position;
    float u;
    if (!rain_blade_contact(blade, n, drop_radius(d.mass), p, u))
        return;
    uint face = d.face;
    float3 target_normal;
    if (rain_blade_project(face, p, cell, target_normal))
    {
        d.face = face;
        d.position = p;
        n = target_normal;
    }
    // Slide freely along the lip. Keep the particle's water and sediment,
    // including when it reaches the seal and can only flow along the rim.
    float3 along = blade.b1 - blade.a1;
    along = normalize(along - n * dot(n, along));
    float3 impulse = rain_blade_velocity(blade, u, n);
    d.velocity = along * dot(d.velocity, along) + impulse;
    d.lean = impulse * 2.0f;
    d.steer = d.remaining = 0.0f;
    rain_particles[i] = d;
}

// Clear has already committed the trails. Reuse the empty pending film as
// fixed-point mass (10 ng units). Each source is consumed exactly once and
// many rows of mist can converge on the same leading-edge texel.
void rain_push_film(uint face, uint2 cell, RainBlade blade, float clock)
{
    float mg = rain_mg(cell, clock);
    if (mg <= 0.0f)
        return;
    float3 p = rain_position(face, cell, 0.0f);
    float u;
    if (!rain_blade_contact(blade, rain_normal(cell), 0.5f * rain_pitch(), p, u))
        return;
    uint2 target;
    float3 n;
    if (!rain_blade_project(face, p, target, n))
        return;
    InterlockedAdd(rain_film[rain_index(target)], uint(mg * 100000.0f + 0.5f));
    tex_car_rain_micro_uav[cell] = 0.0f;
}

void rain_release_film(uint face, uint2 cell, RainBlade blade, float clock)
{
    uint amount = rain_film[rain_index(cell)];
    if (amount == 0u)
        return;
    rain_film[rain_index(cell)] = 0u;
    float mg = rain_mg(cell, clock) + float(amount) * 1e-5f;
    // Preserve subcritical beads and any overflow in the surface film.
    if (mg >= rain_glass_bead_mg)
    {
        uint i = rain_allocate();
        if (i != rain_none)
        {
            RainParticle d = (RainParticle)0;
            d.position = rain_position(face, cell, 0.0f);
            float3 edge = blade.b1 - blade.a1;
            float u = saturate(dot(d.position - blade.a1, edge) / dot(edge, edge));
            d.velocity = rain_blade_velocity(blade, u, rain_normal(cell));
            d.lean = d.velocity * 2.0f;
            d.mass = mg * 1e-6f;
            d.face = face;
            d.seed = hash_unit_high24(hash_mix(rain_index(cell) ^ i));
            rain_particles[i] = d;
            rain_loads[i] = (RainLoad)0;
            mg = 0.0f;
        }
    }
    tex_car_rain_micro_uav[cell] = float2(mg, clock);
}

[numthreads(64, 1, 1)]
void main_cs(uint3 tid : SV_DispatchThreadID)
{
    RainBlade blade;
    blade.a0 = pass_float3(pass_car_rain::previous_start);
    blade.b0 = pass_float3(pass_car_rain::previous_end);
    blade.a1 = pass_float3(pass_car_rain::current_start);
    blade.b1 = pass_float3(pass_car_rain::current_end);
    uint count = pass_uint(pass_car_rain::count);
    bool gather = pass_uint(pass_car_rain::phase) == pass_car_rain::gather;
    if (tid.x >= count)
    {
        if (gather && tid.x - count < CAR_RAIN_CAPACITY)
            rain_push_drop(tid.x - count, blade);
        return;
    }
    uint entry = rain_paint[tid.x];
    uint2 cell = rain_cell(entry);
    if (gather)
        rain_push_film(entry >> 24u, cell, blade, buffer_frame.rain_car_origin.w);
    else
        rain_release_film(entry >> 24u, cell, blade, buffer_frame.rain_car_origin.w);
}
