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
static const int   SAMPLES_MAX       = 40;
static const int   REFINE_STEPS      = 4;
static const int   OCCLUDER_TAPS     = 12;   // looking each way for something nearer that sweeps over the pixel
static const float SHIFT_MAX         = 0.4f; // of the screen
static const float RANGE_SKY         = 1e6f;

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

uint slot_at(float2 uv)
{
    float packed = abs(tex_velocity.SampleLevel(samplers[sampler_point_clamp], gbuffer_uv(uv) * get_render_uv_scale(), 0).z);
    uint id      = packed > 0.0f ? unpack_material_index(packed) : 0;
    if (id == 0 || id >= pass_uint(pass_photo_motion::id_count))
        return WORLD;
    return photo_motion[BODY_SLOTS * BODY_ROWS + id / 4][id % 4];
}

float3 color_at(float2 uv)
{
    return tex.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0).rgb;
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

struct surface_hit
{
    bool   found;
    float2 uv;     // where the frame shows the surface that covers the pixel, or the last place looked at
    uint   slot;   // what is there
    float  range;
};

// Finds the point of one body that is in front of the pixel at that time: it is shown where the pixel
// is minus how far it moves, which depends on the point, so the guess is refined until it agrees.
surface_hit trace(float2 uv, float2 resolution, uint slot, moving_body body, float time, float2 guess)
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
        float raw    = depth_raw(hit.uv);
        hit.slot     = raw > 0.0f ? slot_at(hit.uv) : WORLD;
        hit.range    = RANGE_SKY;
        float2 shift = 0.0f;
        if (hit.slot != slot)
            return hit;
        shift = body_shift(body, view_point(hit.uv, max(raw, 1e-6f)), time, hit.range);
        if (raw <= 0.0f)
            hit.range = RANGE_SKY;

        float2 error = hit.uv + shift - uv;
        if (length(error * resolution) < 1.0f)
        {
            hit.found = true;
            return hit;
        }
        hit.uv = uv - shift;
    }
    return hit;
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
    float  shutter = pass_float(pass_photo_motion::shutter);
    float  raw     = depth_raw(uv);
    uint   own     = raw > 0.0f ? slot_at(uv) : WORLD;
    float3 here    = view_point(uv, max(raw, 1e-6f));
    float3 ray     = normalize(view_point(uv, 0.5f));
    float  noise   = noise_blue(float2(thread_id.xy), false);
    float  range;

    moving_body world = body_load(WORLD);
    bool world_moves  = dot(world.linear_velocity, world.linear_velocity) + dot(world.angular_velocity, world.angular_velocity) > 1e-4f;

    // the moving bodies whose path crosses this pixel, nearest first
    uint        slots[CANDIDATE_MAX];
    moving_body bodies[CANDIDATE_MAX];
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
        slots[count]  = i;
        bodies[count] = body;
        count++;
        float3 about = i == own ? here : body.center;
        longest = max(longest, length(body_shift(body, about, shutter * 0.5f, range) * resolution));
        longest = max(longest, length(body_shift(body, about, shutter * -0.5f, range) * resolution));
    }

    // the world slides past a travelling camera, all of it along lines through one point of the screen
    float2 world_shift = 0.0f;
    float3 near_point  = here;
    bool   near_found  = false;
    if (world_moves)
    {
        world_shift = body_shift(world, here, shutter * 0.5f, range);
        longest     = max(longest, length(world_shift * resolution));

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
                float tap_raw = depth_raw(tap);
                if (tap_raw <= 0.0f)
                    continue;
                float3 tap_point = view_point(tap, tap_raw);
                float tap_range  = length(tap_point);
                if (tap_range >= nearest || slot_at(tap) != WORLD)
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

    int samples      = clamp((int)ceil(longest * 1.2f), SAMPLES_MIN, SAMPLES_MAX);
    float3 color_sum = 0.0f;
    float weight_sum = 0.0f;
    [loop]
    for (int n = 0; n < samples; ++n)
    {
        float time       = (((float)n + noise) / samples - 0.5f) * shutter;
        float best_range = 1e30f;
        float2 best_uv   = uv;
        bool  covered    = false;
        bool  revealed   = false; // a glimpse of what a body hides, from right beside it
        float2 reveal_uv = uv;

        [loop]
        for (uint b = 0; b < count; ++b)
        {
            float3 about    = slots[b] == own ? here : bodies[b].center;
            float2 guess    = body_shift(bodies[b], about, time, range);
            surface_hit hit = trace(uv, resolution, slots[b], bodies[b], time, guess);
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

        float2 guess    = world_moves ? body_shift(world, here, time, range) : 0.0f;
        surface_hit hit = trace(uv, resolution, WORLD, world, time, guess);
        if (!hit.found && hit.slot == WORLD)
        {
            revealed  = true;
            reveal_uv = hit.uv;
        }
        if (hit.found && hit.range < best_range)
        {
            best_range = hit.range;
            best_uv    = hit.uv;
            covered    = true;
        }
        if (near_found)
        {
            hit = trace(uv, resolution, WORLD, world, time, body_shift(world, near_point, time, range));
            if (hit.found && hit.range < best_range)
            {
                best_uv = hit.uv;
                covered = true;
            }
        }

        if (covered || revealed)
        {
            color_sum  += color_at(covered ? best_uv : reveal_uv);
            weight_sum += 1.0f;
        }
    }

    tex_uav[thread_id.xy] = weight_sum > 0.0f ? float4(color_sum / weight_sum, center.a) : center;
}
