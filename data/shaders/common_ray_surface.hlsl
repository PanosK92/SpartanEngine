/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_RAY_SURFACE
#define SPARTAN_COMMON_RAY_SURFACE

//= INCLUDES =====================
#include "common_terrain.hlsl"
#include "common_decals.hlsl"
#include "common_puddles.hlsl"
#include "common_ray_hit.hlsl"
#include "common_interior.hlsl"
#include "common_radiance_cache.hlsl"
#include "rt_visibility.hlsl"
#include "sky/cloud_shadow.hlsl"
#ifdef RAY_SHADOW_ATLAS
#include "shadow_mapping.hlsl"
#endif
//================================

// surfaces met by reflection, bounce and refraction rays, reconstructed from the hit triangle with
// the same material evaluation the g-buffer runs (terrain layers, road weathering, decals, puddles and
// rain), so a reflection shows the surface the camera would see

struct RaySurface
{
    float3 position;
    float  hit_distance;
    float3 normal;
    float3 geometric_normal;
    float3 albedo;
    float  roughness;
    float  metallic;
    float3 emission;
    float  alpha;
    float  triangle_area;
    uint   material_index;
    bool   front_face;
    bool   hit;
};

// ray cones, akenine-moller 2021, a ray carries a cone of width and spread angle, at the hit its
// footprint over the texel density of the triangle picks the mip, each texture adds its own resolution
float2 ray_cone_propagate(float2 cone, float distance)
{
    return float2(cone.x + cone.y * distance, cone.y);
}

float ray_cone_mip(float lod, uint texture_index)
{
    uint width, height, levels;
    material_textures[NonUniformResourceIndex(texture_index)].GetDimensions(0, width, height, levels);
    return clamp(lod + 0.5f * log2(float(width) * float(height)), 0.0f, float(levels) - 1.0f);
}

// a cone this narrow is a mirror or a polished pane, its hit is seen as sharply as a surface in front of the camera
static const float k_sharp_cone_spread = 0.003f;

// how far the texture coordinate moves along an offset on the triangle
float2 ray_triangle_uv_offset(float3 offset, float3 edge1, float3 edge2, float3 face, float2 duv1, float2 duv2)
{
    float inv_area = 1.0f / max(dot(face, face), 1e-20f);
    return duv1 * (dot(cross(offset, edge2), face) * inv_area) + duv2 * (dot(cross(edge1, offset), face) * inv_area);
}

// a sharp cone filters along the ellipse it cuts out of the surface, like the g-buffer, one mip for the whole ellipse
// would smear a floor seen at a grazing angle, a wide lobe has no use for that and takes the single mip
float4 ray_cone_sample(uint texture_index, float2 uv, float lod, bool sharp, float2 uv_dx, float2 uv_dy)
{
    [branch]
    if (sharp)
        return material_textures[NonUniformResourceIndex(texture_index)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv, uv_dx, uv_dy);

    return material_textures[NonUniformResourceIndex(texture_index)].SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), uv, ray_cone_mip(lod, texture_index));
}

