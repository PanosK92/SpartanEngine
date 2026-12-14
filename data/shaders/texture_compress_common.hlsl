/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common_resources_buffers.hlsl"
#include "common_resources_gpu_driven.hlsl"

// RHI_Texture dispatches one thread for each 4x4 block.
static const uint bc_pixels_per_block = 16;

// Compressonator selects different algorithms at 0.5 and 0.75. Keep the
// chosen quality constant so the compiler drops the unused encoders.
static const float bc_quality = 0.6f;

struct BcBlock
{
    uint2 origin;
    uint2 size;
    uint input_offset;
    uint output_index;
};

float4 load_bc_rgba8(BcBlock block, uint pixel_index)
{
    // Mips share a flat RGBA8 buffer. Replicate edge texels in partial blocks.
    uint2 local = uint2(pixel_index % 4, pixel_index / 4);
    uint2 pixel = min(block.origin + local, block.size - 1);
    uint packed = tex_compress_in[block.input_offset + pixel.y * block.size.x + pixel.x];
    return float4((packed >> uint4(0, 8, 16, 24)) & 255u);
}

float4 load_bc_unorm(BcBlock block, uint pixel_index)
{
    return load_bc_rgba8(block, pixel_index) / 255.0f;
}

void compress_bc_block(BcBlock block);

[numthreads(pass_texture_compress::blocks_per_group, 1, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint row_stride  = pass_uint(pass_texture_compress::groups_per_row) * pass_texture_compress::blocks_per_group;
    uint block_index = thread_id.y * row_stride + thread_id.x;
    if (block_index >= pass_uint(pass_texture_compress::block_count))
    {
        return;
    }

    uint blocks_x = pass_uint(pass_texture_compress::block_count_x);
    uint block_y  = block_index / blocks_x;
    uint block_x  = block_index - block_y * blocks_x;

    BcBlock block;
    block.origin       = uint2(block_x, block_y) * 4;
    block.size.x       = pass_uint(pass_texture_compress::mip_width);
    block.size.y       = pass_uint(pass_texture_compress::mip_height);
    block.input_offset = pass_uint(pass_texture_compress::input_offset);
    block.output_index = pass_uint(pass_texture_compress::output_offset) + block_index;
    compress_bc_block(block);
}
