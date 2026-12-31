/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// At half resolution the centre of the trace pixel falls on a corner of four G-buffer
// texels. Resolve that tie once, so depth, integer normals, motion and material all
// describe the same receiver, including when a grass blade covers just one texel.
float2 rt_shadow_receiver_uv(uint2 pixel, float2 resolution)
{
    uint2 size;
    tex_depth.GetDimensions(size.x, size.y);
    float2 texel = floor((float2(pixel) + 0.5f) * (float2(size) / resolution));
    return (texel + 0.5f) / float2(size);
}

// Keep a pixel's solar sample fixed when it switches between the trace and the
// fill. A single sample must cover the whole disc, a pair mirrors the first half.
float3 rt_sun_disk_offset(uint2 pixel, float3 light_dir, bool paired, bool temporal = false)
{
    const float sun_radius = 0.00465f;
    float2 noise     = noise_blue2(float2(pixel), temporal);
    float angle      = noise.y * (paired ? PI : 2.0f * PI);
    float3 up        = abs(light_dir.y) < 0.999f ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 tangent   = normalize(cross(up, light_dir));
    float3 bitangent = cross(light_dir, tangent);
    return (tangent * cos(angle) + bitangent * sin(angle)) * (sqrt(noise.x) * sun_radius);
}