// cone is the width in metres and the spread in radians at the ray origin
RaySurface ray_surface_reconstruct(float ray_t, uint instance_index, uint primitive_index, float3 bary, RayDesc ray, float2 cone, bool camera_ray = false)
{
    RaySurface surface = (RaySurface)0;
    surface.hit        = ray_t >= 0.0f;
    if (!surface.hit)
        return surface;

    GeometryInfo geo       = geometry_infos[instance_index];
    uint material_index    = geo.material_index;
    MaterialParameters mat = material_parameters[material_index];

    uint index_base = geo.index_offset + primitive_index * 3;
    uint i0         = geometry_indices[index_base + 0];
    uint i1         = geometry_indices[index_base + 1];
    uint i2         = geometry_indices[index_base + 2];

    PulledVertex v0 = load_pulled_vertex(geo.vertex_offset + i0);
    PulledVertex v1 = load_pulled_vertex(geo.vertex_offset + i1);
    PulledVertex v2 = load_pulled_vertex(geo.vertex_offset + i2);

    float2 uv0 = unpack_vertex_uv(v0.uv);
    float2 uv1 = unpack_vertex_uv(v1.uv);
    float2 uv2 = unpack_vertex_uv(v2.uv);

    float2 texcoord       = uv0 * bary.x + uv1 * bary.y + uv2 * bary.z;
    float3 normal_object  = normalize(unpack_vertex_oct(v0.normal) * bary.x + unpack_vertex_oct(v1.normal) * bary.y + unpack_vertex_oct(v2.normal) * bary.z);
    float3 tangent_object = normalize(unpack_vertex_oct(v0.tangent) * bary.x + unpack_vertex_oct(v1.tangent) * bary.y + unpack_vertex_oct(v2.tangent) * bary.z);

    float3x3 obj_to_world = float3x3(geo.object_to_world_0.xyz, geo.object_to_world_1.xyz, geo.object_to_world_2.xyz);
    float3x3 world_to_obj = float3x3(geo.world_to_object_0.xyz, geo.world_to_object_1.xyz, geo.world_to_object_2.xyz);
    float3 normal_world   = normalize(mul(normal_object, transpose(world_to_obj)));
    float3 tangent_world  = normalize(mul(tangent_object, obj_to_world));
    float3 edge1_world    = mul(v1.position - v0.position, obj_to_world);
    float3 edge2_world    = mul(v2.position - v0.position, obj_to_world);
    float3 face           = cross(edge1_world, edge2_world);
    float  face_length    = length(face);
    float3 geometric      = face_length > 1e-12f ? face / face_length : normal_world;
    // winding defines the outside, the same test the restir path uses for media
    surface.front_face    = dot(geometric, ray.Direction) <= 0.0f;
    if (!surface.front_face)
        geometric = -geometric;
    if (dot(normal_world, geometric) < 0.0f)
        normal_world = -normal_world;

#if defined(RC_TRACE) || defined(RC_TRACE_SECONDARY)
    float3 hit_pos  = mul(v0.position * bary.x + v1.position * bary.y + v2.position * bary.z, obj_to_world);
    hit_pos        += float3(geo.object_to_world_0.w, geo.object_to_world_1.w, geo.object_to_world_2.w);
#else
    float3 hit_pos  = ray.Origin + ray.Direction * ray_t;
#endif
    float2 uv_scale = abs(geo.uv_tiling);
    float  density; // texture area per world area

    // footprint of the cone at the hit, widened as the surface turns away from the ray
    float footprint = max(ray_cone_propagate(cone, ray_t).x, 1e-4f);
    float cosine    = max(abs(dot(geometric, ray.Direction)), 0.1f);

    // the axes of the ellipse the cone cuts out of the surface
#if defined(RC_TRACE) || defined(RC_TRACE_SECONDARY)
    bool sharp = false;
#else
    bool sharp = cone.y < k_sharp_cone_spread;
#endif
    float3 slant  = ray.Direction - geometric * dot(geometric, ray.Direction);
    slant         = dot(slant, slant) > 1e-8f ? normalize(slant) : normalize(edge1_world);
    float3 axis_x = cross(geometric, slant) * footprint;
    float3 axis_y = slant * (footprint / max(abs(dot(geometric, ray.Direction)), 0.02f));
    float2 uv_dx  = 0.0f;
    float2 uv_dy  = 0.0f;

    if (mat.is_terrain())
    {
        // terrain maps planar world xz with tiling as repeats per meter, matches the raster path
        texcoord = hit_pos.xz * geo.uv_tiling + geo.uv_offset;
        density  = uv_scale.x * uv_scale.y;
    }
    else if (geo.uv_world_space > 0.0f)
    {
        float2 uv_world = compute_world_space_uv(hit_pos, normal_world);
        uv_dx           = (compute_world_space_uv(hit_pos + axis_x, normal_world) - uv_world) * geo.uv_tiling;
        uv_dy           = (compute_world_space_uv(hit_pos + axis_y, normal_world) - uv_world) * geo.uv_tiling;
        uv_world        = uv_world * geo.uv_tiling + geo.uv_offset;

        // branchless inversion
        float2 invert_mask = step(0.5f, geo.uv_invert);
        texcoord           = lerp(uv_world, 1.0f - frac(uv_world) + floor(uv_world), invert_mask);
        density            = uv_scale.x * uv_scale.y;
    }
    else
    {
        texcoord       = texcoord * geo.uv_tiling + geo.uv_offset;
        float2 duv1    = uv1 - uv0;
        float2 duv2    = uv2 - uv0;
        float uv_area  = abs(duv1.x * duv2.y - duv1.y * duv2.x) * uv_scale.x * uv_scale.y;
        density        = uv_area / max(face_length, 1e-12f);
        uv_dx          = ray_triangle_uv_offset(axis_x, edge1_world, edge2_world, face, duv1, duv2) * geo.uv_tiling;
        uv_dy          = ray_triangle_uv_offset(axis_y, edge1_world, edge2_world, face, duv1, duv2) * geo.uv_tiling;
    }

    if (geo.uv_rotation != 0.0f)
    {
        float2 rotated = rotate_uv_90(texcoord, geo.uv_rotation);
        uv_dx          = rotate_uv_90(texcoord + uv_dx, geo.uv_rotation) - rotated;
        uv_dy          = rotate_uv_90(texcoord + uv_dy, geo.uv_rotation) - rotated;
        texcoord       = rotated;
    }

    float cone_lod = 0.5f * log2(max(density, 1e-12f)) + log2(footprint / cosine);

#if defined(RC_TRACE) || defined(RC_TRACE_SECONDARY)
    cone_lod = cone.y == 0.0f ? -64.0f : 0.5f * log2(max(density, 1e-12f)) +
        log2(max(cone.y * ray_t, 1e-6f) / max(abs(dot(geometric, ray.Direction)), 1e-3f));
#endif

    // terrain layers resolve their own textures, 2k is what they are authored at
    bool terrain_shaded    = mat.is_terrain() && mat.terrain_layer_count > 0;
    TerrainSurface terrain = (TerrainSurface)0;
    if (terrain_shaded)
    {
        terrain = terrain_shade_lod(mat, hit_pos, normal_world, texcoord, clamp(cone_lod + 11.0f, 0.0f, 10.0f));
    }

    // normal mapping, same two channel decode and strength as the g-buffer
    if (!terrain_shaded && mat.has_texture_normal())
    {
        uint  normal_texture_index = get_material_texture_index(material_index, material_texture_index_normal);
        float3 normal_sample = ray_cone_sample(normal_texture_index, texcoord, cone_lod, sharp, uv_dx, uv_dy).xyz;
        // the texture's missing blue channel is zero, not a negative tangent space z, using it flips
        // the normal behind the wall and the visibility rays from the hit start outside the room
        normal_sample     = normalize(normal_sample * 2.0f - 1.0f);
        // same road low pass removal as the g-buffer
        if (mat.is_normal_green_up())
            normal_sample.y *= -uv_handedness(normal_world, tangent_world, edge1_world, edge2_world, (uv1 - uv0) * geo.uv_tiling, (uv2 - uv0) * geo.uv_tiling);
        normal_sample.z   = sqrt(max(0.0f, 1.0f - dot(normal_sample.xy, normal_sample.xy)));
        normal_sample.xy *= saturate(max(0.01f, mat.normal));

        float3 ortho_tangent   = tangent_world - normal_world * dot(tangent_world, normal_world);
        float  tangent_len_sq  = dot(ortho_tangent, ortho_tangent);
        float3 fallback_t      = normalize(cross(abs(normal_world.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f), normal_world));
        tangent_world          = tangent_len_sq > 1e-12f ? ortho_tangent * rsqrt(tangent_len_sq) : fallback_t;
        float3 bitangent_world = cross(normal_world, tangent_world);
        float3x3 tbn           = float3x3(tangent_world, bitangent_world, normal_world);
        normal_world           = normalize(mul(normal_sample, tbn));
    }
    else if (terrain_shaded)
    {
        normal_world = terrain.normal;
    }

    float3 albedo = mat.color.rgb;
    float alpha   = mat.color.a;
    if (terrain_shaded)
    {
        albedo = terrain.albedo;
    }
    else if (mat.has_texture_albedo())
    {
        uint albedo_texture_index = get_material_texture_index(material_index, material_texture_index_albedo);
        float4 sampled_albedo = ray_cone_sample(albedo_texture_index, texcoord, cone_lod, sharp, uv_dx, uv_dy);
        if (mat.is_albedo_srgb())
        {
            sampled_albedo.rgb = srgb_to_linear(sampled_albedo.rgb);
        }
        // opaque materials ignore texture alpha, only cutout texels that are gone may carry junk color
        if (sampled_albedo.a > 0.01f || !mat.is_alpha_tested())
        {
            albedo = sampled_albedo.rgb * mat.color.rgb;
        }
        alpha *= sampled_albedo.a;
    }

    float roughness = mat.roughness;
    float metallic  = mat.metalness;
    if (terrain_shaded)
    {
        roughness = terrain.roughness;
        metallic  = terrain.metalness;
    }
    else if (mat.has_texture_roughness() || mat.has_texture_metalness())
    {
        uint packed_texture_index = get_material_texture_index(material_index, material_texture_index_packed);
        if (packed_texture_index > 0u)
        {
            float4 packed = ray_cone_sample(packed_texture_index, texcoord, cone_lod, sharp, uv_dx, uv_dy);
            roughness *= lerp(1.0f, packed.g, (float)mat.has_texture_roughness());
            metallic  *= lerp(1.0f, packed.b, (float)mat.has_texture_metalness());
        }
    }

    // evaluate the same emitter at the ray hit as at a primary raster hit
    float3 emission = 0.0f;
    if (mat.emissive_from_albedo())
    {
        emission = albedo * mat.emissive_strength * photometric_to_radiometric(lighting_emissive_nits_from_albedo);
    }
    else if (mat.has_texture_emissive())
    {
        uint emission_texture_index = get_material_texture_index(material_index, material_texture_index_emission);
        float3 sampled_emission     = ray_cone_sample(emission_texture_index, texcoord, cone_lod, sharp, uv_dx, uv_dy).rgb;
        if (mat.is_emissive_srgb())
        {
            sampled_emission = srgb_to_linear(sampled_emission);
        }
        emission = sampled_emission * mat.emissive_color.rgb * photometric_to_radiometric(lighting_emissive_nits_texture);
    }
    else if (mat.has_emissive_color())
    {
        emission = mat.emissive_color.rgb * photometric_to_radiometric(lighting_emissive_nits_texture);
    }

    [branch]
    if (mat.texture_indices[interior_atlas] != 0u && abs(geometric.y) < 0.01f && ray_t < 95.0f)
    {
        float3 right = float3(-geometric.z, 0, geometric.x);
        float4 pane = interior_pane(right, edge1_world, edge2_world, bary.yz);
        float2 uv_center = interior_uv_center(uv0, uv1, uv2) * geo.uv_tiling + geo.uv_offset;
        interior_shade(mat.texture_indices[interior_atlas], mat.texture_indices[interior_mask],
            uv_center, pane, length(obj_to_world[1]), hit_pos, geometric, ray.Direction, footprint / cosine, ray_t, albedo, emission);
    }

    // At a secondary hit the aggregate averages out. Match the dry deck
    // reflectance before adding decals and the water film.
    bool is_road  = (mat.flags & (1u << 22)) != 0;
    bool is_paint = (mat.flags & (1u << 23)) != 0;
    float occlusion = terrain_shaded ? terrain.occlusion : 1.0f;
    if (camera_ray && !terrain_shaded && (is_road || is_paint))
    {
        // Project a circular ray cone onto the deck. Resolve aggregate across
        // the lane even when the view stretches the footprint down the road.
        float2 along = ray.Direction.xz;
        along = dot(along, along) > 1e-8f ? normalize(along) : float2(0, 1);
        float2 dx = float2(along.y, -along.x) * footprint;
        float2 dy = along * (footprint / cosine);
        float height = 0.5f;
        road_apply_aaa_detail(material_index, is_paint, hit_pos.xz, dx, dy, geometric, texcoord,
            tangent_world.xz, ray_t, footprint / cosine, 0.5f, 0.0f, albedo, normal_world, roughness, occlusion, height);
    }
    else if (!terrain_shaded && (is_road || is_paint))
    {
        float marking;
        float3 substrate = road_substrate(albedo, marking);
        albedo = lerp(substrate, road_marking(albedo), marking);
        roughness = lerp(road_dry_roughness(roughness), 0.64f, marking);
    }
    if ((mat.flags & (1u << 27)) != 0)
        road_weather_zinc(hit_pos, geometric, footprint, albedo, roughness, metallic);

    [branch]
    if (geo.decal_count != 0u)
    {
        float3 decal_ortho      = tangent_world - geometric * dot(tangent_world, geometric);
        float  decal_len_sq     = dot(decal_ortho, decal_ortho);
        float3 decal_fallback   = normalize(cross(abs(geometric.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f), geometric));
        float3 decal_tangent    = decal_len_sq > 1e-12f ? decal_ortho * rsqrt(decal_len_sq) : decal_fallback;
        float3 decal_bitangent  = cross(geometric, decal_tangent);
        apply_decals(uint2(geo.decal_offset, geo.decal_count), hit_pos, geometric, ray.Direction,
            decal_tangent * footprint, decal_bitangent * footprint, albedo, normal_world,
            roughness, metallic, occlusion, emission);
    }

    // standing water and rain, the relief a ray hit can resolve is the terrain height, road ruts need raster uvs
    float relief       = terrain_shaded ? (0.5f - terrain.height) * 0.05f - 0.035f : (1.0f - occlusion) * 0.08f;
    float rain_exposed = 0.0f;
    float puddle_water = ground_water_apply(terrain_shaded, is_road, is_paint, hit_pos, geometric, relief, footprint,
        rain_exposed, albedo, normal_world, roughness, metallic, occlusion);
    bool is_water = (mat.flags & (1u << 13)) != 0;
    if ((rain_exposed > 0.0f || puddle_water > 0.0f) && !is_water)
    {
        bool is_ground = terrain_shaded || is_road || is_paint;
        RainSurface rain;
        rain.vehicle          = false;
        rain.position         = hit_pos;
        rain.geometric_normal = geometric;
        rain.offset           = hit_pos;
        rain.object_rotation  = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);
        rain.porosity         = is_ground ? (terrain_shaded ? 0.88f : ground_water_porosity(terrain_shaded, is_paint)) : saturate((roughness - 0.3f) * 1.8f) * (1.0f - metallic);
        rain.water            = puddle_water;
        rain.footprint        = footprint;
        rain.exposure         = rain_exposed;
        rain.macro_height     = -1.0f;
        rain.detail           = false;
        bool absorbed = false;
        if (!is_ground)
            absorbed = material_apply_moisture(mat, rain_exposed * rain_weather_wetness(), albedo, roughness);
        if (!absorbed)
            rain_apply(rain, albedo, normal_world, roughness, metallic, false);
    }
    if (dot(normal_world, geometric) < 0.0f)
        normal_world = normalize(normal_world - geometric * dot(normal_world, geometric) * 1.01f);

    surface.position         = hit_pos;
    surface.hit_distance     = ray_t;
    surface.normal           = normal_world;
    surface.geometric_normal = geometric;
    surface.albedo           = saturate(albedo);
    surface.roughness        = max(roughness, 0.04f);
    surface.metallic         = saturate(metallic);
    surface.emission         = emission;
    surface.alpha            = saturate(alpha);
    surface.triangle_area    = 0.5f * face_length;
    surface.material_index   = material_index;
    return surface;
}

