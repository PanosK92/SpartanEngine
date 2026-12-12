/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "sky/cloud_shadow.hlsl"

// The constant SH coefficient times Y00 is mean incident sky radiance.
// Use the cloud environment during rain instead of estimating fill from the clear sun.
float3 particle_sky_radiance(float3 clear_sky)
{
    float3 overcast = max(tex5.Load(int3(0, 0, 0)).rgb, 0.0f) * 0.28209479f;
    return lerp(clear_sky, overcast, smoothstep(0.0f, 0.2f, buffer_frame.weather.x));
}
