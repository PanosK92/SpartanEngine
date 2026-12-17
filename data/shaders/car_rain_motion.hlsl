/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// Contact angle hysteresis on waxed paint and glass. A wet track releases a
// bead more easily, while dirt, scratches and the local coating hold it back.
uint rain_coating_hash(uint2 cell)
{
    return hash_mix(cell.x * 1664525u + cell.y * 22695477u + 1013904223u);
}

float rain_contact_pin(uint2 cell, float clock, bool glass, RainParticle d)
{
    float coarse = float(rain_coating_hash(cell >> 2u) & 65535u) / 65535.0f;
    float fine   = float(rain_coating_hash(cell + uint2(7919u, 104729u)) & 65535u) / 65535.0f;
    float wet    = saturate(rain_mg(cell, clock) / max(rain_residue(), 1e-6f));
    if (glass)
    {
        // A receding contact line slips more easily than a stationary one.
        // Only a freshly wetted channel can sustain that lubrication.
        float2 film = rain_micro(cell);
        wet *= exp2(-max(0.0f, clock - film.y) * 0.9f);
        float slip = smoothstep(0.0f, 0.035f, length(d.velocity));
        float hysteresis = lerp(0.10f, 0.031f, wet) * (1.0f - 0.39f * slip);
        return drop_pinning(hysteresis) * (0.30f + 0.42f * (coarse + fine) + 0.56f * d.seed + rain_snag(cell));
    }
    return drop_pinning(lerp(0.25f, 0.08f, wet)) * (0.6f + 0.4f * (coarse + fine) + rain_snag(cell));
}

// Neighbouring contact patches see the same variation in the coating. The
// two length scales are in metres on the panel and stay fixed as it turns.
float rain_coating_sample(int2 cell, float2 side)
{
    uint h = rain_coating_hash(uint2(cell));
    return dot(float2(h & 65535u, h >> 16u) / 32768.0f - 1.0f, side);
}

float rain_coating_bias(float2 uv, float2 side)
{
    int2 c   = int2(floor(uv));
    float2 f = frac(uv);
    float a  = lerp(rain_coating_sample(c, side), rain_coating_sample(c + int2(1, 0), side), f.x);
    float b  = lerp(rain_coating_sample(c + int2(0, 1), side), rain_coating_sample(c + int2(1, 1), side), f.x);
    return lerp(a, b, f.y);
}

// Look downstream for beads and channels that could wet one side of the
// advancing rim. Measure distances on the surface, including its curvature.
float rain_wetting_course(uint index, RainParticle d, uint2 cell, float3 normal, float3 ahead, float3 side, float speed, float clock)
{
    float pitch   = rain_pitch();
    float3 front  = d.position + ahead * (2.25f * pitch);
    uint u        = rain_axis_u(d.face / 2u);
    uint v        = rain_axis_v(d.face / 2u);
    float2 uv     = float2(front[u], front[v]);
    float2 across = float2(side[u], side[v]);
    bool glass    = rain_windshield(cell);
    // The panel has a common grain, but the advancing edge of each cap
    // samples different defects. Vary smoothly with distance, never by frame.
    float2 shift  = glass ? frac(d.seed * float2(73.7f, 31.17f)) * 64.0f : 0.0f;
    float bias    = rain_coating_bias(uv / 0.041f, across) * (glass ? 0.32f : 0.85f)
                  + rain_coating_bias(uv / 0.013f + shift, across) * (glass ? 0.98f : 0.70f);
    float course  = bias / (1.0f + 1.6f * speed);

    uint2 centre;
    float2 offset;
    if (!rain_locate(d.face, front, centre, offset))
        return course;

    int4 rect    = int4(buffer_frame.rain_car_faces[d.face]);
    int2 lo      = max(int2(centre) - 2, rect.xy);
    int2 hi      = min(int2(centre) + 2, rect.xy + rect.zw - 1);
    float pull   = 0.0f;
    float weight = 0.0f;
    [loop]
    for (int y = lo.y; y <= hi.y; ++y)
    {
        [loop]
        for (int x = lo.x; x <= hi.x; ++x)
        {
            uint2 tap = uint2(x, y);
            if (all(tap == cell))
                continue;

            float3 target;
            float radius, strength;
            if (rain_neighbour(tap, index, target, radius))
            {
                float mass = (2.0f * drop_pi / 3.0f) * drop_water_density * radius * radius * radius;
                strength = min(4.0f, mass * 1e6f);
                // Only close menisci can bridge the gap. Distant large
                // drops must not funnel whole streams into the same path.
                if (glass)
                {
                    float gap = length(target - d.position) - radius - d.radius;
                    strength *= saturate(1.0f - gap / pitch);
                }
            }
            else
            {
                float2 film = rain_micro(tap);
                float age   = clock - film.y;
                if (film.x >= 0.0f || age <= 0.0f || age >= (glass ? 4.0f : 60.0f))
                    continue;

                // Recover the sub-texel centreline used by rain_car_trail.
                uint bits   = uint(-film.x);
                float tilt  = float(bits & 31u) / 15.0f - 1.0f;
                float bias  = (float((bits >> 6u) & 127u) - 63.0f) / 42.0f;
                float2 perp = (bits & 32u) != 0u ? float2(tilt, 1.0f) : float2(1.0f, tilt);
                target      = rain_position(d.face, tap, -bias * perp / (1.0f + tilt * tilt));
                strength    = float(bits >> 16u) / 255.0f * (glass ? 0.35f * exp2(-1.3f * age) : 1.0f - age / 60.0f);
            }

            float3 gap = (target - d.position) / pitch;
            float along = dot(gap, ahead);
            if (along < 0.65f || abs(dot(gap, normal)) > 0.7f)
                continue;

            float2 delta = float2(dot(gap, side), along - 2.0f);
            float w      = strength * saturate(1.0f - dot(delta, delta) / 6.25f);
            pull        += w * delta.x;
            weight      += w;
        }
    }
    float inertia = 0.55f + 1.5f * speed;
    return clamp((course * inertia + pull * 0.80f) / (inertia + weight), -1.0f, 1.0f);
}