// Find the closest surface, skipping holes in leaf cards on the way to the sky.
RaySurface ray_surface_trace(RayDesc ray, float2 cone, uint instance_mask = 0xFF)
{
    RayQuery<RT_TRIANGLE_FLAGS> query;
    // As for shadow rays, ignore the underside of the coarse terrain proxy
    // where it bridges a road cutting. Other instances disable face culling.
    query.TraceRayInline(tlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, instance_mask, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
            continue;

        GeometryInfo geo = geometry_infos[query.CandidateInstanceIndex()];
        MaterialParameters mat = material_parameters[geo.material_index];
        float3 position = ray.Origin + ray.Direction * query.CandidateTriangleRayT();
        if (!mat.is_alpha_tested() || rt_candidate_opaque_loaded(geo, mat, RT_CANDIDATE_PRIMITIVE(query), query.CandidateTriangleBarycentrics(), position))
            query.CommitNonOpaqueTriangleHit();
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return (RaySurface)0;

    float2 b = query.CommittedTriangleBarycentrics();
    return ray_surface_reconstruct(query.CommittedRayT(), query.CommittedInstanceIndex(), RT_COMMITTED_PRIMITIVE(query), float3(1.0f - b.x - b.y, b.x, b.y), ray, cone);
}

// Secondary hits use the split sum for their reflected fraction. Reserve it
// before applying the unit-albedo lighting from the cache, as in primary IBL.
void ray_surface_energy(RaySurface s, float3 view_dir, out float3 diffuse, out float3 specular)
{
    float  n_dot_v = max(saturate(dot(s.normal, view_dir)), 0.04f);
    float3 f0      = lerp(0.04f, s.albedo, s.metallic);
    float2 env     = ray_env_brdf(s.roughness, n_dot_v);
    specular       = saturate(f0 * env.x + env.y);
    diffuse        = s.albedo * (1.0f - s.metallic) * (1.0f - specular);
}

float ray_spatial_hash_unit(float2 pixel_xy)
{
    return noise_blue(pixel_xy, false);
}

float2 ray_concentric_disk(float2 u)
{
    if (u.x == 0.0f && u.y == 0.0f)
        return float2(0.0f, 0.0f);

    float r;
    float theta;
    if (abs(u.x) > abs(u.y))
    {
        r     = u.x;
        theta = (PI * 0.25f) * (u.y / u.x);
    }
    else
    {
        r     = u.y;
        theta = (PI * 0.5f) - (PI * 0.25f) * (u.x / u.y);
    }
    return r * float2(cos(theta), sin(theta));
}

// The per-light flag also selects raster casters when both RT groups are off.
bool ray_light_casts_shadows(LightParameters light)
{
    bool directional = (light.flags & 1u) != 0u;
    return (light.flags & (1u << 3)) != 0u && is_ray_traced_shadow_enabled_for_light(directional);
}

#ifdef RAY_SHADOW_ATLAS
// Both RT groups off selects raster shadows. An unchecked group in RT mode stays unshadowed.
float ray_atlas_visibility(uint index, LightParameters light, float3 position, float3 normal)
{
    if (is_ray_traced_shadows_enabled() || (light.flags & (1u << 3)) == 0u)
    {
        return 1.0f;
    }

    Surface receiver  = (Surface)0;
    receiver.position = position;
    receiver.normal   = normal;
    Light caster;
    caster.Load(index);
    return compute_shadow(receiver, caster);
}
#endif

// Match the primary shadow ray's allowance for the fixture. A wide panel
// must still see blockers close to its emitting surface.
float ray_area_shadow_safety(LightParameters light)
{
    return min(min(light.area_width, light.area_height) * 0.5f, 0.08f) + 0.01f;
}

// Aim at the middle of the panel's height interval above the receiver plane.
// This moves continuously off the centre as the horizon clips the rectangle.
float3 ray_area_shadow_vector(LightParameters light, float3 to_center, float3 normal)
{
    float2 half_size = 0.5f * float2(light.area_width, light.area_height);
    float2 slope = half_size * float2(dot(normal, light.direction_right), dot(normal, light.area_up));
    float2 span = abs(slope);
    float extent = span.x + span.y;
    float height = dot(normal, to_center);
    if (height >= extent || height <= -extent)
        return to_center;

    // Project onto the desired height in panel coordinates. If one axis
    // reaches its edge, the other must supply the remaining height.
    float rise = 0.5f * (extent - height);
    float2 projected = span * (rise / max(dot(span, span), 1e-16f));
    float2 minimum = (rise - span.yx) / max(span, 1e-8f);
    float2 offset = half_size * sign(slope) * saturate(max(projected, minimum));
    return to_center + light.direction_right * offset.x + light.area_up * offset.y;
}

// one inline ray traced visibility sample for any light type at a ray hit, returns 0..1
float ray_trace_shadow(LightParameters light_p, float3 hit_position, float3 hit_normal, float2 pixel_xy, bool deterministic_shadow = false)
{
    bool is_directional = (light_p.flags & uint(1U << 0)) != 0;
    bool is_area        = (light_p.flags & uint(1U << 6)) != 0;

    // self intersection bias
    float bias    = 0.005f;
    float3 origin = hit_position + hit_normal * bias;

    // per pixel rotation of the source sample, the denoiser integrates the penumbra over frames;
    // undenoised forward glass reflections pass deterministic_shadow=true to avoid 1-spp sparkle
    float rot_angle = frac(ray_spatial_hash_unit(pixel_xy) + (float)buffer_frame.frame * 0.618034f) * PI2;
    float2 u        = float2(0.5f, 0.333333f) * 2.0f - 1.0f;
    float2 disk     = ray_concentric_disk(u);
    float2 disk_r   = deterministic_shadow ? float2(0.0f, 0.0f) : float2(disk.x * cos(rot_angle) - disk.y * sin(rot_angle), disk.x * sin(rot_angle) + disk.y * cos(rot_angle));

    float3 to_light_center = light_p.position.xyz - origin;
    float  center_dist     = length(to_light_center);
    float3 light_dir_unit  = is_directional ? normalize(-light_p.direction.xyz) : (center_dist > 0.0001f ? to_light_center / center_dist : float3(0.0f, 1.0f, 0.0f));
    float3 up_axis         = abs(light_dir_unit.y) < 0.999f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
    float3 tangent         = normalize(cross(up_axis, light_dir_unit));
    float3 bitangent       = cross(light_dir_unit, tangent);

    float3 direction;
    float  t_max;
    if (is_directional)
    {
        // jittered cone around the sun direction matching trace_inline_shadow_ray
        const float angular_radius = 0.0093f;
        direction = normalize(light_dir_unit + (tangent * disk_r.x + bitangent * disk_r.y) * angular_radius);
        t_max     = 10000.0f;
    }
    else if (is_area)
    {
        // a point on the rectangle from the light's authored right vector
        float3 area_right   = light_p.direction_right;
        float3 area_up      = light_p.area_up;
        float  safety       = ray_area_shadow_safety(light_p);
        float3 to_light     = to_light_center + area_right * disk_r.x * (light_p.area_width * 0.5f) + area_up * disk_r.y * (light_p.area_height * 0.5f);
        if (deterministic_shadow || dot(hit_normal, to_light) <= 0.0f)
            to_light = ray_area_shadow_vector(light_p, to_light_center, hit_normal);
        float  dist         = length(to_light);
        if (dist <= safety + 0.001f)
            return 1.0f;
        direction = to_light / dist;
        t_max     = dist - safety;
    }
    else
    {
        // point and spot, a small spherical source for a soft penumbra
        if (center_dist < 0.0001f)
            return 1.0f;
        const float light_radius = 0.05f;
        float3 to_jit            = light_p.position.xyz + (tangent * disk_r.x + bitangent * disk_r.y) * light_radius - origin;
        float  dist              = length(to_jit);
        direction                = to_jit / dist;
        t_max                    = max(dist - bias * 2.0f, bias);
    }

    // back facing samples carry no light
    if (dot(hit_normal, direction) <= 0.0f)
        return 1.0f;

    RayDesc ray;
    ray.Origin    = origin;
    ray.Direction = direction;
    ray.TMin      = 0.001f;
    ray.TMax      = max(t_max, 0.001f);

    // Match primary lighting: thin glass transmits shadow rays and alpha-tested
    // cutouts are resolved against their textures. Treating glass as opaque here
    // makes refraction turn dark when it switches from screen color to hit shading.
    float visibility = rt_trace_occluder(ray.Origin, ray.Direction, ray.TMin, ray.TMax) < 0.0f ? 1.0f : 0.0f;

    // the clouds are not in the tlas, under an overcast sky the sun the raster lighting dims to a
    // glow would otherwise light every reflected surface at full strength (tex6 is the cloud shadow map)
    if (is_directional && visibility > 0.0f)
    {
        visibility *= cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), hit_position, light_dir_unit, get_camera_position());
    }
    return visibility;
}

