/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_PHOTO_MOTION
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

    Nothing moves while it is on screen, so every frame takes a few moments of
    the exposure and adds them to those before.

    The surfaces are only known at the render resolution, so two by two pixels
    look for them together and then each reads its own color.
------------------------------------------------------------------------------*/

static const uint  BODY_ROWS         = 4;
static const uint  BODY_SLOTS        = 64;
static const uint  WORLD             = 0;    // the slot of everything that stands still
static const uint  CANDIDATE_MAX     = 4;    // moving bodies considered for one pixel
static const int   SAMPLES_MIN       = 8;
static const int   SAMPLES_MAX       = 80;
static const int   FRAMES_SHARING    = 10;   // those samples are spread over this many frames
static const int   FRAMES_SHARING_0  = 7;    // the first after a change has nothing before it to lean on
static const uint  LOOKS_SHARED      = 8;    // of each thread, see group_looks
static const uint  HISTORY_FRAMES    = 64;   // averaged
static const uint  HISTORY_SETTLED   = 64;   // from here a quarter of the groups is refreshed each frame
static const int   REFINE_STEPS      = 4;
static const int   MARCH_STEPS       = 16;   // following a view ray through a moving body
static const float MARCH_SPACING     = 12.0f; // pixels between those
static const uint  OCCLUDER_TAPS     = 4;    // of each thread, looking for something nearer that sweeps over the group
static const uint  OCCLUDER_ZONES    = 8;    // the nearest found in each is kept, four distances each way
static const float SHIFT_MAX         = 0.4f; // of the screen
static const float RANGE_SKY         = 1e6f;
static const float SHUTTER_EASE      = 0.5f; // of each half of the exposure is spent opening or closing, a streak has no hard end
static const int   FILL_DIRECTIONS   = 4;    // looking around for what a body hides, two of them other ones each frame
static const int   FILL_STEPS        = 18;
static const float FILL_SOFT         = 90.0f; // pixels inside the outline where what is filled in has lost its detail
static const int   FILL_SLIDES       = 3;    // moments of the exposure the main two of those are looked at

struct moving_body
{
    float3 position; // relative to the camera, it turns about this point
    float  radius;
    float3 linear_velocity; // relative to the travel of the camera
    float3 angular_velocity;
    float3 center;
    float3 extents;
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
    body.extents          = float3(row_1.w, row_2.w, row_3.w);
    return body;
}

#if defined(PHOTO_SURFACE)
// Which body every pixel shows and its depth, looked up once because the blur asks for it hundreds of times a pixel.
// The glass of a moving body counts as the body, see Renderer::Pass_PhotoGlass.
uint surface_load(int2 pixel, out float raw)
{
    float glass = tex3.Load(int3(pixel, 0)).r;
    raw         = tex_depth.Load(int3(pixel, 0)).r;
    uint id     = 0;
    if (glass > 0.0f && glass >= raw)
    {
        id  = (uint)(tex2.Load(int3(pixel, 0)).r + 0.5f);
        raw = glass;
    }
    else if (raw > 0.0f)
    {
        float packed = abs(tex_velocity.Load(int3(pixel, 0)).z);
        id           = packed > 0.0f ? unpack_material_index(packed) : 0;
    }
    if (id == 0 || id >= pass_uint(pass_photo_motion::id_count))
        return WORLD;
    return photo_motion[BODY_SLOTS * BODY_ROWS + id / 4][id % 4];
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    int2 size = int2(get_render_resolution_active());
    if (any(int2(thread_id.xy) >= size))
        return;

    float raw, raw_beside;
    uint slot   = surface_load(thread_id.xy, raw);
    bool beside = false; // the ring of clear_of_bodies can touch a body from here
    [loop]
    for (int i = 0; i < 25 && !beside && slot == WORLD; ++i)
    {
        int2 beside_pixel = int2(thread_id.xy) + int2(i % 5, i / 5) - 2;
        beside            = surface_load(clamp(beside_pixel, 0, size - 1), raw_beside) != WORLD;
    }
    tex_uav[thread_id.xy] = float4(slot + (beside ? 0.5f : 0.0f), raw, 0.0f, 0.0f);
}
#else

