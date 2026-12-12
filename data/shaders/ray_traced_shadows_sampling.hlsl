/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// Both checkerboard passes use the same antipodal pair. Its centroid stays on the
// sun axis, so straight penumbra edges do not wander as the trace phase changes.
float3 rt_sun_disk_offset(uint2 pixel, float3 light_dir)
{
    const float sun_radius = 0.00465f;
    float2 noise     = noise_blue2(float2(pixel), false);
    float angle      = noise.y * PI; // the second ray covers the opposite half
    float3 up        = abs(light_dir.y) < 0.999f ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 tangent   = normalize(cross(up, light_dir));
    float3 bitangent = cross(light_dir, tangent);
    return (tangent * cos(angle) + bitangent * sin(angle)) * (sqrt(noise.x) * sun_radius);
}