// single ray sky visibility test, 1 when the direction reaches the sky within 100 m
float ray_trace_sky_visibility(float3 hit_position, float3 hit_normal, float3 trace_dir)
{
    RayDesc ray;
    ray.Origin    = hit_position + hit_normal * 0.005f;
    ray.Direction = trace_dir;
    ray.TMin      = 0.001f;
    ray.TMax      = 100.0f;

    return rt_trace_occluder(ray.Origin, ray.Direction, ray.TMin, ray.TMax) < 0.0f ? 1.0f : 0.0f;
}

// Bound a panel by its half diagonal. Light::Build handles the exact
// closest-point range and receiver horizon using the entire rectangle.
bool ray_light_may_reach(LightParameters light, float3 position, float3 normal)
{
    if ((light.flags & 1u) != 0u)
        return dot(normal, -light.direction) > 0.0f;

    bool is_area = (light.flags & (1u << 6)) != 0u;
    float3 to_light = light.position - position;
    float range = light.range + (is_area ? light.area_radius + 0.001f : 0.0f);
    if (light.range <= 0.0f || dot(to_light, to_light) > range * range)
        return false;
    return is_area ? dot(light.direction, -to_light) > 0.0f : dot(normal, to_light) > 0.0f;
}

// radiance an analytic light delivers to a lambert surface at a hit, unshadowed
float3 ray_light_irradiance(uint light_index, float3 position, float3 normal)
{
    Surface hit_surface  = (Surface)0;
    hit_surface.position = position;
    hit_surface.normal   = normal;
    Light light;
    light.Build(light_index, hit_surface, true);
    return light.radiance;
}

