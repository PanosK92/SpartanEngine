/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= includes =========
#include "common.hlsl"
//====================

/*------------------------------------------------------------------------------
    A lens, not a blur. The size of every out of focus point follows from the
    focal length, the f-stop and the focus distance on a full frame sensor, and
    its shape is the opening of the aperture:

    - wide open the opening is round, stopped down the blades show as a polygon
    - toward the corners the barrel cuts into it, the cat's eye of fast lenses
    - in front of the focus the image of the opening is turned upside down
    - an anamorphic lens squeezes it into a tall oval

    1. prefilter  half resolution color and circle of confusion
    2. mip        smaller versions that never mix sharp with blurred
    3. tile       the largest blur around every 16x16 block
    4. gather     the background and the foreground, each on its own layer
    5. composite  both over the sharp frame at full resolution
------------------------------------------------------------------------------*/

static const float SENSOR_WIDTH_M = 0.036f;
static const float GOLDEN_ANGLE   = 2.39996323f;
static const float COC_MAX        = 0.06f;  // radius, of the height of the frame
static const float SHARP_WEIGHT   = 1.0f / 64.0f;
static const uint  TILE_SIZE      = 16;     // half resolution pixels
static const float TAPS_PHOTO     = 1280.0f; // a photo has the time for every tap it needs
static const float TAPS_GAME      = 96.0f;

// auto focus parameters
static const int   FOCUS_SAMPLES      = 32;    // depth samples for focus calculation
static const float FOCUS_REGION       = 0.06f; // screen fraction for focus area
static const float CENTER_WEIGHT_BIAS = 3.0f;  // prefer centre of screen for focus
static const float SUBJECT_TOLERANCE  = 1.08f; // lock onto the front feature of the subject so eyes/nose stay sharp at wide apertures
static const float FOCUS_ADAPT_SPEED  = 3.5f;  // cinematic focus pull, higher is snappier

float focal_length()
{
    return SENSOR_WIDTH_M * 0.5f / max(tan(max(buffer_frame.camera_fov, 0.01f) * 0.5f), 1e-4f);
}

float f_stop()
{
    return max(pass_float(pass_depth_of_field::aperture), 0.5f);
}

// radius of the circle of confusion in full resolution pixels, negative in front of the focus
struct lens_t
{
    float focus_distance;
    float scale;
    float limit;
};

lens_t lens_load(float2 resolution)
{
    float f = focal_length();
    lens_t lens;
    lens.focus_distance = tex6.Load(int3(0, 0, 0)).r;
    lens.scale          = 0.5f * (f / f_stop()) * f / max(lens.focus_distance - f, 1e-3f) * (resolution.x / SENSOR_WIDTH_M);
    lens.scale         *= pass_float(pass_depth_of_field::strength);
    lens.limit          = COC_MAX * resolution.y;
    return lens;
}

float lens_coc(lens_t lens, float depth)
{
    // in reverse z the reciprocal of the view depth is affine in hardware depth
    float inv_depth = lerp(rcp(buffer_frame.camera_far), rcp(buffer_frame.camera_near), depth);
    return clamp((1.0f - lens.focus_distance * min(inv_depth, 100.0f)) * lens.scale, -lens.limit, lens.limit);
}

/*------------------------------------------------------------------------------
    nearest depth of the four texels around a point
    the color of a silhouette is antialiased into pixels whose depth already is the
    background, reading the nearest depth keeps those pixels with the subject
------------------------------------------------------------------------------*/
float get_nearest_depth(float2 uv)
{
    float4 depths = tex_depth.GatherRed(samplers[sampler_point_clamp], uv * get_render_uv_scale());
    return max(max(depths.x, depths.y), max(depths.z, depths.w)); // reverse z, the largest is the nearest
}

float get_silhouette_depth(float2 uv)
{
    float2 texel = 0.5f / max(get_render_resolution_active(), float2(1.0f, 1.0f));
    return max(
        max(get_nearest_depth(uv - texel), get_nearest_depth(uv + texel)),
        max(get_nearest_depth(uv + float2(texel.x, -texel.y)), get_nearest_depth(uv + float2(-texel.x, texel.y))));
}

#if defined(DOF_FOCUS)
/*------------------------------------------------------------------------------
    auto focus, locks onto the nearest subject near the screen centre

    a weighted average of the sampled depths is a poor estimator, a thin subject
    like a bottle or a pole only covers a few of the samples so the far background
    dominates the average and the subject itself ends up out of focus, which is
    also why zooming in used to fix it

    instead the sky is discarded, the nearest remaining hit is taken as the
    subject, and everything within SUBJECT_TOLERANCE of it is averaged, a lone
    sample is not trusted on its own so it falls back to the next nearest
    cluster, this is what a camera does when it focuses on what is in front of it
------------------------------------------------------------------------------*/
float focus_sample_weight(int i)
{
    float t = (float)i / (float)(FOCUS_SAMPLES - 1);
    return exp(-t * CENTER_WEIGHT_BIAS);
}