static const float rain_motion_mass_min = 5e-8f; // kg, smaller beads return to the film

bool rain_walk(uint index, inout RainParticle d, inout uint2 cell, float3 normal, float speed, float dt, float clock)
{
    // Follow the tangent plane in half-texel steps. Carry the direction of
    // momentum separately from the local deflection of the contact patch.
    float pitch  = rain_pitch();
    uint steps   = clamp(uint(ceil(speed * dt / (0.5f * pitch))), 1u, 24u);
    float travel = min(speed * dt / float(steps), 0.5f * pitch);
    float3 ahead = d.velocity / speed;
    [loop]
    for (uint s = 0u; s < steps; ++s)
    {
        float3 side = cross(normal, ahead);
        // Sample by distance travelled, so a slow drop can reuse a course
        // across frames. The rim takes a few millimetres to turn into a track.
        if (d.remaining <= 0.0f)
        {
            d.course    = rain_wetting_course(index, d, cell, normal, ahead, side, speed, clock);
            d.remaining = pitch;
        }
        d.steer          = lerp(d.steer, d.course, travel / (travel + 0.0025f));
        float3 direction = normalize(ahead + side * d.steer);
        float3 p         = d.position + direction * travel;
        uint face        = d.face;
        uint2 next_cell;
        if (!rain_project(face, p, next_cell, normal))
            return false;

        d.remaining = face == d.face ? d.remaining - travel : 0.0f;
        d.position  = p;
        d.face      = face;
        ahead      -= normal * dot(ahead, normal);
        float tangent = length(ahead);
        if (speed * tangent <= 1e-6f)
        {
            d.velocity  = 0.0f;
            d.remaining = 0.0f;
            break;
        }
        ahead     /= tangent;
        d.velocity = ahead * speed;
        if (any(next_cell != cell))
        {
            cell = next_cell;
            rain_sweep(index, d, cell, direction, clock);
            if (d.mass < rain_motion_mass_min)
                break;
        }
    }
    return true;
}

// A fresh hit stamps the film even if all its water became a particle.
// Propagate a damped capillary pulse to nearby contact lines. Convert short
// ages on the evaporation clock back to seconds at the current ventilation.
float3 rain_impact_wave(RainParticle d, uint2 cell, float3 n, float clock, float clock_rate)
{
    float3 wave = 0.0f;
    int4 rect = int4(buffer_frame.rain_car_faces[d.face]);
    [unroll]
    for (int k = 0; k < 4; ++k)
    {
        int2 tap = int2(cell) + (k < 2 ? int2(2 * k - 1, 0) : int2(0, 2 * k - 5));
        if (any(tap < rect.xy) || any(tap >= rect.xy + rect.zw))
            continue;
        float2 m = rain_micro(uint2(tap));
        float age = (clock - m.y) / clock_rate;
        if (m.x < 0.0f || m.y <= 0.0f || age <= 0.0f || age > 0.38f || !rain_windshield(uint2(tap)))
            continue;
        float3 delta = d.position - rain_position(d.face, uint2(tap), 0.0f);
        delta -= n * dot(delta, n);
        float distance_m = length(delta);
        float t = max(0.0f, age - distance_m / 0.22f);
        float pulse = sin(48.0f * t) * exp(-13.0f * t);
        wave += delta * (pulse * saturate(1.0f - distance_m / 0.009f) / max(distance_m, 0.001f));
    }
    return wave;
}