// what the frame shows there and its depth
uint surface_at(float2 uv, out float raw)
{
    float2 surface = tex2.SampleLevel(samplers[sampler_point_clamp], gbuffer_uv(uv) * get_render_uv_scale(), 0).rg;
    raw            = surface.y;
    return (uint)surface.x;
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
    float beside = tex2.SampleLevel(samplers[sampler_point_clamp], gbuffer_uv(uv) * get_render_uv_scale(), 0).r;
    if (beside == 0.0f)
        return uv;
    // no farther than it takes, the shadow under a tire is only a few pixels thick
    float2 place = uv;
    float2 ring  = 1.25f * max(1.0f, resolution / get_render_resolution_active()) / resolution;
    float raw;
    [loop]
    for (int k = 0; k < 3; ++k)
    {
        float2 away = 0.0f;
        [loop]
        for (int i = 0; i < 8; ++i)
        {
            if (surface_at(place + around[i] * ring, raw) != WORLD)
                away -= around[i];
        }
        float amount = length(away);
        if (amount < 0.1f)
            break;
        place += away / amount * ring * 0.8f;
    }
    return surface_at(place, raw) == WORLD ? place : uv;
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

// The path of a point of the world while the camera travels, in clip space. It hardly turns during an exposure, so the
// second power of time is as good as the real turn and costs a fraction of it.
struct world_path
{
    float3 position;
    float3 velocity;
    float3 bend;
    float4 clip;
    float4 clip_velocity;
    float4 clip_bend;
};

float4 clip_direction(float3 direction)
{
    matrix view_projection = pass_is_right_eye() ? buffer_frame.view_projection_unjittered_right : buffer_frame.view_projection_unjittered;
    return mul(float4(direction, 0.0f), view_projection);
}

world_path path_of(moving_body world, float3 position)
{
    world_path path;
    float3 turn        = cross(world.angular_velocity, position - world.position);
    path.position      = position;
    path.velocity      = world.linear_velocity + turn;
    path.bend          = 0.5f * cross(world.angular_velocity, turn);
    path.clip          = view_clip(position);
    path.clip_velocity = clip_direction(path.velocity);
    path.clip_bend     = clip_direction(path.bend);
    return path;
}

// where it is on screen at that time, depth is not positive behind the camera
float2 path_uv(world_path path, float time, out float depth)
{
    float4 clip = path.clip + (path.clip_velocity + path.clip_bend * time) * time;
    depth       = clip.w;
    return clip.w > 1e-6f ? ndc_to_uv(clip.xy / clip.w) : 0.0f;
}

float2 limit_shift(float2 shift)
{
    float amount = length(shift);
    return amount > SHIFT_MAX ? shift * (SHIFT_MAX / amount) : shift;
}

float2 path_shift(world_path path, float2 now, float time)
{
    float depth;
    float2 then = path_uv(path, time, depth);
    return depth > 0.05f ? limit_shift(then - now) : 0.0f;
}

// the same for a point that is looked at only once, now is where it is shown
float2 world_shift_at(moving_body world, float2 now, float3 position, float time, out float range)
{
    float3 turn  = cross(world.angular_velocity, position - world.position);
    float3 moved = position + (world.linear_velocity + turn + cross(world.angular_velocity, turn) * (0.5f * time)) * time;
    float depth;
    float2 then  = screen_point(moved, depth);
    range        = length(moved);
    return depth > 0.05f ? limit_shift(then - now) : 0.0f;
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

// Where the frame shows what the world puts over the pixel at that time. The point there now is moved back, which is exact
// for a road or a wall that runs the way the camera travels, close to the camera nothing else gets there.
float2 world_source(world_path path, float time)
{
    float depth;
    float2 source = path_uv(path, -time, depth);
    return depth > 0.05f ? source : -1.0f;
}

// what comes from outside the frame or from behind a body is taken from as far the other way
float2 world_beside(world_path path, float2 uv, float time)
{
    float2 sources[2] = { world_source(path, time), world_source(path, -time) };
    float2 source     = uv;
    float raw, farthest = 1e30f;
    [loop]
    for (int i = 0; i < 2; ++i)
    {
        // the farther one, what has just left the pixel must not come back
        if (any(sources[i] != uv) && is_valid_uv(sources[i]) && surface_at(sources[i], raw) == WORLD && raw < farthest)
        {
            source   = sources[i];
            farthest = raw * 0.8f;
        }
    }
    return source;
}

struct surface_hit
{
    bool   found;
    float2 uv;     // where the frame shows the surface that covers the pixel, or the last place looked at
    uint   slot;   // what is there
    float  range;
};

// Finds the point of the world that is in front of the pixel at that time: it is shown where the pixel
// is minus how far it moves, which depends on the point, so the guess is refined until it agrees.
// raw_min gives up on anything farther than that depth.
surface_hit trace(float2 uv, float2 resolution, moving_body world, float time, float2 guess, float raw_min)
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
        if (hit.slot != WORLD || raw < raw_min)
            return hit;
        shift = world_shift_at(world, hit.uv, view_point(hit.uv, max(raw, 1e-6f)), time, hit.range);
        if (raw <= 0.0f)
            hit.range = RANGE_SKY;

        // the steps can circle between two surfaces at different depths, either of them is close enough by then
        float error = length((hit.uv + shift - uv) * resolution);
        if (error < 1.0f || (i == REFINE_STEPS - 1 && error < max(2.0f, 0.25f * length(shift * resolution))))
        {
            hit.found = true;
            return hit;
        }
        hit.uv = uv - shift;
    }
    return hit;
}

// how far a point is behind the surface the frame shows there, negative in front of it, NOT_THERE if that is not the body
static const float NOT_THERE = -1e6f;
float body_probe(uint slot, float3 position, float4 clip, out float2 uv)
{
    float raw;
    uv = clip.w > 0.02f ? ndc_to_uv(clip.xy / clip.w) : -1.0f;
    if (!is_valid_uv(uv) || surface_at(uv, raw) != slot)
        return NOT_THERE;
    // view_point without the turn into the world, which does not change how far it is
    float4 view = mul(float4(uv_to_ndc(uv), max(raw, 1e-6f), 1.0f), get_projection_inverted());
    return length(position) - length(view.xyz / view.w);
}

// where a ray enters and leaves a box, it misses if the second is not larger
float2 box_span(float3 origin, float3 direction, float3 center, float3 extents)
{
    float3 slope  = rcp(select(abs(direction) < 1e-6f, 1e-6f, direction));
    float3 middle = (center - origin) * slope;
    float3 reach  = extents * abs(slope);
    float3 enter  = middle - reach;
    float3 leave  = middle + reach;
    return float2(max(max(enter.x, enter.y), enter.z), min(min(leave.x, leave.y), leave.z));
}

