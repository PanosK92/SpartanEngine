/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= includes ===================
#include "common.hlsl"
#include "motion_blur_common.hlsl"
//==============================

/*------------------------------------------------------------------------------
    The travel of a photo taken while the game is paused. Every moving body and
    the camera are known exactly, so a pixel is integrated by asking, for each
    moment of the exposure, which surface was in front of it then. A car streaks
    past its own outline and uncovers the road behind it, which a filter along
    the velocity buffer cannot do.
------------------------------------------------------------------------------*/

// bodies of four rows each, then the body slot of every motion id, four to a row, see Renderer::UpdatePhotoMotion
RWStructuredBuffer<uint4> photo_motion : register(u57);

static const uint  BODY_ROWS         = 4;
static const uint  BODY_SLOTS        = 64;
static const uint  WORLD             = 0;    // the slot of everything that stands still
static const uint  CANDIDATE_MAX     = 4;    // moving bodies considered for one pixel
static const int   SAMPLES_MIN       = 8;
static const int   SAMPLES_MAX       = 96;
static const int   REFINE_STEPS      = 4;
static const int   OCCLUDER_TAPS     = 12;   // looking each way for something nearer that sweeps over the pixel
static const int   BODY_TAPS         = 16;   // looking each way for the part of a body that sweeps over the pixel
static const float SHIFT_MAX         = 0.4f; // of the screen
static const float RANGE_SKY         = 1e6f;
static const float SHUTTER_EASE      = 0.5f; // of each half of the exposure is spent opening or closing, a streak has no hard end
static const int   FILL_DIRECTIONS   = 32;   // looking around for what a body hides
static const int   FILL_STEPS        = 18;
static const int   FILL_SLIDES       = 12;   // moments of the exposure the main two of those are looked at

struct moving_body
{
    float3 position; // relative to the camera, it turns about this point
    float  radius;
    float3 linear_velocity; // relative to the travel of the camera
    float3 angular_velocity;
    float3 center;
};

moving_body body_load(uint slot)
{
    float4 row_0 = asfloat(photo_motion[slot * BODY_ROWS + 0]);
    float4 row_1 = asfloat(photo_motion[slot * BODY_ROWS + 1]);
    float4 row_2 = asfloat(photo_motion[slot * BODY_ROWS + 2]);
    float4 row_3 = asfloat(photo_motion[slot * BODY_ROWS + 3]);

    moving_body body;
    body.position         = row_0.xyz;
    body.radius           = row_0.w;
    body.linear_velocity  = row_1.xyz;
    body.angular_velocity = row_2.xyz;
    body.center           = row_3.xyz;
    return body;
}

// what the frame shows there and its depth, the glass of a moving body counts as the body, see Renderer::Pass_PhotoGlass
uint surface_at(float2 uv, out float raw)
{
    float2 tap   = gbuffer_uv(uv) * get_render_uv_scale();
    float glass  = tex3.SampleLevel(samplers[sampler_point_clamp], tap, 0).r;
    raw          = tex_depth.SampleLevel(samplers[sampler_point_clamp], tap, 0).r;
    uint id      = 0;
    if (glass > 0.0f && glass >= raw)
    {
        id  = (uint)(tex2.SampleLevel(samplers[sampler_point_clamp], tap, 0).r + 0.5f);
        raw = glass;
    }
    else if (raw > 0.0f)
    {
        float packed = abs(tex_velocity.SampleLevel(samplers[sampler_point_clamp], tap, 0).z);
        id           = packed > 0.0f ? unpack_material_index(packed) : 0;
    }
    if (id == 0 || id >= pass_uint(pass_photo_motion::id_count))
        return WORLD;
    return photo_motion[BODY_SLOTS * BODY_ROWS + id / 4][id % 4];
}

float3 color_at(float2 uv)
{
    return tex.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0).rgb;
}