float compute_focus_distance()
{
    const float2 center = float2(0.5f, 0.5f);

    // anything at or past the far plane is sky or an empty background, it must never
    // pull focus, otherwise a subject against the sky is always defocused
    const float sky_depth = max(buffer_frame.camera_far * 0.99f, 1.0f);

    float depths[FOCUS_SAMPLES];
    float nearest  = sky_depth;
    float any_sum  = 0.0f;
    float any_wsum = 0.0f;

    [unroll]
    for (int i = 0; i < FOCUS_SAMPLES; i++)
    {
        float t      = (float)i / (float)(FOCUS_SAMPLES - 1);
        float angle  = i * GOLDEN_ANGLE;
        float radius = sqrt(t) * FOCUS_REGION;

        float sin_a, cos_a;
        sincos(angle, sin_a, cos_a);
        float2 uv = center + float2(cos_a, sin_a) * radius;

        float depth = get_linear_depth(uv * get_render_uv_scale());
        depths[i]   = depth;

        if (depth < sky_depth)
        {
            float w   = focus_sample_weight(i);
            nearest   = min(nearest, depth);
            any_sum  += depth * w;
            any_wsum += w;
        }
    }

    // the whole focus region is sky, focus far so nothing gets blurred
    if (any_wsum <= FLT_MIN)
        return sky_depth;

    // the nearest hit and everything close behind it are one subject, a single isolated
    // sample is treated as noise instead so a stray thin edge cannot grab focus
    float near_limit = nearest * SUBJECT_TOLERANCE;
    float near_sum   = 0.0f;
    float near_wsum  = 0.0f;
    int   near_count = 0;
    float next_near  = sky_depth;

    [unroll]
    for (int j = 0; j < FOCUS_SAMPLES; j++)
    {
        if (depths[j] >= sky_depth)
            continue;

        if (depths[j] <= near_limit)
        {
            float w     = focus_sample_weight(j);
            near_sum   += depths[j] * w;
            near_wsum  += w;
            near_count += 1;
        }
        else
        {
            next_near = min(next_near, depths[j]);
        }
    }

    if (near_count >= 2)
        return near_sum / near_wsum;

    // the nearest hit stood alone, fall back to the cluster behind it
    float second_limit = next_near * SUBJECT_TOLERANCE;
    float second_sum   = 0.0f;
    float second_wsum  = 0.0f;

    [unroll]
    for (int k = 0; k < FOCUS_SAMPLES; k++)
    {
        if (depths[k] >= sky_depth || depths[k] <= near_limit || depths[k] > second_limit)
            continue;

        float w      = focus_sample_weight(k);
        second_sum  += depths[k] * w;
        second_wsum += w;
    }

    if (second_wsum > FLT_MIN)
        return second_sum / second_wsum;

    // a single non sky sample in the whole region, trust it
    return any_sum / any_wsum;
}

/*------------------------------------------------------------------------------
    smooth the raw focus target toward a cinematic focus pull
------------------------------------------------------------------------------*/
float smooth_focus_distance(float target_distance)
{
    float prev = tex2.Load(int3(0, 0, 0)).r;
    if (isnan(prev) || prev <= 0.0f)
        return target_distance;

    // pull nearer a touch faster, matches how real lenses and eyes settle
    float speed = target_distance < prev ? FOCUS_ADAPT_SPEED * 1.6f : FOCUS_ADAPT_SPEED;
    float alpha = 1.0f - exp(-speed * buffer_frame.delta_time_real);
    return lerp(prev, target_distance, alpha);
}