// specific is gravity minus vehicle acceleration, air is wind minus vehicle
// velocity. All vectors are in the body frame, positions and radii in metres.
void rain_move(uint index, inout RainParticle d, float dt, float3 specific, float3 air, float dryness, float clock)
{
    uint2 cell;
    float2 offset;
    if (!rain_locate(d.face, d.position, cell, offset))
    {
        rain_wash(uint2(0, 0), index, 0u, 3u);
        d.mass = 0.0f;
        return;
    }

    float3 normal     = rain_normal(cell);
    bool glass        = rain_windshield(cell);
    float radius      = drop_radius(d.mass);
    float air_speed   = length(air);
    float wind_normal = dot(air, normal);
    bool sheltered    = air_speed > 0.01f && wind_normal > 0.2f * air_speed;
    float3 flow       = (air - normal * wind_normal) * drop_boundary_layer * (sheltered ? 0.25f : 1.0f);
    if (glass)
    {
        // Small caps sit deeper in the boundary layer. Blend into the wake
        // through a turn and use air speed relative to the moving cap.
        float wake = smoothstep(-0.1f, 0.5f, wind_normal / max(air_speed, 0.01f));
        float layer = lerp(0.12f, 0.64f, smoothstep(0.0005f, 0.0025f, radius));
        flow = (air - normal * wind_normal) * layer * (1.0f - 0.75f * wake) - d.velocity;
    }
    float flow_speed  = length(flow);
    float area        = 0.5f * drop_pi * radius * radius;
    float3 force      = specific * d.mass + flow * (0.5f * drop_air_density * drop_drag_coefficient * area * flow_speed);
    float outward     = dot(force, normal);
    if (outward > drop_hold_off(radius))
    {
        rain_wash(cell, index, 0u, 3u);
        d.mass = 0.0f;
        return;
    }

    float3 along = force - normal * outward;
    float pin    = rain_contact_pin(cell, clock, glass, d) * radius;
    float friction = drop_contact_friction;
    if (glass)
    {
        // Model the contact line as a relaxing cap. Store its strain in
        // radii so an acceleration first bends the cap, then mobilises the
        // footprint. Larger drops take longer to reverse their deformation.
        float clock_rate = drop_ventilation(air_speed * drop_boundary_layer, 0.00015f) * max(dryness / 0.03f, 1.0f);
        float3 wave = rain_impact_wave(d, cell, normal, clock, clock_rate);
        float stiffness = drop_pinning(0.045f) * radius + d.mass * 3.0f;
        float tau = min(0.15f, 0.032f + 3.5f * sqrt(d.mass / drop_surface_tension)) * lerp(0.8f, 1.2f, d.seed);
        float3 previous = d.lean - normal * dot(normal, d.lean);
        float3 target = along / stiffness + wave * 1.8f;
        float response = 1.0f - exp(-dt / tau);
        d.lean = lerp(previous, target, response);
        // Integrate the stress over the step rather than using the end
        // value for the whole frame. The remaining impulse goes into slip.
        along = (target + (previous - target) * (response * tau / dt)) * stiffness;
        friction *= lerp(0.56f, 0.86f, frac(d.seed * 11.7f));
    }
    else
    {
        d.lean = along / max(max(pin, 1e-9f), 0.5f * length(along));
    }

    // Solve for the speed after contact friction and the additional quadratic
    // drag of the spreading rim. Its resistance doubles at 0.18 m/s.
    float3 momentum = d.velocity * d.mass + along * dt;
    float impulse   = length(momentum);
    float drag_dt   = friction * radius * dt;
    float mass_drag = d.mass + drag_dt;
    float linear_v  = max(0.0f, impulse - pin * dt) / mass_drag;
    float k         = drag_dt / (mass_drag * 0.18f);
    float speed     = 2.0f * linear_v / (1.0f + sqrt(1.0f + 4.0f * k * linear_v));
    d.velocity      = momentum * (speed / max(impulse, 1e-20f));

    d.mass -= drop_evaporation(radius, dryness, flow_speed) * dt;
    if (d.mass < rain_motion_mass_min)
    {
        rain_settle(cell, max(d.mass, 0.0f), clock);
    }
    else if (speed < 1e-6f)
    {
        d.steer     = 0.0f;
        d.remaining = 0.0f;
        return;
    }
    else if (!rain_walk(index, d, cell, normal, speed, dt, clock))
    {
        rain_wash(cell, index, 0u, 3u);
        d.mass = 0.0f;
        return;
    }

    if (d.mass < rain_motion_mass_min)
    {
        rain_wash(cell, index, 0u, 2u);
        d.mass = 0.0f;
    }
}