// Finds what the pixel sees of a moving body at that time. The view ray is taken back to where the body is now and followed
// into the frame. What the pixel shows now is only a hint of how far to go, taking it for the answer would stamp the outlines
// of the wheels into the streak. hint is that distance, zero if it shows something else.
surface_hit march(float2 uv, float2 resolution, float3 ray, uint slot, moving_body body, float time, float hint, float jitter)
{
    surface_hit hit;
    hit.found = false;
    hit.uv    = uv;
    hit.slot  = WORLD;
    hit.range = RANGE_SKY;

    float3 origin    = -body.linear_velocity * time;
    float3 direction = ray;
    float speed      = length(body.angular_velocity);
    if (speed > 1e-4f)
    {
        float3 axis   = body.angular_velocity / speed;
        float3 offset = origin - body.position;
        float s, c;
        sincos(-speed * time, s, c);
        origin    = body.position + offset * c + cross(axis, offset) * s + axis * dot(axis, offset) * (1.0f - c);
        direction = ray * c + cross(axis, ray) * s + axis * dot(axis, ray) * (1.0f - c);
    }
    float2 span      = box_span(origin, direction, body.center, body.extents + 0.05f);
    float first      = max(span.x, 0.3f);
    float last       = span.y;
    if (last <= first)
        return hit;

    float4 clip_origin = view_clip(origin);
    float4 clip_along  = clip_direction(direction);

    // mostly the surface is about as far as the one there now, then only what could be in front of it is left to look for
    surface_hit sure;
    sure.found = false;
    sure.uv    = uv;
    sure.slot  = slot;
    sure.range = hint;
    if (hint > 0.0f)
    {
        [loop]
        for (int i = 0; i < 3 && !sure.found; ++i)
        {
            sure.range = clamp(sure.range, first, last);
            float gap  = body_probe(slot, origin + direction * sure.range, clip_origin + clip_along * sure.range, sure.uv);
            if (gap == NOT_THERE)
                break;
            sure.found = abs(gap) < 0.015f;
            sure.range = sure.found ? sure.range : sure.range - gap;
        }
        if (sure.found)
        {
            last = sure.range * 0.99f - 0.05f;
            if (last <= first)
                return sure;
        }
    }

    float4 clip_first = clip_origin + clip_along * first;
    float4 clip_last  = clip_origin + clip_along * last;
    float2 uv_first   = ndc_to_uv(clip_first.xy / max(clip_first.w, 1e-6f));
    float2 uv_last    = ndc_to_uv(clip_last.xy / max(clip_last.w, 1e-6f));
    float path        = clip_first.w > 0.02f && clip_last.w > 0.02f ? length((uv_last - uv_first) * resolution) : 1e6f;
    int steps         = clamp((int)ceil(path / MARCH_SPACING), sure.found ? 1 : 2, MARCH_STEPS);

    float front      = first;
    float2 front_uv  = uv_first;
    bool front_there = false;
    [loop]
    for (int k = 1; k <= steps; ++k)
    {
        // even steps on screen, other ones each time or their spacing would show at the edges of the wheels
        float at  = rcp(lerp(rcp(first), rcp(last), k < steps || sure.found ? (k - jitter) / steps : 1.0f));
        float2 at_uv;
        float gap = body_probe(slot, origin + direction * at, clip_origin + clip_along * at, at_uv);
        if (gap < -0.005f)
        {
            front       = at;
            front_uv    = at_uv;
            front_there = gap != NOT_THERE;
            continue;
        }

        // it went through the surface since the last step
        float back     = at;
        float2 back_uv = at_uv;
        [loop]
        for (int i = 0; i < REFINE_STEPS + 1 && gap > 0.02f; ++i)
        {
            float test = (i & 1) == 0 ? max(back - gap, lerp(front, back, 0.1f)) : (front + back) * 0.5f;
            float2 test_uv;
            float test_gap = body_probe(slot, origin + direction * test, clip_origin + clip_along * test, test_uv);
            if (test_gap < -0.005f)
            {
                front       = test;
                front_uv    = test_uv;
                front_there = test_gap != NOT_THERE;
            }
            else
            {
                back    = test;
                back_uv = test_uv;
                gap     = test_gap;
            }
        }

        if (gap < 0.04f + 0.01f * back)
        {
            hit.found = true;
            hit.uv    = back_uv;
            hit.slot  = slot;
            hit.range = back;
            return hit;
        }

        // it went behind an edge, the part it meets there is not in the frame, so what is next to it stands in for it
        if (!hit.found && gap < 0.6f)
        {
            hit.found = true;
            hit.uv    = front_there ? front_uv : back_uv;
            hit.slot  = slot;
            hit.range = back;
        }
        front       = at;
        front_uv    = at_uv;
        front_there = true;
    }
    if (sure.found)
        return sure;
    return hit;
}

