// Compact traversal result shared by reflection and path tracing libraries.
#ifndef SPARTAN_COMMON_RAY_HIT
#define SPARTAN_COMMON_RAY_HIT

// Four 32-bit words (16 bytes). Surface/material state stays in the caller.
// Keep the same layout in the independently compiled hit, miss and debug programs.
struct [raypayload] HitPayload
{
    float hit_distance       : read(caller) : write(closesthit, miss);
    uint instance_index      : read(caller) : write(closesthit, miss);
    uint primitive_index     : read(caller) : write(closesthit, miss);
    uint barycentrics_packed : read(caller) : write(closesthit, miss);
};

uint pack_hit_barycentrics(float2 barycentrics)
{
    uint2 uv = uint2(round(saturate(barycentrics) * 65535.0f));
    return uv.x | (uv.y << 16u);
}

float3 unpack_hit_barycentrics(uint packed)
{
    // ReSTIR PT Enhanced stores barycentrics as UNORM16x2. Unlike half floats,
    // this preserves uniform precision across the entire triangle.
    float2 uv = float2(packed & 0xffffu, packed >> 16) / 65535.0f;
    // Independent rounding can move an edge sample just outside the triangle.
    float3 bary = float3(max(0.0f, 1.0f - uv.x - uv.y), uv);
    return bary / (bary.x + bary.y + bary.z);
}

#endif
