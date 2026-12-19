/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// A static set of alpha-tested shadow casters outside the moving, detailed
// scene. Only the two directional shadow passes use these resources.
#if defined(RT_DISTANT_SHADOWS)
RaytracingAccelerationStructure distant_shadow_tlas : register(t26);
StructuredBuffer<GeometryInfo> distant_shadow_geometry : register(t96);
#endif

float directional_ray_range(float local_range)
{
#if defined(RT_DISTANT_SHADOWS)
    // Large terrain tiles are in the main TLAS. Let ridges occlude distant slopes.
    return max(local_range, buffer_frame.camera_far);
#else
    return local_range;
#endif
}

float2 distant_shadow(float2 visibility, float3 position, float3 direction, float camera_distance, bool foliage, float reach)
{
#if defined(RT_DISTANT_SHADOWS)
    [branch] if (visibility.x > 0.0f)
    {
        float start = pass_float(pass_ray_traced_shadows::distant_start);
        if (camera_distance + reach <= start)
            return visibility;

        // Keep the origin on the actual receiver. A bias based on the main
        // mesh's allowed screen error can step over an entire distant crown.
        RayDesc ray;
        ray.Origin = position;
        ray.Direction = direction;
        ray.TMin = max(start - camera_distance, foliage ? 0.65f : 0.08f);
        ray.TMax = reach;
        RayQuery<RT_TRIANGLE_FLAGS | RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
        q.TraceRayInline(distant_shadow_tlas, RAY_FLAG_NONE, 0xff, ray);
        while (q.Proceed())
        {
            if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
                continue;
            float3 hit = position + q.CandidateTriangleRayT() * direction;
            float3 delta = hit - get_camera_position();
            if (dot(delta, delta) < start * start)
                continue;
            // Every placement of one model shares the same geometry record.
            GeometryInfo geo = distant_shadow_geometry[q.CandidateInstanceID()];
            MaterialParameters mat = material_parameters[geo.material_index];
            if (!mat.is_alpha_tested() || !rt_has_albedo_texture(geo, mat) ||
                rt_candidate_albedo(geo, RT_CANDIDATE_PRIMITIVE(q), q.CandidateTriangleBarycentrics(), hit).a > mat.alpha_cutoff)
                q.CommitNonOpaqueTriangleHit();
        }
        if (q.CommittedStatus() != COMMITTED_NOTHING)
            return float2(0.0f, q.CommittedRayT());
    }
#endif
    return visibility;
}
