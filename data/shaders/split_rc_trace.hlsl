/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "split_rc_common.hlsl"
#if !defined(RC_SECONDARY)
#define RAY_SHADOW_ATLAS
#endif
#include "common_ray_surface.hlsl"

// Consume exactly the slots written by the preceding primary phase. Store the
// resolved position and normal over the now-dead geometry validation words.
#if defined(RC_SECONDARY)
[numthreads(8, 8, 1)]
void main_cs(uint2 tile : SV_DispatchThreadID)
{
    uint2 pixel = secondary_pixel(tile, buffer_frame.frame);
    if (any(tile >= secondary_size()) || any(pixel >= uint2(rc_width, rc_height)))
    {
        return;
    }
    uint id              = pixel.y * rc_width + pixel.x;
    SavedHit hit         = rc_hits[id];
    rc_hits[id].instance = ~0u;
    if (hit.instance >= pass_uint(pass_split_rc::instances))
    {
        return;
    }
    GeometryInfo geo = geometry_infos[hit.instance];
    if (hit.primitive >= geo.padding_rt || geo.vertex_offset != hit.vertex_offset ||
        geo.index_offset != hit.index_offset || geo.material_index != hit.material)
    {
        return;
    }
    uint first      = geo.index_offset + 3u * hit.primitive;
    float3x3 model  = float3x3(geo.object_to_world_0.xyz, geo.object_to_world_1.xyz, geo.object_to_world_2.xyz);
    float3 position = float3(geo.object_to_world_0.w, geo.object_to_world_1.w, geo.object_to_world_2.w);
    float3 p[3];
    [unroll]
    for (uint k = 0; k < 3; ++k)
    {
        p[k] = mul(load_pulled_vertex(geo.vertex_offset + geometry_indices[first + k]).position, model);
    }
    float3 normal = cross(p[1] - p[0], p[2] - p[0]);
    if (dot(normal, normal) < 1e-20f)
    {
        return;
    }
    position         += p[0] * (1.0f - hit.bary.x - hit.bary.y) + p[1] * hit.bary.x + p[2] * hit.bary.y;
    hit.vertex_offset = asuint(position.x);
    hit.index_offset  = asuint(position.y);
    hit.material      = asuint(position.z);
    hit.back_face     = make_receiver(position, normalize(hit.back_face ? -normal : normal)).normal;
    rc_hits[id]       = hit;
    insert_probe(0, nearest_probe(position, secondary_lod(position, get_camera_position())));
}
#else

bool covered(GeometryInfo geo, uint primitive, float2 bary)
{
    MaterialParameters mat = material_parameters[geo.material_index];
    if (!mat.is_alpha_tested())
    {
        return true;
    }
    float alpha = mat.color.a;
    if (rt_has_albedo_texture(geo, mat))
    {
        uint first = geo.index_offset + 3u * primitive;
        float3 w   = float3(1.0f - bary.x - bary.y, bary);
        float2 uv  = 0;
        [unroll]
        for (uint i = 0; i < 3; ++i)
        {
            uv += unpack_vertex_uv(load_pulled_vertex(geo.vertex_offset + geometry_indices[first + i]).uv) * w[i];
        }
        uv = uv * geo.uv_tiling + geo.uv_offset;
        if (geo.uv_rotation != 0.0f)
        {
            uv = rotate_uv_90(uv, geo.uv_rotation);
        }
        uint texture_index = get_material_texture_index(geo.material_index, material_texture_index_albedo);
        alpha             *= material_textures[NonUniformResourceIndex(texture_index)].SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), uv, 0).a;
    }
    return alpha >= mat.alpha_cutoff;
}

float closest(RayDesc ray, uint instance_mask, out SavedHit hit)
{
    hit          = (SavedHit)0;
    hit.instance = ~0u;
    RayQuery<RT_TRIANGLE_FLAGS> query;
    query.TraceRayInline(tlas, RAY_FLAG_NONE, instance_mask, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            GeometryInfo geo = geometry_infos[query.CandidateInstanceIndex()];
            if (covered(geo, RT_CANDIDATE_PRIMITIVE(query), query.CandidateTriangleBarycentrics()))
            {
                query.CommitNonOpaqueTriangleHit();
            }
        }
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return -1.0f;
    }
    hit.instance      = query.CommittedInstanceIndex();
    hit.primitive     = RT_COMMITTED_PRIMITIVE(query);
    hit.bary          = query.CommittedTriangleBarycentrics();
    GeometryInfo geo  = geometry_infos[hit.instance];
    hit.vertex_offset = geo.vertex_offset;
    hit.index_offset  = geo.index_offset;
    hit.material      = geo.material_index;
    return query.CommittedRayT();
}

