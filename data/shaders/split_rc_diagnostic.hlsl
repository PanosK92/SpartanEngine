/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "brdf.hlsl"

[numthreads(8, 8, 1)]
void main_cs(uint2 pixel : SV_DispatchThreadID)
{
    uint mode = pass_uint(pass_split_rc::mode);
    if (any(pixel >= uint2(get_render_resolution_active())))
    {
        return;
    }
    float3 result = mode == 4 ? tex.Load(int3(pixel, 0)).rgb : tex4.Load(int3(pixel, 0)).rgb;
    if (mode == 2 && get_depth(pixel) > 0)
    {
        Surface surface;
        surface.Build(pixel, buffer_frame.resolution_render, true, false);
        float3 v      = normalize(-surface.camera_to_pixel);
        float nv      = saturate(dot(surface.normal, v));
        float r       = surface.is_eye() ? sqrt(surface.clearcoat_roughness) : surface.roughness;
        float2 brdf   = tex2.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), float2(nv, r), 0).rg;
        float3 energy = (surface.F0 * brdf.x + brdf.y) * compute_multiscatter_energy_split_sum(surface.F0, brdf);
        if (!surface.is_eye() && surface.clearcoat > 0.0f && surface.is_opaque())
        {
            float coat = coat_environment(surface.F0, surface.metallic, surface.ior, r, nv, surface.clearcoat, surface.clearcoat_roughness, energy);
            energy    += coat * lerp(1.0f, surface.coat_tint, saturate(surface.coat_tint_strength));
            r          = lerp(r, sqrt(saturate(surface.clearcoat_roughness)), get_rt_reflection_coat(surface.clearcoat, surface.metallic));
        }
        result *= energy;
        if (!pass_uint(pass_split_rc::contact))
        {
            float3 direction = get_dominant_specular_direction(surface.normal, v, r);
            result          *= specular_occlusion_bent(surface.bent_normal, surface.occlusion, direction, nv, r, r * r);
        }
    }
    tex_uav[pixel] = validate_output(float4(result, 1));
}