// The pixels along an outline are a mix of the body and what is behind it. The body leaves during the exposure,
// so its share has to go too or it stays behind as a thin drawing of the outline.
float2 clear_of_bodies(float2 uv, float2 resolution)
{
    static const float2 around[8] =
    {
        float2(1.0f, 0.0f), float2(-1.0f, 0.0f), float2(0.0f, 1.0f), float2(0.0f, -1.0f),
        float2(0.7f, 0.7f), float2(-0.7f, 0.7f), float2(0.7f, -0.7f), float2(-0.7f, -0.7f)
    };
    float2 away = 0.0f;
    [loop]
    for (int i = 0; i < 8; ++i)
    {
        float raw;
        if (surface_at(uv + around[i] * 2.0f / resolution, raw) != WORLD)
            away -= around[i];
    }
    float amount = length(away);
    if (amount < 0.1f)
        return uv;
    float2 moved = uv + away / amount * 2.5f / resolution;
    float moved_raw;
    return surface_at(moved, moved_raw) == WORLD ? moved : uv;
}

// where a point of the body is, time seconds from the middle of the exposure
float3 body_move(moving_body body, float3 position, float time)
{
    float speed = length(body.angular_velocity);
    if (speed > 1e-4f)
    {
        float3 axis   = body.angular_velocity / speed;
        float3 offset = position - body.position;
        float s, c;
        sincos(speed * time, s, c);
        position = body.position + offset * c + cross(axis, offset) * s + axis * dot(axis, offset) * (1.0f - c);
    }
    return position + body.linear_velocity * time;
}

// how far the point moves on screen by that time, range is its distance then
float2 body_shift(moving_body body, float3 position, float time, out float range)
{
    float depth_now, depth_then;
    float3 moved = body_move(body, position, time);
    float2 now   = screen_point(position, depth_now);
    float2 then  = screen_point(moved, depth_then);
    range        = length(moved);
    if (depth_now <= 0.0f || depth_then <= 0.05f)
        return 0.0f;
    float2 shift = then - now;
    float amount = length(shift);
    return amount > SHIFT_MAX ? shift * (SHIFT_MAX / amount) : shift;
}

// Where the frame shows what the world puts over uv at that time. The point there now is moved back, which is exact
// for a road or a wall that runs the way the camera travels, close to the camera nothing else gets there.
float2 world_source(moving_body world, float2 uv, float3 position, float time)
{
    float depth;
    float2 source = screen_point(body_move(world, position, -time), depth);
    return depth > 0.05f ? source : -1.0f;
}

// what comes from outside the frame or from behind a body is taken from as far the other way
float2 world_beside(moving_body world, float2 uv, float3 position, float time)
{
    float2 sources[2] = { world_source(world, uv, position, time), world_source(world, uv, position, -time) };
    float raw;
    [loop]
    for (int i = 0; i < 2; ++i)
    {
        if (any(sources[i] != uv) && is_valid_uv(sources[i]) && surface_at(sources[i], raw) == WORLD)
            return sources[i];
    }
    return uv;
}

struct surface_hit
{
    bool   found;
    float2 uv;     // where the frame shows the surface that covers the pixel, or the last place looked at
    uint   slot;   // what is there
    float  range;
};

// Finds the point of one body that is in front of the pixel at that time: it is shown where the pixel
// is minus how far it moves, which depends on the point, so the guess is refined until it agrees.
surface_hit trace(float2 uv, float2 resolution, uint slot, moving_body body, float time, float2 guess, float slack)
{
    surface_hit hit;
    hit.found = false;
    hit.uv    = uv - guess;
    hit.slot  = WORLD;
    hit.range = RANGE_SKY;
    [loop]
    for (int i = 0; i < REFINE_STEPS; ++i)
    {
        if (!is_valid_uv(hit.uv))
        {
            hit.slot = ~0u;
            return hit;
        }
        float raw;
        hit.slot     = surface_at(hit.uv, raw);
        hit.range    = RANGE_SKY;
        float2 shift = 0.0f;
        if (hit.slot != slot)
            return hit;
        shift = body_shift(body, view_point(hit.uv, max(raw, 1e-6f)), time, hit.range);
        if (raw <= 0.0f)
            hit.range = RANGE_SKY;

        // the steps can circle between two parts of the body at different depths, either of them is close enough by then
        float error = length((hit.uv + shift - uv) * resolution);
        if (error < 1.0f || (i == REFINE_STEPS - 1 && error < max(2.0f, slack * length(shift * resolution))))
        {
            hit.found = true;
            return hit;
        }
        hit.uv = uv - shift;
    }
    return hit;
}