// what a lambert surface in the open sees when the cache has nothing yet, the darkest sky mip
float3 ray_sky_ambient(Texture2D sky, float sky_mip_count, float3 normal)
{
    return sky.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(normal), sky_mip_count - 1.0f).rgb * 0.3f;
}

// One stable shadow ray per selected light for diffuse secondary bounces.
float ray_trace_shadow_deterministic(LightParameters light_p, float3 hit_position, float3 hit_normal)
{
    bool is_directional = (light_p.flags & uint(1U << 0)) != 0;
    bool is_area        = (light_p.flags & uint(1U << 6)) != 0;

    float  bias      = 0.005f;
    float3 origin    = hit_position + hit_normal * bias;
    float  t_max     = 10000.0f;
    float3 direction;
    if (is_directional)
    {
        direction = normalize(-light_p.direction);
    }
    else
    {
        float3 to_light = light_p.position - origin;
        if (is_area)
            to_light = ray_area_shadow_vector(light_p, to_light, hit_normal);
        float distance = length(to_light);
        float safety   = is_area ? ray_area_shadow_safety(light_p) : bias * 2.0f;
        if (distance <= (is_area ? safety + 0.001f : 0.0001f))
            return 1.0f;
        direction = to_light / distance;
        t_max     = is_area ? distance - safety : max(distance - safety, bias);
    }
    if (dot(hit_normal, direction) <= 0.0f)
        return 1.0f;

    float visibility = rt_trace_occluder(origin, direction, 0.001f, t_max) < 0.0f ? 1.0f : 0.0f;
    if (is_directional && visibility > 0.0f)
    {
        visibility *= cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), hit_position, direction, get_camera_position());
    }
    return visibility;
}

