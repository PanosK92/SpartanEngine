/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common.hlsl"
#include "nrd/NRD.hlsli"

Texture2D<float4> pt_emission_srv : register(t76);

// tex             = raw accumulated radiance (pt_history)
// tex2            = guide view_z
// tex3            = NRD RELAX denoised demodulated diffuse radiance
// tex4            = NRD RELAX denoised demodulated specular radiance
// tex5            = guide diffuse albedo factor (.a = valid surface mask)
// tex6            = guide specular env-BRDF factor
// pt_emission_srv = accumulated primary emission / sky / dielectric remainder
[numthreads(8, 8, 1)]
void main_cs(uint3 tid : SV_DispatchThreadID)
{
    uint2 size;
    tex_uav.GetDimensions(size.x, size.y);
    if (any(tid.xy >= size))
    {
        return;
    }

    float3 raw            = tex[tid.xy].rgb;
    float depth           = tex2[tid.xy].r;
    float4 diff_factor    = tex5[tid.xy];
    float denoising_range = max(buffer_frame.camera_far * 0.99f, 1.0f);
    float3 color          = raw;

    if (depth < denoising_range && diff_factor.a > 0.5f)
    {
        float3 diff_irrad  = max(RELAX_BackEnd_UnpackRadiance(tex3[tid.xy]).rgb, 0.0f);
        float3 spec_irrad  = max(RELAX_BackEnd_UnpackRadiance(tex4[tid.xy]).rgb, 0.0f);
        float3 spec_factor = tex6[tid.xy].rgb;
        float3 emission    = max(pt_emission_srv[tid.xy].rgb, 0.0f);
        float3 denoised    = diff_irrad * diff_factor.rgb + spec_irrad * spec_factor + emission;

        // Smoothly converge to the raw unbiased path-traced mean at high sample counts so
        // subpixel anti-aliasing and caustic micro-detail are 100% preserved in the final reference.
        uint samples     = pass_uint(pass_path_tracing::denoiser_samples);
        float raw_weight = smoothstep(128.0f, 512.0f, float(samples));
        if (all(isfinite(denoised)))
        {
            color = lerp(denoised, raw, raw_weight);
        }
    }

    tex_uav[tid.xy] = float4(color, 1.0f);
}