// the same for the world where no moving body is near, only the depth matters then
bool trace_plain(float2 uv, float2 resolution, moving_body world, float time, float2 guess, float raw_min, out float2 place, out float place_range)
{
    place       = uv - guess;
    place_range = RANGE_SKY;
    [loop]
    for (int i = 0; i < REFINE_STEPS; ++i)
    {
        if (!is_valid_uv(place))
            return false;
        float raw;
        surface_at(place, raw);
        if (raw < raw_min)
            return false;
        float2 shift = world_shift_at(world, place, view_point(place, max(raw, 1e-6f)), time, place_range);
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
// places are where to look, shares add up to the total that is returned. only is the one direction to look in, or all if negative.
float fill_search(float2 uv, float2 resolution, float2 travel, float noise, int only, out float2 places[FILL_DIRECTIONS], out float reaches[FILL_DIRECTIONS], out float shares[FILL_DIRECTIONS])
{
    float weight = 0.0f;
    float ahead  = atan2(travel.y, travel.x);
    [loop]
    for (int d = 0; d < FILL_DIRECTIONS; ++d)
    {
        float s, c;
        places[d] = uv;
        shares[d]  = 0.0f;
        reaches[d] = 0.0f;
        if (only >= 0 && d != only)
            continue;
        // the others are scattered, repeated at fixed angles a marking would fan out into rays
        bool along = d % (FILL_DIRECTIONS / 2) == 0;
        float turn = (d + (along ? 0.0f : frac(noise + d * 0.618034f) - 0.5f)) * 6.2831853f / FILL_DIRECTIONS;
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
        float2 fold = uv + direction * (outside + 2.5f);
        if (!is_valid_uv(fold) || surface_at(fold, raw) != WORLD)
            continue;
        // the outline is only known to the pixel, so close to it no single way out may decide the color
        float away   = outside + 1.5f;
        float amount = (along ? 1.0f : 0.6f + 4.5f * saturate(1.0f - outside / 12.0f)) * rcp(away * away * away * away);
        places[d]    = fold;
        reaches[d]   = outside;
        shares[d]    = amount;
        weight      += amount;
    }
    return weight;
}

// The moment of the exposure for an even number from 0 to 1. The shutter eases open and closed, so fewer of them fall
// near the ends and all of them count the same.
float shutter_moment(float even, float shutter)
{
    float side  = even * 2.0f - 1.0f;
    float light = (1.0f - abs(side)) * (1.0f - 0.5f * SHUTTER_EASE); // let in from the end up to that moment
    float open  = light + 0.5f * SHUTTER_EASE;
    if (light < 0.5f * SHUTTER_EASE)
    {
        // the integral of a smoothstep turned around
        float part = light / SHUTTER_EASE;
        float ease = pow(max(part, 1e-6f), 1.0f / 3.0f) * (1.0f + 0.52f * part);
        [unroll]
        for (int i = 0; i < 2; ++i)
            ease -= (ease * ease * ease * (1.0f - 0.5f * ease) - part) / max(ease * ease * (3.0f - 2.0f * ease), 1e-4f);
        open = saturate(ease) * SHUTTER_EASE;
    }
    return (side < 0.0f ? -0.5f : 0.5f) * (1.0f - open) * shutter;
}

// adds what this frame saw to the frames before
void store(uint2 pixel, float3 sum, float weight, float alpha)
{
    uint frames    = pass_uint(pass_photo_motion::history);
    float4 history = float4(sum, weight);
    if (frames > 0)
        history = lerp(tex_uav2[pixel], history, rcp(min(frames + 1.0f, (float)HISTORY_FRAMES)));
    tex_uav2[pixel] = history;
    tex_uav[pixel]  = float4(history.rgb / max(history.a, 1e-6f), alpha);
}

// the pixels that are looked after together, all of them show the same surface
static uint   members;
static float2 offsets[4]; // from the one that looks
static float3 sums[4];
static float  weight_sum;

// Where four threads side by side all show the same surface, each does a quarter of the looks and they use all of them,
// every pixel at its own place. Finding out where to look is what costs, not looking.
groupshared float2 group_surface[64];                // slot and depth, no depth if the pixels of the thread differ
groupshared float3 group_looks[64 * LOOKS_SHARED];   // how far away to look, and whether that has to be cleared of bodies
groupshared float4 group_fill[64 * FILL_SLIDES];     // how far away to look for what is hidden behind the body, and how much it counts
groupshared float3 group_counts[64];                 // looks that found something, one over all of them, and those that met what is hidden
static bool   teamed;
static uint   self;
static uint   look_count;
static float2 self_uv;

// which of the four it is, another one each frame
uint self_turn()
{
    return ((self & 1) + ((self >> 3) & 1) * 2 + buffer_frame.frame) & 3;
}

// kept for later if others are going to use it, they have to clear it for themselves
float2 clean(float2 place, float2 resolution)
{
    return teamed ? place : clear_of_bodies(place, resolution);
}

void take(float2 place, float amount, bool near_bodies = false)
{
    if (teamed)
    {
        // the ring around a body is wider than the four of them, if this one is out of it none of the others has to look
        if (near_bodies)
            near_bodies = tex2.SampleLevel(samplers[sampler_point_clamp], gbuffer_uv(place) * get_render_uv_scale(), 0).r != 0.0f;
        if (look_count < LOOKS_SHARED)
            group_looks[self * LOOKS_SHARED + look_count++] = float3(place - self_uv, near_bodies ? 1.0f : 0.0f);
        return;
    }
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        if (members & (1u << i))
            sums[i] += color_at(place + offsets[i]) * amount;
    }
    weight_sum += amount;
}

void finish(uint2 corner, float scale)
{
    if (teamed)
    {
        group_counts[self] = float3(look_count, scale, weight_sum);
        return;
    }
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        if (members & (1u << i))
        {
            uint2 pixel = corner + uint2(i & 1, i >> 1);
            store(pixel, sums[i] * scale, weight_sum * scale, tex.Load(int3(pixel, 0)).a);
        }
    }
}

void finish_shared(uint2 corner, float2 resolution)
{
    float weight = 0.0f;
    float hidden = 0.0f;
    float3 seen[4] = { (float3)0.0f, (float3)0.0f, (float3)0.0f, (float3)0.0f };
    [loop]
    for (uint k = 0; k < 4; ++k)
    {
        uint other   = (self & ~9u) + (k & 1) + (k >> 1) * 8;
        float3 count = group_counts[other];
        hidden      += count.z * count.y;
        weight      += count.x * count.y;
        [loop]
        for (uint n = 0; n < (uint)count.x; ++n)
        {
            float3 look  = group_looks[other * LOOKS_SHARED + n];
            float2 place = self_uv + look.xy;
            if (look.z > 0.0f)
                place = clear_of_bodies(place, resolution);
            [unroll]
            for (uint i = 0; i < 4; ++i)
                seen[i] += color_at(place + offsets[i]) * count.y;
        }
    }
    if (hidden > 0.0f)
    {
        float3 blend[4] = { (float3)0.0f, (float3)0.0f, (float3)0.0f, (float3)0.0f };
        float blend_sum = 0.0f;
        [loop]
        for (uint k = 0; k < 4; ++k)
        {
            uint other = (self & ~9u) + (k & 1) + (k >> 1) * 8;
            if (group_counts[other].z <= 0.0f)
                continue;
            float3 streak[4] = { (float3)0.0f, (float3)0.0f, (float3)0.0f, (float3)0.0f };
            float streak_sum = 0.0f;
            float share      = 0.0f;
            [loop]
            for (uint n = 0; n < FILL_SLIDES; ++n)
            {
                float4 tap = group_fill[other * FILL_SLIDES + n];
                float raw;
                if (tap.z <= 0.0f || !is_valid_uv(self_uv + tap.xy) || surface_at(self_uv + tap.xy, raw) != WORLD)
                    continue;
                share       = tap.z;
                streak_sum += 1.0f;
                [unroll]
                for (uint i = 0; i < 4; ++i)
                    streak[i] += color_at(self_uv + tap.xy + offsets[i]);
            }
            if (streak_sum <= 0.0f)
            {
                share = group_fill[other * FILL_SLIDES].z;
                if (share <= 0.0f)
                    continue;
                float2 place = self_uv + float2(group_fill[other * FILL_SLIDES].w, group_fill[other * FILL_SLIDES + 1].w);
                streak_sum   = 1.0f;
                [unroll]
                for (uint i = 0; i < 4; ++i)
                    streak[i] = color_at(place + offsets[i]);
            }
            // by fourth roots, see below
            [unroll]
            for (uint i = 0; i < 4; ++i)
                blend[i] += sqrt(sqrt(max(streak[i] / streak_sum, 0.0f))) * share;
            blend_sum += share;
        }
        [unroll]
        for (uint i = 0; i < 4; ++i)
        {
            float3 root = blend[i] / max(blend_sum, 1e-30f);
            seen[i]    += (blend_sum > 0.0f ? root * root * root * root : color_at(self_uv + offsets[i])) * hidden;
        }
    }
    [unroll]
    for (uint i = 0; i < 4; ++i)
        sums[i] = seen[i];
    weight_sum = weight + hidden;
    if (weight_sum <= 0.0f)
    {
        [unroll]
        for (uint i = 0; i < 4; ++i)
            sums[i] = color_at(self_uv + offsets[i]) * 1e-3f;
        weight_sum = 1e-3f;
    }
    teamed = false;
    finish(corner, 0.25f);
}

