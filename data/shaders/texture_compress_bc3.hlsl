/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define ASPM_HLSL
#include "compressonator/bcn_common_kernel.h"
#include "texture_compress_common.hlsl"

void compress_bc_block(BcBlock block)
{
    float3 rgb[bc_pixels_per_block];
    float  alpha[bc_pixels_per_block];
    for (uint i = 0; i < bc_pixels_per_block; ++i)
    {
        float4 pixel = load_bc_unorm(block, i);
        rgb[i]       = pixel.rgb;
        alpha[i]     = pixel.a;
    }

    tex_compress_out[block.output_index] = CompressBlockBC3_UNORM(rgb, alpha, bc_quality, false);
}
