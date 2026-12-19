/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common_ray_hit.hlsl"

// These stages only return the intersection. Shading stays in the calling pass.
[shader("closesthit")]
void closest_hit(inout HitPayload payload : SV_RayPayload, in BuiltInTriangleIntersectionAttributes attribs : SV_IntersectionAttributes)
{
    payload.hit_distance        = RayTCurrent();
    payload.instance_index      = InstanceIndex();
#if defined(RT_CLUSTER_GEOMETRY)
    payload.primitive_index     = GeometryIndex() + PrimitiveIndex(); // Cluster base is zero for a regular BLAS.
#else
    payload.primitive_index     = PrimitiveIndex();
#endif
    payload.barycentrics_packed = pack_hit_barycentrics(attribs.barycentrics);
}

[shader("miss")]
void miss(inout HitPayload payload : SV_RayPayload)
{
    payload.hit_distance        = -1.0f;
    payload.instance_index      = 0u;
    payload.primitive_index     = 0u;
    payload.barycentrics_packed = 0u;
}
