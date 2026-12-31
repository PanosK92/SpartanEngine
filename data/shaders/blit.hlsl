/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========
#include "common.hlsl"
//====================

// box filter a source footprint of taps x taps texels around uv, a single bilinear tap aliases hard
// once the source is several times larger than the destination
float4 sample_footprint(Texture2D source, float2 uv, float2 texel_footprint, int2 taps)
{
    float4 sum = 0.0f;
    [loop] for (int y = 0; y < taps.y; y++)
    {
        [loop] for (int x = 0; x < taps.x; x++)
        {
            const float2 offset = (float2(x, y) + 0.5f) / (float2)taps - 0.5f;
#if defined(API_WEBGPU)
            // webgpu can't filter depth, which this blit also copies, the taps still box filter
            sum += source.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv + offset * texel_footprint, 0);
#else
            sum += source.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv + offset * texel_footprint, 0);
#endif
        }
    }

    return sum / (float)(taps.x * taps.y);
}

#if defined(XR_MIRROR)

// desktop mirror of the hmd, left eye in tex and right eye in tex2, side by side and letterboxed
// the output texture is stretched over display_size, so the layout is done in display pixels
[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 size_out;
    tex_uav.GetDimensions(size_out.x, size_out.y);
    if (any(thread_id.xy >= size_out))
        return;

    uint2 size_eye;
    tex.GetDimensions(size_eye.x, size_eye.y);

    const float2 display    = max(pass_float2(pass_xr_mirror::display_size), float2(1.0f, 1.0f));
    const float2 to_display = display / (float2)size_out;
    const float2 position   = ((float2)thread_id.xy + 0.5f) * to_display;

    // fit each eye into half the display without changing its aspect
    const float half_width = display.x * 0.5f;
    const float eye_aspect = (float)size_eye.x / (float)size_eye.y;
    float2 eye_size        = float2(half_width, half_width / eye_aspect);
    if (eye_size.y > display.y)
    {
        eye_size = float2(display.y * eye_aspect, display.y);
    }

    const uint eye       = position.x >= half_width ? 1 : 0;
    const float2 origin  = float2(eye * half_width + (half_width - eye_size.x) * 0.5f, (display.y - eye_size.y) * 0.5f);
    const float2 uv      = (position - origin) / eye_size;
    if (any(uv < 0.0f) || any(uv > 1.0f))
    {
        tex_uav[thread_id.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }

    // one output texel covers this much of the eye, in uv and in eye texels
    const float2 uv_footprint = to_display / eye_size;
    const int2 taps           = clamp((int2)ceil(uv_footprint * (float2)size_eye), int2(1, 1), int2(4, 4));

    // the eyes are linear sdr, frame_output holds whatever the desktop swapchain expects (srgb, hdr10 or scrgb)
    const float4 color       = eye == 0 ? sample_footprint(tex, uv, uv_footprint, taps) : sample_footprint(tex2, uv, uv_footprint, taps);
    const float3 color_srgb  = linear_to_srgb(saturate(color.rgb));
    const float  white_nits  = buffer_frame.hdr_sdr_white_nits > 0.0f ? buffer_frame.hdr_sdr_white_nits : 203.0f;
    const float  hdr_mode    = pass_bool(pass_xr_mirror::encode_srgb) ? 0.0f : buffer_frame.hdr_enabled;
    tex_uav[thread_id.xy]    = float4(ui_to_display(color_srgb, hdr_mode, white_nits), 1.0f);
}

#elif defined(VIDEO_NV12)

// a frame for the video encoder, bt.709 limited range nv12 packed in one r8 texture, luma on top and interleaved chroma below
float3 load_frame(int2 pixel, int2 size_frame, int2 size_in)
{
    pixel = clamp(pixel, int2(0, 0), size_frame - 1);

    // a recording only drops the few edge pixels the encoder can't take, so every other pixel stays exact
    const int2 border = size_in - size_frame;
    if (all(border >= 0) && all(border < 16))
        return saturate(tex.Load(int3(pixel + border / 2, 0)).rgb);

    const float2 texel = 1.0f / (float2)size_frame;
    const int2 taps    = clamp((int2)ceil((float2)size_in * texel), int2(1, 1), int2(4, 4));
    return saturate(sample_footprint(tex, ((float2)pixel + 0.5f) * texel, texel, taps).rgb);
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    const int2 size_frame = (int2)pass_float2(pass_video_nv12::frame_size);
    const int2 position   = (int2)thread_id.xy;
    if (position.x >= size_frame.x || position.y >= size_frame.y * 3 / 2)
        return;

    int2 size_in;
    tex.GetDimensions(size_in.x, size_in.y);

    const float3 luma_weights = float3(0.2126f, 0.7152f, 0.0722f);
    if (position.y < size_frame.y)
    {
        const float luma  = dot(load_frame(position, size_frame, size_in), luma_weights);
        tex_uav[position] = (16.0f + 219.0f * luma) / 255.0f;
        return;
    }

    // h.264 places chroma on the left pixel of each pair, halfway between the two rows
    const int2 origin = int2(position.x & ~1, (position.y - size_frame.y) * 2);
    float3 color      = 0.0f;
    [unroll] for (int y = 0; y < 2; y++)
    {
        [unroll] for (int x = -1; x <= 1; x++)
        {
            color += load_frame(origin + int2(x, y), size_frame, size_in) * (x == 0 ? 0.25f : 0.125f);
        }
    }

    const float luma   = dot(color, luma_weights);
    const float chroma = (position.x & 1) ? (color.r - luma) / 1.5748f : (color.b - luma) / 1.8556f;
    tex_uav[position]  = (128.0f + 224.0f * chroma) / 255.0f;
}

#else

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 size_out;
    tex_uav.GetDimensions(size_out.x, size_out.y);
    if (any(thread_id.xy >= size_out))
        return;

    uint2 size_in;
    tex.GetDimensions(size_in.x, size_in.y);

    // a same size blit stays an exact texel copy, depth to float relies on it
    if (all(size_in == size_out))
    {
        tex_uav[thread_id.xy] = tex.Load(int3(thread_id.xy, 0));
        return;
    }

    // differing sizes are a rescale, loading by texel would crop to the top left
    const float2 uv    = (thread_id.xy + 0.5f) / (float2)size_out;
    const float2 ratio = (float2)size_in / (float2)size_out;
    const int2 taps    = clamp((int2)ceil(ratio), int2(1, 1), int2(4, 4));

    tex_uav[thread_id.xy] = sample_footprint(tex, uv, 1.0f / (float2)size_out, taps);
}

#endif