// zero-variance direct lighting for secondary diffuse gi bounces: evaluates the sun plus up to 6 strongest
// shadowed local lights deterministically (completely eliminating multi-lamp reservoir boiling in indoor scenes)
float3 ray_direct_light_diffuse(float3 position, float3 normal, float2 pixel, uint light_count, out float3 sunlight)
{
    float3 direct      = 0.0f;
    uint   first_local = 0u;
    sunlight           = 0.0f;

    if (light_count > 0u && (light_parameters[0].flags & 1u) != 0u)
    {
        // Slot zero is directional. No range, cone or rectangle integration.
        LightParameters sun = light_parameters[0];
        float3 incoming = sun.color.rgb * sun.intensity * saturate(dot(normal, -sun.direction));
        if (any(incoming > 0.0f))
        {
            if (ray_light_casts_shadows(sun))
            {
                incoming *= ray_trace_shadow_deterministic(sun, position, normal);
            }
#ifdef RAY_SHADOW_ATLAS
            else
            {
                incoming *= ray_atlas_visibility(0u, sun, position, normal);
                incoming *= cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), position, -sun.direction, get_camera_position());
            }
#endif
        }
        sunlight    = incoming * INV_PI;
        direct     += incoming;
        first_local = 1u;
    }

    if (light_count > first_local)
    {
        float3 top_c[6] = { float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f) };
        float  top_w[6] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
        uint   top_i[6] = { 0u,   0u,   0u,   0u,   0u,   0u   };

        for (uint i = first_local; i < light_count; i++)
        {
            LightParameters light_p = light_parameters[i];
            if ((light_p.flags & (1u << 7)) != 0u)
                continue;
            if (!ray_light_may_reach(light_p, position, normal))
                continue;

            float3 incoming = ray_light_irradiance(i, position, normal);
            float  weight   = luminance(incoming);
            if (weight <= 0.0f || !light_energy_is_visible(incoming))
                continue;

            if (!ray_light_casts_shadows(light_p))
            {
#ifdef RAY_SHADOW_ATLAS
                incoming *= ray_atlas_visibility(i, light_p, position, normal);
#endif
                direct += incoming;
                continue;
            }

            // insert into sorted top-6 deterministic slots (no random reservoir boiling)
            float3 cand_c = incoming;
            float  cand_w = weight;
            uint   cand_i = i;
            [unroll]
            for (uint k = 0u; k < 6u; k++)
            {
                if (cand_w > top_w[k])
                {
                    float3 prev_c = top_c[k];
                    float  prev_w = top_w[k];
                    uint   prev_i = top_i[k];
                    top_c[k] = cand_c;
                    top_w[k] = cand_w;
                    top_i[k] = cand_i;
                    cand_c   = prev_c;
                    cand_w   = prev_w;
                    cand_i   = prev_i;
                }
            }
        }

        // the slots are sorted, take the strongest and move the rest up, a fixed slot keeps the arrays in registers
        [loop]
        for (uint k = 0u; k < 6u && top_w[0] > 0.0f; k++)
        {
            direct += top_c[0] * ray_trace_shadow_deterministic(light_parameters[top_i[0]], position, normal);
            [unroll]
            for (uint slot = 0u; slot < 5u; slot++)
            {
                top_c[slot] = top_c[slot + 1u];
                top_w[slot] = top_w[slot + 1u];
                top_i[slot] = top_i[slot + 1u];
            }
            top_w[5] = 0.0f;
        }
    }

    return direct * INV_PI;
}