// What is nearer than the group and slides over it during the exposure, a lamp post can pass over a pixel it does not cover now.
// Each thread looks at a few places and all of them share what is found, so together they hardly miss anything.
// The depth comes first and the last bits tell which place it was.
groupshared uint group_nearer[OCCLUDER_ZONES];
groupshared uint group_meets_body;
static float2 group_direction; // that way things slide, in pixels
static float  group_noise;
static int2   group_corner;

float occluder_distance(uint place, float2 resolution, out uint zone)
{
    uint order     = ((place >> 2) * 37) & 63; // threads side by side look far apart
    float fraction = (order + ((place >> 1) & 1) * 64 + group_noise) / 128.0f;
    fraction       = frac(fraction);
    zone           = (uint)(fraction * 4.0f) + (place & 1) * 4;
    return (2.0f + 0.16f * resolution.x * fraction * fraction) * ((place & 1) ? -1.0f : 1.0f);
}

float2 occluder_place(uint place, float2 resolution, out uint zone)
{
    uint thread   = place >> 2;
    float2 origin = group_corner + int2(thread & 7, thread >> 3) * 2 + 1.0f;
    return (origin + group_direction * occluder_distance(place, resolution, zone)) / resolution;
}

void occluder_search(moving_body world, uint group_index, float2 resolution, float raw, float shutter)
{
    [unroll]
    for (uint k = 0; k < OCCLUDER_TAPS; ++k)
    {
        uint place = group_index * 4 + k;
        uint zone;
        float2 tap = occluder_place(place, resolution, zone);
        if (!is_valid_uv(tap))
            continue;
        float tap_raw;
        if (surface_at(tap, tap_raw) != WORLD)
        {
            InterlockedOr(group_meets_body, 1);
            continue;
        }
        if (tap_raw <= raw)
            continue;
        float range;
        float2 origin = group_corner + 8.0f;
        float sweep   = length(world_shift_at(world, tap, view_point(tap, tap_raw), shutter * 0.5f, range) * resolution);
        if (sweep + 12.0f >= length(tap * resolution - origin))
            InterlockedMax(group_nearer[zone], (asuint(tap_raw) & ~255u) | place);
    }
}

// the moving bodies that can cross the group during the exposure, a bit for each
groupshared uint group_bodies[2];
static uint2 group_bodies_seen;

bool body_moves(moving_body body)
{
    return dot(body.linear_velocity, body.linear_velocity) + dot(body.angular_velocity, body.angular_velocity) > 1e-4f;
}

// the box it passes through during the exposure
float3 body_sweep(moving_body body, float shutter)
{
    float turned = length(body.angular_velocity) * (length(body.center - body.position) + body.radius);
    return body.extents + 0.05f + (abs(body.linear_velocity) + turned) * shutter * 0.5f;
}