float3 sample_secondary(float3 pos, float3 normal)
{
    uint lod   = secondary_lod(pos, get_camera_position());
    uint probe = find_probe_index(0, nearest_probe(pos, lod));
    if (probe >= SPLIT_RC_MAX_PROBES)
    {
        return 0;
    }
    float4 sum = 0;
    [unroll]
    for (uint i = 0; i < 32; ++i)
    {
        float cosine = max(0.0f, dot(normal, bin_to_dir(i, cascade_bin_grid(0))));
        sum         += load_half(rc_merged[SPLIT_RC_FEEDBACK_OFFSET + probe * 32 + i]) * cosine;
    }
    return sum.rgb / max(sum.w, 1e-5f);
}

// Spartan supplies radiometric lights and its material adapter. Keep local
// light attenuation here, independent of interval deposition and feedback.
float3 hit_radiance(RaySurface surface)
{
    float3 normal   = surface.geometric_normal;
    float3 position = surface.position;
    float3 direct   = 0;
    for (uint i = 0; i < pass_uint(pass_split_rc::lights); ++i)
    {
        LightParameters light = light_parameters[i];
        bool directional      = (light.flags & 1u) != 0;
        if (!directional && ((light.flags & 128u) || !ray_light_may_reach(light, position, normal)))
        {
            continue;
        }
        float3 incoming = directional ? light.color.rgb * light.intensity * saturate(dot(normal, -light.direction)) : ray_light_irradiance(i, position, normal);
        if (!any(incoming > 0.0f))
        {
            continue;
        }
        if (ray_light_casts_shadows(light))
        {
            RayDesc shadow;
            shadow.Origin    = offset_ray(position, normal);
            shadow.Direction = -light.direction;
            shadow.TMin      = 0;
            shadow.TMax      = 1e30f;
            if (!directional)
            {
                // Stop before the fixture. A panel can straddle the receiver plane.
                bool area       = (light.flags & (1u << 6)) != 0u;
                float3 target   = light.position - shadow.Origin;
                if (area)
                {
                    target = ray_area_shadow_vector(light, target, normal);
                }
                float distance  = length(target);
                float clearance = area ? ray_area_shadow_safety(light) : 0.01f;
                if (distance <= clearance || dot(normal, target) <= 0.0f)
                {
                    direct += incoming;
                    continue;
                }
                shadow.Direction = target / distance;
                shadow.TMax      = distance - clearance;
            }
            SavedHit blocker;
            if (closest(shadow, 0x11, blocker) >= 0.0f)
            {
                continue;
            }
        }
        else
        {
            incoming *= ray_atlas_visibility(i, light, position, normal);
        }
        if (directional)
        {
            incoming *= cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), position, -light.direction, get_camera_position());
        }
        direct += incoming;
    }
    float3 feedback = 0;
    if (pass_bool(pass_split_rc::previous))
    {
        feedback = sample_secondary(position, normal);
    }
    // Spartan lights supply irradiance. Convert it to outgoing diffuse radiance
    // at this hit. Feedback is already a cosine-normalized radiance average.
    return surface.emission + surface.albedo * (1.0f - surface.metallic) * (direct * INV_PI + feedback);
}

void deposit(uint ray_id, uint level, uint key, float2 uv, float distance)
{
    uint3 cell;
    uint lod;
    unpack_probe_key(key, cell, lod);
    float cutoff = pass_float(pass_split_rc::cutoff) * level_voxel_size(0.1f, lod);
    uint last    = distance < 0 ? 3 : hit_cascade(distance, cutoff);
    for (uint c = 0; c <= last; ++c)
    {
        uint probe = find_probe_index(c, pack_probe_key(int3(cell >> c), lod));
        if (probe >= SPLIT_RC_MAX_PROBES)
        {
            break;
        }
        uint2 grid = cascade_bin_grid(c);
        uint bin   = c * SPLIT_RC_BINS_PER_CASCADE + probe * grid.x * grid.y + dir_to_bin(uv, grid);
        uint link  = ray_id * 8 + level * 4 + c;
        uint head  = (link + 1) | (c == last ? 0x80000000u : 0u);
        uint previous;
        InterlockedExchange(rc_heads[bin], head, previous);
        rc_links[link] = uint2(previous, previous == 0 ? bin + 1 : 0);
        InterlockedAdd(rc_votes[c * SPLIT_RC_MAX_PROBES + probe], 1u);
        if (c == 0 && distance < 0.0f)
        {
            InterlockedAdd(rc_votes[sky_vote_index(probe)], 1u);
        }
    }
}