float3 ray_direct_light_diffuse(float3 position, float3 normal, float2 pixel, uint light_count)
{
    float3 sunlight;
    return ray_direct_light_diffuse(position, normal, pixel, light_count, sunlight);
}

// what the analytic lights deliver to a lambert surface at a hit, as the radiance it multiplies its albedo
// with, the sun and one sampled local light, each behind a shadow ray
float3 ray_direct_light(float3 position, float3 normal, float2 pixel, uint light_count, bool deterministic_shadow = false)
{
    float3 direct      = 0.0f;
    uint   first_local = 0u;

    // the sun, then one local light picked in proportion to what it delivers here, a uniform pick
    // scaled by the light count turns a lamp next to the hit into a blotch hundreds of times too bright
    if (light_count > 0u && (light_parameters[0].flags & 1u) != 0u)
    {
        float3 incoming = ray_light_irradiance(0u, position, normal);
        if (ray_light_casts_shadows(light_parameters[0]) && any(incoming > 0.0f))
        {
            incoming *= ray_trace_shadow(light_parameters[0], position, normal, pixel, deterministic_shadow);
        }
        direct     += incoming;
        first_local = 1u;
    }
    if (light_count > first_local)
    {
        // unshadowed local lights are exact, the 2 strongest shadowed local lights are exact (eliminating
        // single-light sampling variance from dominant room lamps), and remaining shadowed lights stream
        // through one weighted reservoir with a bounded MIS multiplier
        float  random   = frac(ray_spatial_hash_unit(pixel + 17.0f) + (float)buffer_frame.frame * 0.7548777f);
        float3 top0     = 0.0f;
        float  top0_w   = 0.0f;
        uint   top0_idx = 0u;
        float3 top1     = 0.0f;
        float  top1_w   = 0.0f;
        uint   top1_idx = 0u;
        float  total    = 0.0f;
        float  chosen_w = 0.0f;
        float3 chosen   = 0.0f;
        uint   index    = 0u;
        for (uint i = first_local; i < light_count; i++)
        {
            LightParameters light_p = light_parameters[i];
            if ((light_p.flags & (1u << 7)) != 0u)
                continue;
            if (!ray_light_may_reach(light_p, position, normal))
                continue;

            // a light too faint to show at the hit is not a candidate, its shadow ray would resolve nothing visible
            float3 incoming = ray_light_irradiance(i, position, normal);
            float  weight   = luminance(incoming);
            if (weight <= 0.0f || !light_energy_is_visible(incoming))
                continue;

            if (!ray_light_casts_shadows(light_p))
            {
                direct += incoming;
                continue;
            }

            // promote the 2 strongest shadowed local lights to exact evaluation and demote any displaced one into the reservoir
            float3 cand   = incoming;
            float  cand_w = weight;
            uint   cand_i = i;
            if (cand_w > top0_w)
            {
                float3 prev_c = top0;
                float  prev_w = top0_w;
                uint   prev_i = top0_idx;
                top0     = cand;
                top0_w   = cand_w;
                top0_idx = cand_i;
                cand     = prev_c;
                cand_w   = prev_w;
                cand_i   = prev_i;
            }
            if (cand_w > top1_w)
            {
                float3 prev_c = top1;
                float  prev_w = top1_w;
                uint   prev_i = top1_idx;
                top1     = cand;
                top1_w   = cand_w;
                top1_idx = cand_i;
                cand     = prev_c;
                cand_w   = prev_w;
                cand_i   = prev_i;
            }

            if (cand_w > 0.0f)
            {
                // one uniform number drives the whole stream, rescaled into the part of it each step leaves
                total += cand_w;
                float p = cand_w / total;
                if (random < p)
                {
                    chosen   = cand;
                    chosen_w = cand_w;
                    index    = cand_i;
                    random   = random / p;
                }
                else
                {
                    random = (random - p) / (1.0f - p);
                }
            }
        }
        if (top0_w > 0.0f)
        {
            top0 *= ray_trace_shadow(light_parameters[top0_idx], position, normal, pixel, deterministic_shadow);
            direct += top0;
        }
        if (top1_w > 0.0f)
        {
            top1 *= ray_trace_shadow(light_parameters[top1_idx], position, normal, pixel, deterministic_shadow);
            direct += top1;
        }
        if (chosen_w > 0.0f)
        {
            chosen *= ray_trace_shadow(light_parameters[index], position, normal, pixel, deterministic_shadow);
            direct += chosen * min(total / chosen_w, 4.0f);
        }
    }
    return direct * INV_PI;
}

