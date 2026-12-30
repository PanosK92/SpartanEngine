/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common.hlsl"
#include "virtual_shadow.hlsl"

StructuredBuffer<uint4> vsm_slots : register(t98);

// Write reverse-Z far depth only where the cache needs a redraw, including the filter border.
float4 main_vs(uint vertex_id : SV_VertexID) : SV_POSITION
{
    uint slot = vertex_id / 6u;
    if (vsm_slots[slot].w != 1u)
        return float4(0.0f, 0.0f, 0.0f, 1.0f);

    static const float2 corners[6] =
    {
        float2(0, 0), float2(1, 0), float2(0, 1),
        float2(0, 1), float2(1, 0), float2(1, 1)
    };
    float2 pixel = vsm_pool_origin(slot) + corners[vertex_id % 6u] * vsm_tile_size;
    return float4(uv_to_ndc(pixel / vsm_atlas_size), 0.0f, 1.0f);
}