// Every pixel uses the same depth samples and previous focus. Resolve them once per view.
[numthreads(1, 1, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    float focus = pass_float(pass_depth_of_field::focus_distance);
    float s     = max(focus > 0.0f ? focus : smooth_focus_distance(compute_focus_distance()), focal_length() + 0.01f);
    tex_uav2[uint2(0, 0)] = float4(s, s, s, 1.0f);
}

#elif defined(DOF_PREFILTER)

// Color is weighed by how blurred it is and stored premultiplied, so filtering it later
// never lets a sharp subject leak into the blur around it.
[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    float2 size, resolution;
    tex_uav.GetDimensions(size.x, size.y);
    tex.GetDimensions(resolution.x, resolution.y);
    if (any(thread_id.xy >= uint2(size)))
        return;

    lens_t lens    = lens_load(resolution);
    float4 sum     = 0.0f;
    float  largest = 0.0f;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        uint2 pixel  = min(thread_id.xy * 2u + uint2(i & 1u, i >> 1u), uint2(resolution) - 1u);
        float coc    = lens_coc(lens, get_silhouette_depth((pixel + 0.5f) / resolution));
        float weight = max(saturate(abs(coc) - 0.5f), SHARP_WEIGHT);
        float3 color = tex.Load(int3(pixel, 0)).rgb;
        color        = any(isnan(color)) || any(isinf(color)) ? 0.0f : min(color, 60000.0f);
        sum         += float4(color, 1.0f) * weight;
        largest      = abs(coc) > abs(largest) ? coc : largest;
    }
    tex_uav[thread_id.xy]  = sum * 0.25f;
    tex_uav2[thread_id.xy] = largest * 0.5f; // in the pixels of this texture
}

#elif defined(DOF_MIP)

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 size, source;
    tex_uav.GetDimensions(size.x, size.y);
    tex.GetDimensions(source.x, source.y);
    if (any(thread_id.xy >= size))
        return;

    float4 colors[4];
    float  cocs[4];
    float  largest = 0.0f;
    uint i;
    [unroll]
    for (i = 0; i < 4; ++i)
    {
        int3 pixel = int3(min(thread_id.xy * 2u + uint2(i & 1u, i >> 1u), source - 1u), 0);
        colors[i]  = tex.Load(pixel);
        cocs[i]    = tex2.Load(pixel).r;
        largest    = abs(cocs[i]) > abs(largest) ? cocs[i] : largest;
    }

    // only what is about as blurred as the most blurred one belongs together
    float4 sum   = 0.0f;
    float weight = 0.0f;
    [unroll]
    for (i = 0; i < 4; ++i)
    {
        float w = saturate(1.0f - abs(cocs[i] - largest) / (0.5f * abs(largest) + 0.5f));
        sum    += colors[i] * w;
        weight += w;
    }
    tex_uav[thread_id.xy]  = sum / max(weight, 1e-4f);
    tex_uav2[thread_id.xy] = largest;
}

#elif defined(DOF_TILE)

// the largest foreground (x) and background (y) radius of a tile
[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 size, source;
    tex_uav.GetDimensions(size.x, size.y);
    if (any(thread_id.xy >= size))
        return;

    float2 largest = 0.0f;
    if (pass_uint(pass_depth_of_field::dilate) == 0u)
    {
        tex.GetDimensions(source.x, source.y);
        [loop]
        for (uint i = 0; i < TILE_SIZE * TILE_SIZE; ++i)
        {
            uint2 pixel = min(thread_id.xy * TILE_SIZE + uint2(i % TILE_SIZE, i / TILE_SIZE), source - 1u);
            float coc   = tex.Load(int3(pixel, 0)).r;
            largest     = max(largest, float2(-coc, coc));
        }
    }
    else
    {
        // a foreground tile matters as far as its blur reaches
        int reach = int(pass_uint(pass_depth_of_field::dilate));
        [loop]
        for (int y = -reach; y <= reach; ++y)
        {
            [loop]
            for (int x = -reach; x <= reach; ++x)
            {
                int2 tile = int2(thread_id.xy) + int2(x, y);
                if (any(tile < 0) || any(tile >= int2(size)))
                    continue;
                float2 other = tex.Load(int3(tile, 0)).rg;
                float2 gap   = max(abs(float2(x, y)) - 1.0f, 0.0f) * float(TILE_SIZE);
                if (dot(gap, gap) <= other.x * other.x)
                    largest.x = max(largest.x, other.x);
                if (all(abs(int2(x, y)) <= 1))
                    largest.y = max(largest.y, other.y);
            }
        }
    }
    tex_uav[thread_id.xy] = float4(largest, 0.0f, 0.0f);
}

#elif defined(DOF_GATHER)

struct aperture_t
{
    float  blades;
    float  polygon;  // 0 round, 1 straight blades
    float  apothem;
    float  squeeze;
    float  turn;
    float2 barrel;   // where the rim of the barrel sits over the opening, in radii
    float  area;     // of the opening with a radius of 1
    float  rim;
};