// radiance leaving a secondary hit toward the ray origin, direct lighting from the converged
// radiance cache (falling back to sun + sampled local light shadow rays only where the cache has
// not converged yet), diffuse bounce from the cache and sky specular weighted by cell openness
float3 ray_surface_shade_secondary(RaySurface s, float3 view_dir, Texture2D sky, float sky_mip_count, float2 pixel, uint light_count, bool deterministic_shadow = false)
{
    float3 diffuse, specular;
    ray_surface_energy(s, view_dir, diffuse, specular);
    float3 radiance = s.emission;

    // smooth 2x2 tangent-plane filtered world radiance cache lookup eliminates 0.25m voxel tiles on secondary reflection hits
    float confidence;
    float cell_openness;
    float3 cell_direct;
    float direct_confidence;
    float3 cached = radiance_cache_lookup_filtered(s.position, s.normal, 0.0f, confidence, cell_openness, cell_direct, direct_confidence);

    if (light_count > 0u && any(diffuse > 0.0f))
    {
        float3 direct = cell_direct;
        [branch]
        if (direct_confidence < 0.85f)
            direct = ray_direct_light_diffuse(s.position, s.normal, pixel, light_count);
        radiance += diffuse * direct;
    }

    float3 open_sky   = ray_sky_ambient(sky, sky_mip_count, s.normal);
    if (!is_split_rc_enabled() && confidence < 0.5f)
    {
        open_sky *= ray_trace_sky_visibility(s.position, s.normal, s.normal);
    }
    else if (confidence < 1.0f)
    {
        open_sky *= cell_openness;
    }
    float3 indirect   = lerp(open_sky, cached, confidence);
    radiance         += diffuse * indirect;

    float3 reflected  = reflect(-view_dir, s.normal);
    float  horizon    = saturate(1.0f + dot(reflected, s.geometric_normal));
    // only trust sky specular on secondary bounces once cache openness has been measured so indoor glossy hits never fire sky glints
    float  openness   = confidence * cell_openness;
    float3 sky_spec   = sky.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(reflected), s.roughness * s.roughness * (sky_mip_count - 1.0f)).rgb;
    radiance         += sky_spec * specular * horizon * horizon * openness;
    return radiance;
}

float3 ray_surface_shade_secondary_gi(RaySurface s, float3 view_dir, Texture2D sky, float sky_mip_count, float2 pixel, uint light_count)
{
    float3 diffuse  = s.albedo * (1.0f - s.metallic);
    float3 radiance = s.emission;

    // smooth 2x2 tangent-plane filtered lookup avoids voxel boundary seams on secondary diffuse hits
    float  confidence;
    float  cell_openness;
    float3 cell_direct;
    float3 cached = radiance_cache_lookup_filtered(s.position, s.normal, 0.0f, confidence, cell_openness, cell_direct);

    if (any(diffuse > 0.0f))
    {
        float3 direct = ray_direct_light_diffuse(s.position, s.normal, pixel, light_count);
        radiance     += diffuse * direct;
    }

    float3 open_sky     = ray_sky_ambient(sky, sky_mip_count, s.normal);
    float  cache_weight = saturate(confidence * 4.0f);
    if (cache_weight < 1.0f)
    {
        float sky_vis = cell_openness;
        [branch]
        if (!is_split_rc_enabled() && confidence <= 0.05f)
        {
            sky_vis = ray_trace_sky_visibility(s.position, s.normal, s.normal);
        }
        open_sky     *= sky_vis;
    }
    float3 indirect     = lerp(open_sky, cached, cache_weight);
    radiance           += diffuse * indirect;

    return radiance;
}

#endif