void integrate(uint2 corner, float2 uv, float2 resolution, uint own, float raw, float noise, float shutter, moving_body world, bool world_moves, uint history_frames)
{
    float3 here = view_point(uv, max(raw, 1e-6f));
    float3 ray  = normalize(view_point(uv, 0.5f));
    float  range;
    weight_sum  = 0.0f;

    // the moving bodies whose path crosses this pixel, nearest first
    uint slots_near = 0; // eight bits each, an array of whole bodies would not fit the registers
    uint count      = 0;
    float longest = 0.0f;
    uint2 nearby      = group_bodies_seen;
    if (own != WORLD)
        nearby[own / 32] |= 1u << (own % 32);
    [loop]
    while (any(nearby) && count < CANDIDATE_MAX)
    {
        uint word  = nearby.x ? 0 : 1;
        uint i     = firstbitlow(nearby[word]);
        nearby[word] = nearby[word] & (nearby[word] - 1);
        i         += word * 32;

        moving_body body = body_load(i);
        float3 about     = here;
        if (i != own)
        {
            float2 span = box_span(0.0f, ray, body.center, body_sweep(body, shutter));
            if (span.y <= max(span.x, 0.0f))
                continue;
            // its near side moves the furthest on screen
            about = ray * max(span.x, 0.5f);
        }
        slots_near |= i << (count * 8);
        count++;
        longest = max(longest, length(body_shift(body, about, shutter * 0.5f, range) * resolution));
        longest = max(longest, length(body_shift(body, about, shutter * -0.5f, range) * resolution));
    }

    // the world slides past a travelling camera, all of it along lines through one point of the screen
    world_path here_path = path_of(world, here);
    world_path near_path = here_path;
    float2 near_uv       = uv;
    bool   near_found    = false;
    float2 clear         = 0.0f; // away from the outline of something nearer, the pixels along it are a mix of both
    bool   meets_body    = own != WORLD;
    if (world_moves)
    {
        longest = max(longest, length(path_shift(here_path, uv, shutter * 0.5f) * resolution));
        longest = max(longest, length(path_shift(here_path, uv, shutter * -0.5f) * resolution));

        // something nearer moves further
        if (any(group_direction != 0.0f))
        {
            float2 direction  = group_direction / resolution;
            float nearest     = raw > 0.0f ? length(here) * 0.92f : RANGE_SKY;
            float nearest_raw = raw;
            float raw_ahead, raw_behind;
            surface_at(uv + direction * 2.5f, raw_ahead);
            surface_at(uv - direction * 2.5f, raw_behind);
            clear      = direction * (3.0f * ((raw_behind > raw * 1.25f ? 1.0f : 0.0f) - (raw_ahead > raw * 1.25f ? 1.0f : 0.0f)));
            meets_body = meets_body || group_meets_body != 0;
            [loop]
            for (uint k = 0; k < OCCLUDER_ZONES; ++k)
            {
                uint found    = group_nearer[k];
                float tap_raw = asfloat(found & ~255u);
                if (tap_raw <= nearest_raw)
                    continue;
                uint zone;
                float2 tap       = occluder_place(found & 255u, resolution, zone);
                float3 tap_point = view_point(tap, tap_raw);
                float tap_range  = length(tap_point);
                if (tap_range >= nearest)
                    continue;
                float sweep = length(world_shift_at(world, tap, tap_point, shutter * 0.5f, range) * resolution);
                if (sweep < abs(dot((tap - uv) * resolution, group_direction)))
                    continue;
                nearest     = tap_range;
                nearest_raw = tap_raw;
                near_path   = path_of(world, tap_point);
                near_uv     = tap;
                near_found  = true;
                longest     = max(longest, sweep);
            }
        }
    }

    // the camera's own car stays where it is, only something nearer can pass over it
    if (longest < 0.5f || (own != WORLD && count == 1 && !near_found && !body_moves(body_load(slots_near & 255))))
    {
        take(uv, 1.0f);
        finish(corner, 1.0f);
        return;
    }

    bool   plain    = world_moves && count == 0 && !meets_body;
    float2 still_uv = !world_moves && own == WORLD ? clean(uv, resolution) : uv;

    // looked up once, only when the body of the pixel moves off it
    float2 places[FILL_DIRECTIONS];
    float  shares[FILL_DIRECTIONS];
    float  reaches[FILL_DIRECTIONS]; // how far away the outline is that way
    float  fill     = 0.0f;
    world_path backdrop = here_path; // about where the view behind the body is
    float2 travel       = own != WORLD ? body_shift(body_load(own), here, shutter * 0.5f, range) * resolution : 0.0f;
    bool   searched     = length(travel) <= 0.5f;

    int sharing      = history_frames == 0 ? FRAMES_SHARING_0 : FRAMES_SHARING;
    int samples      = max((clamp((int)ceil(longest), SAMPLES_MIN, SAMPLES_MAX) + sharing - 1) / sharing, 2);
    if (teamed)
        samples = clamp((samples + 3) / 4, 1, (int)LOOKS_SHARED);
    float hidden_sum = 0.0f; // while the pixel shows what a body hides now
    float hidden_from = shutter;
    float hidden_to   = -shutter;
    [loop]
    for (int n = 0; n < samples; ++n)
    {
        float time = shutter_moment((n + (teamed ? self_turn() + noise : noise * 4.0f) * 0.25f) / samples, shutter);
        if (plain)
        {
            float2 place, near_place;
            float place_range, near_range;
            bool found = trace_plain(uv, resolution, world, time, uv - world_source(here_path, time), 0.0f, place, place_range);
            place     += clear;
            if (near_found && trace_plain(uv, resolution, world, time, path_shift(near_path, near_uv, time), raw * 1.05f, near_place, near_range) && (!found || near_range < place_range))
            {
                place = near_place;
                found = true;
            }
            if (!found)
                place = world_beside(here_path, uv, time);
            take(place, 1.0f);
            continue;
        }

        float best_range = 1e30f;
        float2 best_uv   = uv;
        bool  covered    = false;
        bool  near_bodies = false; // what it shows is the world and could be the mix along an outline
        bool  revealed   = false; // a glimpse of what a body hides, from right beside it
        float2 reveal_uv = uv;

        [loop]
        for (uint b = 0; b < count; ++b)
        {
            uint slot       = (slots_near >> (b * 8)) & 255;
            surface_hit hit = march(uv, resolution, ray, slot, body_load(slot), time, slot == own ? length(here) : 0.0f, frac(noise * 7.31f + (n + b) * 0.75487767f));
            if (hit.found && hit.range < best_range)
            {
                best_range = hit.range;
                best_uv    = hit.uv;
                covered    = true;
            }
            else if (!hit.found)
            {
                revealed = true;
            }
        }

        if (!covered && !searched)
        {
            searched = true;
            fill     = fill_search(uv, resolution, travel, noise, teamed ? (int)(self_turn()) : -1, places, reaches, shares);
            if (fill > 0.0f)
            {
                uint best = 0;
                [loop]
                for (uint d = 1; d < FILL_DIRECTIONS; ++d)
                    best = shares[d] > shares[best] ? d : best;
                float backdrop_raw;
                surface_at(places[best], backdrop_raw);
                backdrop = path_of(world, view_point(uv, max(backdrop_raw, 1e-6f)));
            }
            // the others may have found something
            if (teamed)
                fill = max(fill, 1e-12f);
        }

        surface_hit hit;
        if (covered && own != WORLD)
        {
            // the world is behind it, what could be in front was looked for above
            hit.found = false;
            hit.uv    = uv;
            hit.slot  = own;
            hit.range = RANGE_SKY;
        }
        else if (world_moves)
        {
            hit = trace(uv, resolution, world, time, uv - world_source(backdrop, time), 0.0f);
        }
        else
        {
            hit.found = own == WORLD;
            hit.uv    = uv;
            hit.slot  = own;
            hit.range = raw > 0.0f ? length(here) : RANGE_SKY;
        }
        if (!hit.found && hit.slot == WORLD)
        {
            revealed  = true;
            reveal_uv = hit.uv;
        }
        if (hit.found && hit.range < best_range)
        {
            best_range = hit.range;
            best_uv    = !world_moves ? still_uv : meets_body ? clean(hit.uv + clear, resolution) : hit.uv + clear;
            near_bodies = !world_moves || meets_body;
            covered    = true;
        }
        if (near_found)
        {
            hit = trace(uv, resolution, world, time, path_shift(near_path, near_uv, time), raw * 1.05f);
            if (hit.found && hit.range < best_range)
            {
                best_uv = hit.uv;
                covered = true;
                near_bodies = false;
            }
        }

        if (!covered && revealed && fill > 0.0f)
        {
            hidden_sum += 1.0f;
            hidden_from = min(hidden_from, time);
            hidden_to   = max(hidden_to, time);
            continue;
        }
        if (!covered && world_moves && own == WORLD)
        {
            // what slides over the pixel then is behind a body now, so take what is as far the other way.
            // leaving it out would count the body twice along its edge and draw its outline
            best_uv = clean(world_beside(here_path, uv, time), resolution);
            near_bodies = true;
            covered = true;
        }

        if (covered || revealed)
            take(covered ? best_uv : reveal_uv, 1.0f, covered && near_bodies);
    }

    // the view behind a body, sliding past like the rest of the world if the camera travels
    if (teamed)
    {
        [unroll]
        for (uint k = 0; k < FILL_SLIDES; ++k)
            group_fill[self * FILL_SLIDES + k] = 0.0f;
    }
    if (hidden_sum > 0.0f)
    {
        // blended by fourth roots, a sliver of sky is so much brighter than a wall that a plain average would light up the outline
        float3 hidden[4] = { (float3)0.0f, (float3)0.0f, (float3)0.0f, (float3)0.0f };
        [loop]
        for (uint d = 0; d < FILL_DIRECTIONS; ++d)
        {
            if (shares[d] <= 0.0f)
                continue;
            float place_raw;
            surface_at(places[d], place_raw);
            world_path place_path = path_of(world, view_point(places[d], max(place_raw, 1e-6f)));
            float2 way         = (places[d] - uv) * resolution;
            float reach        = length(way);
            way               /= max(reach, 1e-3f);
            bool along         = d % (FILL_DIRECTIONS / 2) == 0;
            int taps           = along ? FILL_SLIDES : 1;
            float3 streak[4]   = { (float3)0.0f, (float3)0.0f, (float3)0.0f, (float3)0.0f };
            float streak_sum   = 0.0f;
            [loop]
            for (int t = 0; t < taps; ++t)
            {
                // spread outward, single details would show up again as a mirror image
                float spread  = (t + frac(noise + d * 0.618034f)) / taps;
                float2 offset = way * spread * reaches[d] * saturate(reaches[d] / FILL_SOFT) * (along ? 1.0f : 0.5f);
                if (world_moves)
                {
                    // sliding past like the rest of the world, but only sideways, what is needed must not run on past the outline
                    float moment  = frac(spread * 5.0f + noise);
                    float2 source = world_source(place_path, lerp(hidden_from, hidden_to, moment));
                    float2 slide  = is_valid_uv(source) ? (source - places[d]) * resolution : 0.0f;
                    slide        -= way * dot(slide, way);
                    offset       += slide * min(1.0f, (reach + 4.0f) / max(length(slide), 1e-3f));
                }
                float2 place = places[d] + offset / resolution;
                if (teamed)
                {
                    // the last number is where the outline is, a half in each of the first two
                    group_fill[self * FILL_SLIDES + t].xyz = float3(place - self_uv, shares[d]);
                    group_fill[self * FILL_SLIDES].w       = places[d].x - self_uv.x;
                    group_fill[self * FILL_SLIDES + 1].w   = places[d].y - self_uv.y;
                    continue;
                }
                float tap_raw;
                if (!is_valid_uv(place) || surface_at(place, tap_raw) != WORLD)
                    continue;
                [unroll]
                for (uint i = 0; i < 4; ++i)
                {
                    if (members & (1u << i))
                        streak[i] += color_at(place + offsets[i]);
                }
                streak_sum += 1.0f;
            }
            [unroll]
            for (uint m = 0; m < 4; ++m)
            {
                if (!teamed && (members & (1u << m)))
                    hidden[m] += sqrt(sqrt(max(streak_sum > 0.0f ? streak[m] / streak_sum : color_at(places[d] + offsets[m]), 0.0f))) * (shares[d] / fill);
            }
        }
        [unroll]
        for (uint m = 0; m < 4; ++m)
            sums[m] += hidden[m] * hidden[m] * hidden[m] * hidden[m] * hidden_sum;
        weight_sum += hidden_sum;
    }

    if (weight_sum <= 0.0f && !teamed)
        take(uv, 1e-3f);
    finish(corner, rcp((float)samples));
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint group_index : SV_GroupIndex)
{
    float2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    float shutter = pass_float(pass_photo_motion::shutter) / (1.0f - 0.5f * SHUTTER_EASE);

    // once it is smooth it only has to follow the light
    uint history_frames = pass_uint(pass_photo_motion::history);
    bool rests          = history_frames >= HISTORY_SETTLED && ((group_id.x & 1) + (group_id.y & 1) * 2) != (buffer_frame.frame & 3);

    // the blocks that are looked after together sit a little further each frame, or their corners would show along an outline
    uint shuffled     = (buffer_frame.frame * 2654435769u) >> 28;
    uint2 block_shift = uint2(shuffled & 3, shuffled >> 2);

    // every thread looks at one body for the whole group
    if (group_index < 2)
        group_bodies[group_index] = 0;
    if (group_index < OCCLUDER_ZONES)
        group_nearer[group_index] = 0;
    if (group_index == 0)
        group_meets_body = 0;
    GroupMemoryBarrierWithGroupSync();
    if (!rests && group_index > 0 && group_index <= pass_uint(pass_photo_motion::body_count))
    {
        moving_body body = body_load(group_index);
        if (body_moves(body))
        {
            float2 middle = (group_id.xy * 16 + 8.0f - block_shift) / resolution;
            float3 ray    = normalize(view_point(middle, 0.5f));
            float spread  = length(normalize(view_point(middle + 9.0f / resolution, 0.5f)) - ray);
            spread        = max(spread, length(normalize(view_point(middle + float2(9.0f, -9.0f) / resolution, 0.5f)) - ray));
            float3 sweep  = body_sweep(body, shutter);
            float2 span   = box_span(0.0f, ray, body.center, sweep + spread * 1.1f * (length(body.center) + length(sweep)));
            if (span.y > max(span.x, 0.0f))
                InterlockedOr(group_bodies[group_index / 32], 1u << (group_index % 32));
        }
    }
    uint2 corner = thread_id.xy * 2 - block_shift; // what is left of the frame wraps around and is skipped
    uint left    = 0;
    uint slots[4];
    float raws[4];
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        uint2 pixel = corner + uint2(i & 1, i >> 1);
        slots[i]    = WORLD;
        raws[i]     = 0.0f;
        sums[i]     = 0.0f;
        if (any(pixel >= uint2(resolution)))
            continue;
        if (rests)
        {
            float4 history = tex_uav2[pixel];
            tex_uav[pixel] = float4(history.rgb / max(history.a, 1e-6f), tex.Load(int3(pixel, 0)).a);
            continue;
        }
        slots[i] = surface_at((pixel + 0.5f) / resolution, raws[i]);
        left    |= 1u << i;
    }
    moving_body world = body_load(WORLD);
    bool world_moves  = body_moves(world);
    float noise       = frac(noise_blue(float2(thread_id.xy), false) + (buffer_frame.frame & 1023u) * 0.61803398875f);


    group_corner    = int2(group_id.xy * 16) - int2(block_shift);
    group_noise     = frac(noise_blue(float2(group_id.xy), false) + (buffer_frame.frame & 1023u) * 0.61803398875f);
    group_direction = 0.0f;
    if (world_moves && !rests)
    {
        float range;
        float2 middle   = (group_corner + 8.0f) / resolution;
        group_direction = world_shift_at(world, middle, normalize(view_point(middle, 0.5f)) * 20.0f, shutter * 0.5f, range) * resolution;
        float amount    = length(group_direction);
        group_direction = amount > 1e-3f ? group_direction / amount : 0.0f;
        if (amount > 1e-3f && left != 0)
        {
            float farthest = min(min(left & 1 ? raws[0] : 1.0f, left & 2 ? raws[1] : 1.0f), min(left & 4 ? raws[2] : 1.0f, left & 8 ? raws[3] : 1.0f));
            occluder_search(world, group_index, resolution, farthest, shutter);
        }
    }
    // another one of the four looks each frame
    uint looks = buffer_frame.frame & 3;
    self       = group_index;
    look_count = 0;
    {
        uint alike = 0;
        [unroll]
        for (uint i = 0; i < 4; ++i)
            alike += (left & (1u << i)) && slots[i] == slots[looks] && abs(raws[i] - raws[looks]) <= raws[looks] * 0.1f ? 1 : 0;
        group_surface[self] = float2(slots[looks], alike == 4 ? raws[looks] : -1.0f);
    }
    GroupMemoryBarrierWithGroupSync();
    group_bodies_seen = uint2(group_bodies[0], group_bodies[1]);

    // all four have to agree on this
    float raw_low  = 1.0f;
    float raw_high = 0.0f;
    bool one_slot  = true;
    [unroll]
    for (uint k = 0; k < 4; ++k)
    {
        float2 other = group_surface[(self & ~9u) + (k & 1) + (k >> 1) * 8];
        raw_low      = min(raw_low, other.y);
        raw_high     = max(raw_high, other.y);
        one_slot     = one_slot && (uint)other.x == slots[looks];
    }
    bool together = one_slot && raw_low >= 0.0f && raw_high - raw_low <= raw_low * 0.1f;
    teamed        = together;

    [loop]
    while (left != 0)
    {
        if (!(left & (1u << looks)))
            looks = firstbitlow(left);
        uint2 pixel = corner + uint2(looks & 1, looks >> 1);
        members     = 0;
        [unroll]
        for (uint i = 0; i < 4; ++i)
        {
            offsets[i] = (float2(i & 1, i >> 1) - float2(looks & 1, looks >> 1)) / resolution;
            if ((left & (1u << i)) && slots[i] == slots[looks] && abs(raws[i] - raws[looks]) <= raws[looks] * 0.1f)
                members |= 1u << i;
        }
        self_uv = (pixel + 0.5f) / resolution;
        integrate(corner, self_uv, resolution, slots[looks], raws[looks], noise, shutter, world, world_moves, history_frames);
        left &= ~members;
    }
    GroupMemoryBarrierWithGroupSync();
    if (together)
        finish_shared(corner, resolution);
}
#endif