aperture_t aperture_load(float2 uv, float2 size)
{
    aperture_t aperture;
    float n = f_stop();
    aperture.blades  = pass_float(pass_depth_of_field::blades);
    aperture.squeeze = max(pass_float(pass_depth_of_field::squeeze), 1.0f);
    // the blades are curved and out of the way wide open, they straighten as they close
    aperture.polygon = aperture.blades >= 3.0f ? lerp(0.35f, 1.0f, saturate((n - 1.4f) / 2.6f)) : 0.0f;
    aperture.apothem = cos(PI / max(aperture.blades, 3.0f));
    aperture.turn    = 0.26f;

    // the barrel only gets in the way of a wide opening, a small one sits well inside of it
    float2 from_center = (uv * 2.0f - 1.0f) * float2(size.x / size.y, 1.0f);
    from_center       /= length(float2(size.x / size.y, 1.0f));
    aperture.barrel    = from_center * 0.85f * saturate((5.0f - n) / 3.6f);

    float d       = length(aperture.barrel);
    float seen    = (2.0f * acos(saturate(d * 0.5f)) - 0.5f * d * sqrt(max(4.0f - d * d, 0.0f))) / PI;
    float blades  = max(aperture.blades, 3.0f);
    float polygon = 0.5f * blades * sin(PI2 / blades);
    aperture.area = lerp(PI, polygon, aperture.polygon) * seen / aperture.squeeze;
    // a touch of spherical aberration, highlights carry a faint bright edge
    aperture.rim  = 0.35f * saturate((4.0f - n) / 2.6f);
    return aperture;
}

// How much of a pixel lies in the image of the opening, offset is from the centre of that image.
// The rim is as soft as the gap between the taps, any sharper and they would draw it ragged.
float aperture_coverage(aperture_t aperture, float2 offset, float radius, float gap)
{
    offset.x  *= aperture.squeeze;
    float size = length(offset);
    float edge = size;
    if (aperture.polygon > 0.0f)
    {
        float sector = PI2 / aperture.blades;
        float angle  = atan2(offset.y, offset.x) + aperture.turn;
        angle       -= sector * floor(angle / sector + 0.5f);
        edge         = lerp(size, size * cos(angle) / aperture.apothem, aperture.polygon);
    }
    float soft   = clamp(gap, 1.0f, max(radius * 0.5f, 1.0f));
    float inside = saturate((radius - edge) / soft + 0.5f / soft);
    inside      *= saturate((radius - length(offset + aperture.barrel * radius)) / soft + 0.5f / soft);
    return inside * (1.0f + aperture.rim * smoothstep(0.7f, 1.0f, edge / radius) * saturate(radius * 0.2f - 0.5f));
}

struct tap_t
{
    float2 offset;
    float3 color;
    float  coc;
};

struct disc_t
{
    float radius;
    float count;
    float mip;
    float cell; // area one tap stands for
};

disc_t disc_load(float radius, float mip_max)
{
    disc_t disc;
    float most   = pass_uint(pass_depth_of_field::photo) != 0u ? TAPS_PHOTO : TAPS_GAME;
    float area   = PI * radius * radius;
    disc.radius  = radius;
    disc.count   = clamp(ceil(area * 0.5f), 12.0f, most);
    disc.cell    = area / disc.count;
    // the taps read an area as large as the gap between them, a light never falls through
    disc.mip     = clamp(log2(max(sqrt(disc.cell), 1.0f)) + 0.35f, 0.0f, mip_max);
    return disc;
}

