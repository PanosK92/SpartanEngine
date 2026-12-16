/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// The solver already has spinning wheel cylinders and an exact terrain height.
// Leaves, grass and decals must not seal a volume of air.
bool fluid_mesh_obstacle(uint material_index)
{
    MaterialParameters material = material_parameters[material_index];
    return !material.is_foliage() && !material.is_terrain() && !material.is_skid_mark() && !material.is_motion_blur_radial();
}

void fluid_static_contact(inout FluidSolid solid, float clearance, bool ground)
{
    if (clearance < solid.distance)
    {
        solid.distance = clearance;
        solid.velocity = 0.0f;
        solid.grip     = ground ? fluid_grip_ground : fluid_grip_body;
        solid.ground   = ground;
    }
}

// Only the first visible surface is known. A cell far behind a wall may be
// open air inside a garage, so return false to let the ray query decide.
bool fluid_depth_contact(float3 position, float h, inout FluidSolid solid)
{
    float4 clip = mul(float4(position, 1.0f), buffer_frame.view_projection);
    if (clip.w <= buffer_frame.camera_near)
        return false;

    float2 uv = ndc_to_uv(clip.xy / clip.w);
    if (any(uv < 0.0f) || any(uv >= 1.0f))
        return false;

    float2 resolution = get_render_resolution_active();
    uint2 pixel       = uint2(uv * resolution);
    float depth       = tex_depth.Load(int3(pixel, 0)).r;
    float gap         = linearize_depth(clip.z / clip.w) - linearize_depth(depth);
    if (depth <= 0.0f || gap < -fluid_boundary_cells * h)
        return true;
    if (gap > 2.0f * h)
        return false;

    uint2 packed  = tex_normal[pixel];
    float3 normal = gbuffer_unpack_geometric_normal(packed);
    if (dot(normal, normal) < 0.5f || !fluid_mesh_obstacle(gbuffer_unpack_material_index(packed, tex_material[pixel])))
        return false;

    float3 surface = get_position(depth, (float2(pixel) + 0.5f) / resolution);
    float plane_distance = dot(position - surface, normal);
    // Project a cell onto the face normal to cover oblique walls. Put the
    // entire shell below upward faces so a road never buries the tire jet.
    float half_width = 0.5f * h * dot(abs(normal), float3(1.0f, 1.0f, 1.0f));
    float offset = normal.y > 0.7f ? half_width : 0.0f;
    fluid_static_contact(solid, abs(plane_distance + offset) - half_width, false);
    return true;
}

#ifdef RAY_TRACING_ENABLED
bool fluid_trace_obstacle(float3 position, float h)
{
    // Two trilinear taps cover the cell and its six face neighbours. A wall
    // itself carries no density, so checking its centre alone alternates the
    // wall between open and closed while smoke presses against it.
    float3 uvw = (position - pass_float3(pass_particles_fluid::origin_previous)) / fluid_size();
    if (any(uvw < 0.0f) || any(uvw > 1.0f))
        return false;
    float3 offset = 0.5f / float3(fluid_resolution);
    float a = tex_fluid_scalar.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw - offset, 0).r;
    float b = tex_fluid_scalar.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw + offset, 0).r;
    if (max(a, b) < 0.0005f)
        return false;

    // Short, two-sided segments through the cell also catch thin roofs and
    // fences. Match the opaque instance mask used for falling leaf contacts.
    [loop]
    for (uint axis = 0u; axis < 3u; ++axis)
    {
        RayDesc ray;
        ray.Direction = 0.0f;
        ray.Direction[axis] = 1.0f;
        ray.Origin    = position - ray.Direction * (0.55f * h);
        ray.TMin      = 0.0f;
        ray.TMax      = 1.1f * h;
        RayQuery<RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
        query.TraceRayInline(tlas, RAY_FLAG_NONE, 0x59, ray);
        while (query.Proceed()) {}
        if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
            continue;
        // The TLAS instance ID is the material index on both D3D12 and Vulkan.
        if (fluid_mesh_obstacle(query.CommittedInstanceID()))
            return true;
    }
    return false;
}
#endif

void fluid_scene_obstacles(float3 position, inout FluidSolid solid)
{
    float h = fluid_cell_size();
    if (solid.distance < 0.0f || (!solid.ground && solid.distance < fluid_boundary_cells * h))
        return;

    // The wheel contact plane can extend through a bank or a raised verge.
    // Only the first layer below the terrain needs a copy of the air above.
    float valid;
    float terrain_y = sample_ocean_terrain_height(position.xz, valid);
    if (valid > 0.5f)
    {
        float clearance = position.y - terrain_y;
        fluid_static_contact(solid, clearance, clearance >= -h);
        if (solid.distance < 0.0f)
            return;
    }

    if (fluid_depth_contact(position, h, solid))
        return;
#ifdef RAY_TRACING_ENABLED
    if (!pass_bool(pass_particles_fluid::trace_scene) || !pass_bool(pass_particles_fluid::history_valid) || solid.distance <= 0.55f * h)
        return;
    if (fluid_trace_obstacle(position, h))
    {
        fluid_static_contact(solid, -0.5f * h, false);
    }
#endif
}