[numthreads(64, 1, 1)]
void main_cs(uint id : SV_DispatchThreadID)
{
    if (id >= pass_uint(pass_split_rc::batch_size))
    {
        return;
    }
    uint flat_id = id + pass_uint(pass_split_rc::batch_start);
#if defined(RC_TRACE_SECONDARY)
    uint samples = 1;
    uint columns = secondary_size().x;
    uint2 gid    = secondary_pixel(uint2(flat_id % columns, flat_id / columns), buffer_frame.frame);
#else
    uint samples = primary_ray_count();
    uint columns = primary_size().x;
    uint2 gid    = primary_pixel(uint2(flat_id % columns, flat_id / columns), pass_uint(pass_split_rc::phase));
#endif
    // Even an out-of-bounds tile or a sky ray must retire its old owner flags.
    for (uint entry = 0; entry < samples * 8; ++entry)
    {
        rc_links[id * samples * 8 + entry] = 0;
    }
    if (any(gid >= uint2(rc_width, rc_height)))
    {
        return;
    }
    uint pixel = gid.y * rc_width + gid.x;
    float3 eye = get_camera_position();
#if defined(RC_TRACE_SECONDARY)
    SavedHit hit = rc_hits[pixel];
    if (hit.instance == ~0u)
    {
        return;
    }
    Receiver receiver = { asfloat(uint3(hit.vertex_offset, hit.index_offset, hit.material)), hit.back_face };
    float3 pos        = receiver.position;
    uint key          = nearest_probe(pos, secondary_lod(pos, eye));
    uint upper        = 0;
    InterlockedAdd(rc_totals[16], 1u);
#else
    Receiver receiver = rc_receivers[pixel];
    if (pass_uint(pass_split_rc::multibounce))
    {
        rc_hits[pixel].instance = ~0u;
    }
    if (missed(receiver))
    {
        return;
    }
    float3 pos = receiver.position;
    float2 weights;
    uint2 lods = probe_level_range(pos, eye, 12.0f, weights);
    uint key   = nearest_probe(pos, lods.x);
    uint upper = weights.y > 0.0f ? nearest_probe(pos, lods.y) : 0;
    uint probe = find_probe_index(0, key);
    if (probe >= SPLIT_RC_MAX_PROBES)
    {
        return;
    }
    uint first;
    InterlockedAdd(rc_rays[4 * SPLIT_RC_MAX_PROBES + probe], samples, first);
#endif
    float3 normal = receiver_normal(receiver);
    RayDesc ray;
    ray.Origin = offset_ray(pos, normal);
    ray.TMin   = 0;
    ray.TMax   = 1e30f;
    for (uint i = 0; i < samples; ++i)
    {
#if defined(RC_TRACE_SECONDARY)
        float2 random = float2(pcg3d(uint3(pixel, buffer_frame.frame, 173u)).xy) * 2.3283064365386963e-10f;
        ray.Direction = uv_to_dir(float2(random.x * 0.5f, random.y));
        if (dot(ray.Direction, normal) < 0.0f)
        {
            ray.Direction = -ray.Direction;
        }
#else
        ray.Direction = ray_direction(first + i, buffer_frame.frame, normal);
#endif
        SavedHit next;
        // Non-shadow-casting geometry still contributes to indirect lighting.
        float distance = closest(ray, 0x59, next);
        float3 radiance;
        if (distance < 0.0f)
        {
            radiance = tex3.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), direction_sphere_uv(ray.Direction), 0).rgb;
        }
        else
        {
            float3 bary        = float3(1.0f - next.bary.x - next.bary.y, next.bary);
            float2 cone        = float2(0, pass_float(pass_split_rc::spread));
            RaySurface surface = ray_surface_reconstruct(distance, next.instance, next.primitive, bary, ray, cone);
            next.back_face     = !surface.front_face;
            radiance           = hit_radiance(surface);
        }
#if defined(RC_TRACE)
        if (i == 0 && pass_uint(pass_split_rc::multibounce))
        {
            rc_hits[pixel] = next;
        }
#endif
        uint ray_id       = id * samples + i;
        rc_colors[ray_id] = float4(radiance, 0);
        float2 uv         = direction_uv(ray.Direction);
        deposit(ray_id, 0, key, uv, distance);
        if (upper)
        {
            deposit(ray_id, 1, upper, uv, distance);
        }
    }
}
#endif