tap_t disc_tap(disc_t disc, float i, float2 uv, float2 size)
{
    tap_t tap;
    float2 direction;
    sincos(i * GOLDEN_ANGLE, direction.y, direction.x);
    tap.offset   = direction * sqrt((i + 0.5f) / disc.count) * disc.radius;
    float2 at    = uv + tap.offset / size;
    float4 color = tex.SampleLevel(samplers[sampler_trilinear_clamp], at, disc.mip);
    tap.color    = color.rgb / max(color.a, 1e-5f);
    tap.coc      = tex2.SampleLevel(samplers[sampler_point_clamp], at, round(disc.mip)).r;
    return tap;
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint width, height, mips;
    tex.GetDimensions(0, width, height, mips);
    if (any(thread_id.xy >= uint2(width, height)))
        return;

    float2 size         = float2(width, height);
    float2 uv           = (thread_id.xy + 0.5f) / size;
    float  own          = tex2.Load(int3(thread_id.xy, 0)).r;
    float2 largest      = tex3.Load(int3(thread_id.xy / TILE_SIZE, 0)).rg;
    aperture_t aperture = aperture_load(uv, size);
    float  mip_max      = float(mips - 1u);

    // the background, for a pixel of the foreground it is what shows through its soft edge
    const bool is_far  = own >= 0.5f;
    const bool is_near = own <= -0.5f;
    float far_radius   = abs(own);
    if (!is_far && !is_near)
    {
        // a sharp pixel only needs a background where the full resolution frame may blend with it
        float beside = 0.0f;
        [unroll]
        for (int k = 0; k < 9; ++k)
            beside = max(beside, tex2.Load(int3(clamp(int2(thread_id.xy) + int2(k % 3 - 1, k / 3 - 1), 0, int2(size) - 1), 0)).r);
        far_radius = beside >= 0.5f ? beside : 0.0f;
    }

    float4 background = 0.0f;
    if (far_radius >= 0.25f)
    {
        disc_t disc = disc_load(max(far_radius, 1.0f), mip_max);
        [loop]
        for (float i = 0.0f; i < disc.count; ++i)
        {
            tap_t tap = disc_tap(disc, i, uv, size);
            // light from further behind is cut off by the surface it passes, it blurs no wider than that
            float radius = is_near ? (tap.coc > -0.5f ? disc.radius : 0.0f) : min(tap.coc, disc.radius);
            if (radius < 0.25f)
                continue;
            float weight = aperture_coverage(aperture, -tap.offset, max(radius, 0.75f), sqrt(disc.cell)) / max(radius * radius, 0.5f);
            background  += float4(tap.color, 1.0f) * weight;
        }
        background = background.a > 1e-6f ? float4(background.rgb / background.a, 1.0f) : 0.0f;
    }

    // the foreground spreads over everything behind it, sharp or not
    float4 foreground = 0.0f;
    if (largest.x >= 0.25f)
    {
        disc_t disc = disc_load(max(largest.x, 1.0f), mip_max);
        float weights = 0.0f;
        [loop]
        for (float i = 0.0f; i < disc.count; ++i)
        {
            tap_t tap = disc_tap(disc, i, uv, size);
            float radius = -tap.coc;
            if (radius < 0.25f)
                continue;
            float weight  = aperture_coverage(aperture, tap.offset, max(radius, 0.75f), sqrt(disc.cell)) * disc.cell;
            weight       /= aperture.area * max(radius * radius, 0.5f);
            weight       *= saturate(radius * 2.0f - 0.5f);
            foreground.rgb += tap.color * weight;
            weights        += weight;
        }
        if (weights > 1e-5f)
        {
            float alpha = saturate(weights * 1.08f);
            foreground  = float4(foreground.rgb / weights * alpha, alpha);
        }
    }

    tex_uav[thread_id.xy]  = background;
    tex_uav2[thread_id.xy] = foreground;
}

#else

// four bilinear reads half a texel apart, a small tent that hides the pattern of the taps
float4 layer_read(Texture2D layer, float2 uv, float2 texel)
{
    return 0.25f * (
        layer.SampleLevel(samplers[sampler_bilinear_clamp], uv + texel * float2(-0.5f, -0.5f), 0.0f) +
        layer.SampleLevel(samplers[sampler_bilinear_clamp], uv + texel * float2( 0.5f, -0.5f), 0.0f) +
        layer.SampleLevel(samplers[sampler_bilinear_clamp], uv + texel * float2(-0.5f,  0.5f), 0.0f) +
        layer.SampleLevel(samplers[sampler_bilinear_clamp], uv + texel * float2( 0.5f,  0.5f), 0.0f));
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    float2 resolution, size;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    if (any(thread_id.xy >= uint2(resolution)))
        return;

    tex2.GetDimensions(size.x, size.y);
    float2 uv         = (thread_id.xy + 0.5f) / resolution;
    float4 color      = tex.Load(int3(thread_id.xy, 0));
    lens_t lens       = lens_load(resolution);
    float4 background = layer_read(tex2, uv, 1.0f / size);
    float4 foreground = layer_read(tex3, uv, 1.0f / size);

    // the first pixel of blur comes from the sharp frame, half the resolution could not hold it
    // an antialiased outline is part subject and part background, it gets a part of the blur
    float2 texel  = 0.5f / max(get_render_resolution_active(), float2(1.0f, 1.0f));
    float blurred = 0.0f;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        float2 side = float2((i & 1u) ? 1.0f : -1.0f, (i & 2u) ? 1.0f : -1.0f);
        float coc   = lens_coc(lens, get_nearest_depth(uv + side * texel));
        blurred    += 0.25f * (coc > 0.0f ? smoothstep(0.5f, 2.0f, coc) : smoothstep(1.5f, 3.0f, -coc));
    }
    if (background.a > 1e-3f)
        color.rgb = lerp(color.rgb, background.rgb / background.a, blurred);
    color.rgb = color.rgb * (1.0f - foreground.a) + foreground.rgb;

    tex_uav[thread_id.xy] = color;
}

#endif
