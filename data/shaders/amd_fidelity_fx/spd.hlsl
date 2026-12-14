/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============
#include "../common_resources.hlsl"
//=======================

#define A_GPU
#define A_HLSL
#define SPD_NO_WAVE_OPERATIONS
#ifndef SPD_MIN
#define SPD_LINEAR_SAMPLER
#endif

#include "ffx_a.h"

groupshared AF4 spd_intermediate[16][16];
groupshared AU1 spd_counter;
static bool spd_store_enabled = true; // webgpu only, cleared on the workgroups that aren't last

AF4 SpdLoadSourceImage(ASU2 p, AU1 slice)
{
    float2 resolution_out = pass_float2(pass_spd::resolution);
#ifndef SPD_MIN
    float2 uv             = (p + 0.5f) / resolution_out;
    return tex.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0);
#else
    // Min reductions must include each source texel, never a filtered tap.
    return tex.Load(int3(clamp(p, int2(0, 0), int2(resolution_out) - 1), 0));
#endif
}

// Load from mip 5
AF4 SpdLoad(ASU2 pos, AU1 slice)
{
    return tex_uav_mips[5][pos];
}

void SpdStore(ASU2 pos, AF4 value, AU1 index, AU1 slice)
{
#if defined(API_WEBGPU)
    if (spd_store_enabled && index < 8)
#else
    if (spd_store_enabled)
#endif
    {
        tex_uav_mips[index][pos] = value;
    }
}

AF4 SpdLoadIntermediate(AU1 x, AU1 y)
{
    return spd_intermediate[x][y];
}

void SpdStoreIntermediate(AU1 x, AU1 y, AF4 value)
{
    spd_intermediate[x][y] = value;
}

AF4 SpdReduce4(AF4 s1, AF4 s2, AF4 s3, AF4 s4)
{
#ifdef SPD_MIN
    return min(min(s1, s2), min(s3, s4));
#else
    return (s1 + s2 + s3 + s4) * 0.25f;
#endif
}

void SpdIncreaseAtomicCounter(AU1 slice)
{
    InterlockedAdd(g_atomic_counter[0], 1, spd_counter);
}

AU1 SpdGetAtomicCounter()
{
    return spd_counter;
}

void SpdResetAtomicCounter(AU1 slice)
{
    if (spd_store_enabled)
    {
        g_atomic_counter[0] = 0;
    }
}

#include "ffx_spd.h"

[numthreads(256, 1, 1)]
void main_cs(uint3 work_group_id : SV_GroupID, uint local_thread_index : SV_GroupIndex)
{
    uint mip_count        = pass_uint(pass_spd::mip_count);
    uint work_group_count = pass_uint(pass_spd::work_group_count);
    SpdDownsample(work_group_id.xy, local_thread_index, mip_count, work_group_count, work_group_id.z);
}
