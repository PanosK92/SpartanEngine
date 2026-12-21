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
    const uint channel = pass_uint(pass_texture_compress::channel_0);
    float values[bc_pixels_per_block];
    for (uint i = 0; i < bc_pixels_per_block; ++i)
    {
        values[i] = load_bc_unorm(block, i)[channel];
    }

    tex_compress_out_bc1[block.output_index] = CompressBlockBC4_UNORM(values, bc_quality);
}