// the same for the world where no moving body is near, only the depth matters then
bool trace_plain(float2 uv, float2 resolution, moving_body world, float time, float2 guess, out float2 place, out float place_range)
{
    place       = uv - guess;
    place_range = RANGE_SKY;
    [loop]
    for (int i = 0; i < REFINE_STEPS; ++i)
    {
        if (!is_valid_uv(place))
            return false;
        float raw    = tex_depth.SampleLevel(samplers[sampler_point_clamp], gbuffer_uv(place) * get_render_uv_scale(), 0).r;
        float2 shift = body_shift(world, view_point(place, max(raw, 1e-6f)), time, place_range);
        place_range  = raw > 0.0f ? place_range : RANGE_SKY;
        float error  = length((place + shift - uv) * resolution);
        if (error < 1.0f || (i == REFINE_STEPS - 1 && error < max(2.0f, 0.25f * length(shift * resolution))))
            return true;
        place = uv - shift;
    }
    return false;
}

// What a body hides cannot be known, so the views around it are folded in over its outline and blended, the nearest
// outline counting most. It meets the real view at the outline, whatever its slant, and softens further in.
// Kerbs and road markings mostly run the way the body travels, so looking that way carries them on behind it.
// places are where to look, shares add up to the total that is returned.
float fill_search(float2 uv, float2 resolution, float2 travel, float noise, float reach, out float2 places[FILL_DIRECTIONS], out float shares[FILL_DIRECTIONS])
{
    float weight = 0.0f;
    float ahead  = atan2(travel.y, travel.x);
    [loop]
    for (int d = 0; d < FILL_DIRECTIONS; ++d)
    {
        float s, c;
        places[d] = uv;
        shares[d] = 0.0f;
        // the others are scattered, repeated at fixed angles a marking would fan out into rays
        bool along = d % (FILL_DIRECTIONS / 2) == 0;
        float turn = (d + (along ? 0.0f : noise - 0.5f)) * 6.2831853f / FILL_DIRECTIONS;
        sincos(ahead + turn, s, c);
        float2 direction = float2(c, s) / resolution;
        float inside     = 0.0f;
        float outside    = 0.0f;
        float distance   = 1.5f;
        float raw;
        [loop]
        for (int k = 0; k < FILL_STEPS; ++k)
        {
            float2 tap = uv + direction * distance;
            if (!is_valid_uv(tap))
                break;
            if (surface_at(tap, raw) == WORLD)
            {
                outside = distance;
                break;
            }
            inside    = distance;
            distance *= 1.4f;
        }
        if (outside == 0.0f)
            continue;
        [loop]
        for (int step = 0; step < 6; ++step)
        {
            float middle = (inside + outside) * 0.5f;
            if (surface_at(uv + direction * middle, raw) == WORLD)
                outside = middle;
            else
                inside = middle;
        }
        // past the pixels that are a mix of the body and the view
        float edge  = outside + 2.5f;
        float2 fold = uv + direction * (edge + outside * reach);
        if (!is_valid_uv(fold) || surface_at(fold, raw) != WORLD)
            fold = uv + direction * edge;
        if (!is_valid_uv(fold) || surface_at(fold, raw) != WORLD)
            continue;
        // the outline is only known to the pixel, so close to it no single way out may decide the color
        float away   = outside + 1.5f;
        float amount = (along ? 1.0f : 0.04f + 0.3f * saturate(1.0f - outside / 12.0f)) * rcp(away * away * away * away);
        places[d]    = fold;
        shares[d]    = amount;
        weight      += amount;
    }
    return weight;
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    float2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    if (any(thread_id.xy >= uint2(resolution)))
        return;

    float2 uv      = (thread_id.xy + 0.5f) / resolution;
    float4 center  = tex.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0);
    float  shutter = pass_float(pass_photo_motion::shutter) / (1.0f - 0.5f * SHUTTER_EASE);
    float  raw;
    uint   own     = surface_at(uv, raw);
    float3 here    = view_point(uv, max(raw, 1e-6f));
    float3 ray     = normalize(view_point(uv, 0.5f));
    float  noise   = noise_blue(float2(thread_id.xy), false);
    float  range;

    moving_body world = body_load(WORLD);
    bool world_moves  = dot(world.linear_velocity, world.linear_velocity) + dot(world.angular_velocity, world.angular_velocity) > 1e-4f;

    // the moving bodies whose path crosses this pixel, nearest first
    uint        slots[CANDIDATE_MAX];
    moving_body bodies[CANDIDATE_MAX];
    float3      ahead[CANDIDATE_MAX];  // the part of the body that covers the pixel later in the exposure
    float3      behind[CANDIDATE_MAX]; // and the one that covered it earlier
    uint count    = 0;
    float longest = 0.0f;
    uint body_count = min(pass_uint(pass_photo_motion::body_count), BODY_SLOTS - 1);
    [loop]
    for (uint i = 1; i <= body_count && count < CANDIDATE_MAX; ++i)
    {
        moving_body body = body_load(i);
        float reach      = body.radius + length(body.linear_velocity) * shutter * 0.5f;
        float along      = max(dot(body.center, ray), 0.0f);
        float3 miss      = body.center - ray * along;
        if (i != own && dot(miss, miss) > reach * reach)
            continue;
        float3 about = i == own ? here : body.center;
        if (i != own && dot(body.linear_velocity, body.linear_velocity) + dot(body.angular_velocity, body.angular_velocity) < 1e-4f)
            continue;
        slots[count]  = i;
        bodies[count] = body;
        ahead[count]  = about;
        behind[count] = about;
        if (i != own)
        {
            // the near side of a car moves further on screen than its middle, so start from what is really there
            [loop]
            for (int side = 0; side < 2; ++side)
            {
                [loop]
                for (int k = 0; k < BODY_TAPS; ++k)
                {
                    float fraction = (k + noise) / BODY_TAPS;
                    float2 tap     = uv - body_shift(body, about, (side == 0 ? 0.6f : -0.6f) * shutter * fraction, range);
                    float tap_raw;
                    if (is_valid_uv(tap) && surface_at(tap, tap_raw) == i)
                    {
                        if (side == 0)
                            ahead[count] = view_point(tap, tap_raw);
                        else
                            behind[count] = view_point(tap, tap_raw);
                        break;
                    }
                }
            }
            longest = max(longest, length(body_shift(body, ahead[count], shutter * 0.5f, range) * resolution));
            longest = max(longest, length(body_shift(body, behind[count], shutter * -0.5f, range) * resolution));
        }
        count++;
        longest = max(longest, length(body_shift(body, about, shutter * 0.5f, range) * resolution));
        longest = max(longest, length(body_shift(body, about, shutter * -0.5f, range) * resolution));
    }

    // the world slides past a travelling camera, all of it along lines through one point of the screen
    float2 world_shift = 0.0f;
    float3 near_point  = here;
    bool   near_found  = false;
    bool   meets_body  = own != WORLD;
    if (world_moves)
    {
        world_shift = body_shift(world, here, shutter * 0.5f, range);
        longest     = max(longest, length(world_shift * resolution));
        longest     = max(longest, length(body_shift(world, here, shutter * -0.5f, range) * resolution));

        // something nearer moves further, a lamp post can pass over a pixel it does not cover now
        float2 direction = body_shift(world, ray * 20.0f, shutter * 0.5f, range);
        if (length(direction) > 1e-6f)
        {
            direction = normalize(direction * resolution) / resolution;
            float nearest = raw > 0.0f ? length(here) * 0.92f : RANGE_SKY;
            [loop]
            for (int k = 0; k < OCCLUDER_TAPS * 2; ++k)
            {
                float side     = (k & 1) ? -1.0f : 1.0f;
                float fraction = ((k >> 1) + noise) / OCCLUDER_TAPS;
                float distance = (2.0f + 0.16f * resolution.x * fraction * fraction) * side;
                float2 tap     = uv + direction * distance;
                if (!is_valid_uv(tap))
                    continue;
                float tap_raw;
                uint tap_slot = surface_at(tap, tap_raw);
                meets_body    = meets_body || tap_slot != WORLD;
                if (tap_raw <= 0.0f)
                    continue;
                float3 tap_point = view_point(tap, tap_raw);
                float tap_range  = length(tap_point);
                if (tap_range >= nearest || tap_slot != WORLD)
                    continue;
                float sweep = length(body_shift(world, tap_point, shutter * 0.5f, range) * resolution);
                if (sweep < abs(distance))
                    continue;
                nearest    = tap_range;
                near_point = tap_point;
                near_found = true;
                longest    = max(longest, sweep);
            }
        }
    }

    if (longest < 0.5f)
    {
        tex_uav[thread_id.xy] = center;
        return;
    }

    // the camera's own car stays where it is, only something nearer can pass over it
    if (own != WORLD && count == 1 && !near_found)
    {
        moving_body body = body_load(own);
        if (dot(body.linear_velocity, body.linear_velocity) + dot(body.angular_velocity, body.angular_velocity) < 1e-4f)
        {
            tex_uav[thread_id.xy] = center;
            return;
        }
    }

    bool   plain    = world_moves && count == 0 && !meets_body;
    float2 still_uv = !world_moves && own == WORLD ? clear_of_bodies(uv, resolution) : uv;

    // looked up once, only for a pixel whose body moves off it
    float2 places[FILL_DIRECTIONS];
    float  shares[FILL_DIRECTIONS];
    float  fill     = 0.0f;
    float3 backdrop = here; // about where the view behind the body is
    if (own != WORLD)
    {
        float2 travel = body_shift(body_load(own), here, shutter * 0.5f, range) * resolution;
        if (length(travel) > 0.5f)
            fill = fill_search(uv, resolution, travel, noise, world_moves ? 0.2f : 1.0f, places, shares); // the slide already varies it
        if (fill > 0.0f)
        {
            uint best = 0;
            [loop]
            for (uint d = 1; d < FILL_DIRECTIONS; ++d)
                best = shares[d] > shares[best] ? d : best;
            float backdrop_raw;
            surface_at(places[best], backdrop_raw);
            backdrop = view_point(uv, max(backdrop_raw, 1e-6f));
        }
    }

    int samples      = clamp((int)ceil(longest * 1.2f), SAMPLES_MIN, SAMPLES_MAX);
    float3 color_sum = 0.0f;
    float weight_sum = 0.0f;
    float hidden_sum = 0.0f; // while the pixel shows what a body hides now
    float hidden_from = shutter;
    float hidden_to   = -shutter;
    [loop]
    for (int n = 0; n < samples; ++n)
    {
        float time       = (((float)n + noise) / samples - 0.5f) * shutter;
        float open       = smoothstep(0.0f, SHUTTER_EASE, 1.0f - abs(time / shutter) * 2.0f);
        if (plain)
        {
            float2 place, near_place;
            float place_range, near_range;
            bool found = trace_plain(uv, resolution, world, time, uv - world_source(world, uv, here, time), place, place_range);
            if (near_found && trace_plain(uv, resolution, world, time, body_shift(world, near_point, time, range), near_place, near_range) && (!found || near_range < place_range))
            {
                place = near_place;
                found = true;
            }
            if (!found)
                place = world_beside(world, uv, here, time);
            color_sum  += color_at(place) * open;
            weight_sum += open;
            continue;
        }

        float best_range = 1e30f;
        float2 best_uv   = uv;
        bool  covered    = false;
        bool  revealed   = false; // a glimpse of what a body hides, from right beside it
        float2 reveal_uv = uv;

        [loop]
        for (uint b = 0; b < count; ++b)
        {
            float3 about    = time >= 0.0f ? ahead[b] : behind[b];
            float2 guess    = body_shift(bodies[b], about, time, range);
            surface_hit hit = trace(uv, resolution, slots[b], bodies[b], time, guess, slots[b] == own ? 0.25f : 0.03f);
            if (hit.found && hit.range < best_range)
            {
                best_range = hit.range;
                best_uv    = hit.uv;
                covered    = true;
            }
            else if (!hit.found && hit.slot == WORLD)
            {
                revealed  = true;
                reveal_uv = hit.uv;
            }
        }

        float2 guess    = world_moves ? uv - world_source(world, uv, backdrop, time) : 0.0f;
        surface_hit hit = trace(uv, resolution, WORLD, world, time, guess, 0.25f);
        if (!hit.found && hit.slot == WORLD)
        {
            revealed  = true;
            reveal_uv = hit.uv;
        }
        if (hit.found && hit.range < best_range)
        {
            best_range = hit.range;
            best_uv    = !world_moves ? still_uv : meets_body ? clear_of_bodies(hit.uv, resolution) : hit.uv;
            covered    = true;
        }
        if (near_found)
        {
            hit = trace(uv, resolution, WORLD, world, time, body_shift(world, near_point, time, range), 0.25f);
            if (hit.found && hit.range < best_range)
            {
                best_uv = hit.uv;
                covered = true;
            }
        }

        if (!covered && revealed && fill > 0.0f)
        {
            hidden_sum += open;
            hidden_from = min(hidden_from, time);
            hidden_to   = max(hidden_to, time);
            continue;
        }
        if (!covered && world_moves && own == WORLD)
        {
            // what slides over the pixel then is behind a body now, so take what is as far the other way.
            // leaving it out would count the body twice along its edge and draw its outline
            best_uv = clear_of_bodies(world_beside(world, uv, here, time), resolution);
            covered = true;
        }

        if (covered || revealed)
        {
            color_sum  += color_at(covered ? best_uv : reveal_uv) * open;
            weight_sum += open;
        }
    }

    // the view behind a body, sliding past like the rest of the world if the camera travels
    if (hidden_sum > 0.0f)
    {
        // blended by fourth roots, a sliver of sky is so much brighter than a wall that a plain average would light up the outline
        float3 hidden = 0.0f;
        [loop]
        for (uint d = 0; d < FILL_DIRECTIONS; ++d)
        {
            if (shares[d] <= 0.0f)
                continue;
            if (!world_moves)
            {
                hidden += sqrt(sqrt(max(color_at(places[d]), 0.0f))) * (shares[d] / fill);
                continue;
            }
            float place_raw;
            surface_at(places[d], place_raw);
            float3 place_point = view_point(places[d], max(place_raw, 1e-6f));
            float2 way         = (places[d] - uv) * resolution;
            float reach        = length(way);
            way               /= max(reach, 1e-3f);
            int taps           = d % (FILL_DIRECTIONS / 2) == 0 ? FILL_SLIDES : 1;
            float3 streak      = 0.0f;
            [loop]
            for (int t = 0; t < taps; ++t)
            {
                // only sideways, what is needed lies between here and the outline and must not run on past it
                float time    = lerp(hidden_from, hidden_to, (t + frac(noise + d * 0.618034f)) / taps);
                float2 source = world_source(world, places[d], place_point, time);
                float2 slide  = is_valid_uv(source) ? (source - places[d]) * resolution : 0.0f;
                slide        -= way * dot(slide, way);
                slide        *= min(1.0f, (reach + 4.0f) / max(length(slide), 1e-3f));
                float2 place  = places[d] + slide / resolution;
                float tap_raw;
                streak       += color_at(is_valid_uv(place) && surface_at(place, tap_raw) == WORLD ? clear_of_bodies(place, resolution) : places[d]);
            }
            hidden += sqrt(sqrt(max(streak / taps, 0.0f))) * (shares[d] / fill);
        }
        hidden *= hidden;
        hidden *= hidden;
        color_sum  += hidden * hidden_sum;
        weight_sum += hidden_sum;
    }

    tex_uav[thread_id.xy] = weight_sum > 0.0f ? float4(color_sum / weight_sum, center.a) : center;
}
