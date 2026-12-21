/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "split_rc_common.hlsl"

// Only the link that observed an empty head owns the reduction. Trace has
// finished publishing all links before any lane can walk a chain. Zero is
// the sentinel, bit 31 marks terminal radiance instead of transmission.
[numthreads(64, 1, 1)]
void main_cs(uint id : SV_DispatchThreadID)
{
    uint limit = pass_uint(pass_split_rc::batch_size) * 8;
    if (id >= limit)
    {
        return;
    }
    uint owner = rc_links[id].y;
    if (!owner)
    {
        return;
    }

    uint bin    = owner - 1;
    uint head   = rc_heads[bin];
    float4 sum  = rc_fluence[bin];
    float count = rc_counts[bin];
#ifndef __spirv__
    [allow_uav_condition]
#endif
    while (head != 0)
    {
        uint link = (head & 0x7fffffffu) - 1;
        if ((head & 0x80000000u) != 0)
        {
            sum.rgb += rc_colors[link / 8].rgb;
        }
        else
        {
            sum.w += 1.0f;
        }
        count += 1.0f;
        head   = rc_links[link].x;
    }
    rc_heads[bin]   = 0;
    rc_fluence[bin] = sum;
    rc_counts[bin]  = count;
}
