/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_RESTIR_PATH
#define SPARTAN_RESTIR_PATH
#include "restir_surface.hlsl"
#include "restir_bsdf.hlsl"
#include "restir_medium.hlsl"

bool restir_surface_is_dielectric(PathSurface surface)
{
    return surface.material_alpha > 0.0f && surface.material_alpha < 1.0f && surface.alpha_blend <= 0.0f;
}

float3 restir_surface_transmission_tint(PathSurface surface)
{
    // A thin pane applies its authored shell tint once, without entering a volume.
    float exponent = max(surface.absorption, 0.0f) * max(surface.thickness, 0.0f) * 50.0f;
    return surface.thin_walled && exponent > 0.0f ? pow(saturate(surface.albedo), exponent) : 1.0f;
}

float restir_surface_eta(PathSurface surface, RestirMediumState medium)
{
    if (surface.thin_walled)
    {
        uint surrounding = restir_medium_material(medium.slots.x);
        float incident = surrounding == RESTIR_NO_MEDIUM ? 1.0f : material_parameters[surrounding].ior;
        return incident / surface.ior;
    }
    uint outside = restir_medium_outside_material(medium, surface.material_index, surface.front_facing);
    float outside_ior = outside == RESTIR_NO_MEDIUM ? 1.0f : material_parameters[outside].ior;
    return surface.front_facing ? outside_ior / surface.ior : surface.ior / outside_ior;
}

float3 restir_medium_transmittance(RestirMediumState medium, float distance)
{
    uint material = restir_medium_material(medium.slots.x);
    if (material == RESTIR_NO_MEDIUM || distance <= 0.0f) return 1.0f;
    MaterialParameters mat = material_parameters[material];
    if (buffer_frame.ocean_enabled > 0.5f && material_is_open_water(mat))
        return exp(-get_ocean_extinction() * distance);
    // The engine authors Beer-Lambert density in units of 1/50 metre.
    float exponent = max(mat.absorption, 0.0f) * distance * 50.0f;
    return exponent > 0.0f ? pow(saturate(mat.color.rgb), exponent) : 1.0f;
}

void restir_surface_cross_medium(inout RestirMediumState medium, PathSurface surface, RestirSurfaceSample scatter)
{
    if (scatter.transmission && !surface.thin_walled)
        restir_medium_cross(medium, surface.material_index, 0u, surface.front_facing);
}

PathSurface restir_rc_surface(PathSample s)
{
    PathSurface surface = (PathSurface)0;
    surface.hit = true;
    surface.hit_position = s.rc_pos;
    surface.hit_normal = s.rc_normal;
    surface.geometric_normal = s.rc_geometric_normal;
    surface.albedo = s.rc_albedo;
    surface.roughness = s.rc_roughness;
    surface.metallic = s.rc_metallic;
    surface.material_index = s.rc_material_index;
    surface.front_facing = s.rc_front_facing;
    MaterialParameters mat = material_parameters[s.rc_material_index];
    surface.layered = restir_layered(mat);
    surface.material_alpha = mat.color.a;
    surface.alpha_blend = mat.alpha_blend;
    surface.ior = mat.ior;
    surface.absorption = mat.absorption;
    surface.thickness = mat.thickness;
    surface.thin_walled = mat.is_thin_walled();
    return surface;
}

bool restir_surface_component_is_rough(PathSurface surface, uint component)
{
    if (component != 2u) return true;
    float r = restir_surface_is_dielectric(surface) ? sqrt(restir_dielectric_alpha(surface.roughness))
        : sqrt(D_GGX_Alpha(surface.roughness));
    if (surface.layered)
    {
        MaterialParameters mat = material_parameters[surface.material_index];
        if (mat.clearcoat > 0.0f)
        {
            r = min(r, sqrt(max(mat.clearcoat_roughness, 0.004f)));
        }
    }
    return r > RESTIR_RC_MIN_ROUGHNESS;
}

float3 restir_rc_bsdf_evaluate(PathSample s, float3 view, float3 direction, out float pdf)
{
    PathSurface surface = restir_rc_surface(s);
    bool transmission = (s.flags & PATH_FLAG_TRANSMISSION_AFTER_RC) != 0u;
    float outgoing_cos = dot(surface.hit_normal, direction);
    if (transmission ? outgoing_cos >= 0.0f : outgoing_cos <= 0.0f)
    {
        pdf = 0.0f;
        return 0.0f;
    }
    // The reference reconstructs the RC material with vacuum outside; medium
    // state is replayed along the prefix, not serialized with the cached suffix.
    return restir_surface_evaluate(surface, view, direction, pdf, 1.0f,
        restir_surface_is_dielectric(surface), restir_surface_eta(surface, (RestirMediumState)0), restir_surface_transmission_tint(surface), restir_component_after_rc(s));
}

uint3 restir_trace_hit(RayDesc ray, out float hit_distance, bool opaque_primary = false)
{
    RayQuery<RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> query;
    // The retained primary must describe the opaque G-buffer surface. Instance
    // masks cannot express this: non-shadow-casting glass shares bit 3 with
    // opaque objects, so inspect its material even when the instance marks it opaque.
    query.TraceRayInline(tlas, opaque_primary ? RAY_FLAG_FORCE_NON_OPAQUE : RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        MaterialParameters material = material_parameters[geometry_infos[query.CandidateInstanceIndex()].material_index];
        if (opaque_primary)
        {
            if (material.color.a < 1.0f) continue; // Match Material::IsTransparent().
            if (!material.is_alpha_tested())
            {
                query.CommitNonOpaqueTriangleHit();
                continue;
            }
        }
        if (!material.is_alpha_tested() || rt_candidate_opaque(query.CandidateInstanceIndex(), RT_CANDIDATE_PRIMITIVE(query),
                query.CandidateTriangleBarycentrics(), ray.Origin + ray.Direction * query.CandidateTriangleRayT()))
            query.CommitNonOpaqueTriangleHit();
    }
    hit_distance = -1.0f;
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return 0u;
    hit_distance = query.CommittedRayT();
    return uint3(query.CommittedInstanceIndex(), RT_COMMITTED_PRIMITIVE(query),
        pack_hit_barycentrics(query.CommittedTriangleBarycentrics()));
}

PathSurface restir_trace_surface(RayDesc ray)
{
    float hit_distance;
    uint3 hit = restir_trace_hit(ray, hit_distance);
    return reconstruct_path_surface(hit_distance, hit.x, hit.y, hit.z, ray, 0.0f);
}

// Match the reference's explicit-LOD reconstruction from retained hit identity.
// The connection supplies the view direction; material lookup must not change
// its LOD merely because a different primary reconnects to the same vertex.
bool restir_reconstruct_rc(inout PathSample s, float3 previous_position)
{
    restir_refresh_environment_endpoint(s);
    if (is_area_light_sample(s)) return restir_reconstruct_area_endpoint(s, previous_position);
    if (!is_triangle_reconnection(s)) return true;
    if (is_nee_sample(s) && s.endpoint_light == RESTIR_ENDPOINT_EMTRI)
    {
        if (!restir_pool_hit_position(s.rc_hit, s.rc_pos)) return false;
        EmissiveTriangle tri = emissive_triangles[s.rc_hit.x];
        s.rc_normal = tri.normal;
        s.rc_geometric_normal = tri.normal;
        s.rc_L_nee = tri.emission;
        return true;
    }
    float3 position;
    if (!restir_rc_hit_position(s.rc_hit, position)) return false;
    float3 delta = position - previous_position;
    float d2 = dot(delta, delta);
    if (!restir_connection_distance_valid(d2)) return false;
    RayDesc ray;
    ray.Origin = previous_position;
    ray.Direction = delta * rsqrt(d2);
    ray.TMin = 0.0f;
    ray.TMax = sqrt(d2);
    PathSurface rc = reconstruct_path_surface(ray.TMax, s.rc_hit.x, s.rc_hit.y, s.rc_hit.z, ray, 0.0f);
    s.rc_pos = rc.hit_position;
    bool terminal = is_rc_emissive(s) || is_nee_sample(s);
    s.rc_normal = terminal ? rc.geometric_normal : rc.hit_normal;
    s.rc_geometric_normal = rc.geometric_normal;
    s.rc_albedo = rc.albedo;
    s.rc_roughness = max(rc.roughness, 0.04f);
    s.rc_metallic = rc.metallic;
    s.rc_material_index = rc.material_index;
    s.rc_front_facing = rc.front_facing;
    if (terminal) s.rc_L_nee = rc.emission;
    return all(isfinite(s.rc_normal));
}

// A common criterion for initial selection and both directions of a hybrid shift.
bool restir_prefix_connection_allowed(PathSurface previous, PathSurface rc, float incoming_pdf,
    float outgoing_pdf, float threshold, bool incoming_transmission, uint incoming_component)
{
    if (!restir_surface_component_is_rough(previous, incoming_component))
        return false;
    if (!rc.hit)
        return true;
    float3 delta = rc.hit_position - restir_ray_origin(previous.hit_position, previous.geometric_normal, incoming_transmission);
    float d2 = dot(delta, delta);
    if (!restir_connection_distance_valid(d2))
        return false;
    float3 direction = delta * rsqrt(d2);
    // Equation 5 bounds area densities. BSDF PDFs use the shading normal,
    // but their solid-angle/area conversion uses the actual surface normal.
    float forward_pdf_cos = incoming_pdf * abs(dot(rc.geometric_normal, direction));
    float inverse_pdf_cos = outgoing_pdf * abs(dot(previous.geometric_normal, direction));
    return restir_dual_footprint_allowed(d2, forward_pdf_cos, inverse_pdf_cos, threshold);
}

// Initialize a descriptor at a surface or infinite environment endpoint.
PathSample restir_connection_descriptor(PathSurface previous, PathSurface rc, float3 direction,
    uint vertex, uint replay_seed, bool incoming_transmission = false, uint incoming_component = 0u, bool incoming_delta = false)
{
    PathSample s = (PathSample)0;
    s.seed_path = replay_seed;
    s.rc_length = vertex;
    s.rc_before_specular = incoming_component == 2u;
    s.rc_before_delta = incoming_delta;
    s.flags = PATH_FLAG_HAS_RC | (rc.hit ? 0u : PATH_FLAG_SKY);
    if (incoming_transmission) s.flags |= PATH_FLAG_TRANSMISSION_BEFORE_RC;
    s.rc_hit = uint3(rc.geometry, rc.hit_barycentrics);
    s.rc_pos = rc.hit ? rc.hit_position : direction;
    s.rc_normal = rc.hit ? rc.hit_normal : -direction;
    // The reference uses the reconstructed face normal for the geometry term.
    // Triangle normals are recovered from geometry after storage, so rounding
    // this transient value only changes the BSDF and footprint tests.
    s.rc_geometric_normal = rc.hit ? rc.geometric_normal : 0.0f;
    s.rc_albedo = rc.albedo;
    s.rc_roughness = max(rc.roughness, 0.04f);
    s.rc_metallic = rc.metallic;
    s.rc_material_index = rc.material_index;
    s.rc_front_facing = rc.front_facing;
    s.rc_outgoing_dir = s.rc_normal;
    float3 delta = rc.hit_position - restir_ray_origin(previous.hit_position, previous.geometric_normal, incoming_transmission);
    float distance_sq = dot(delta, delta);
    s.rc_pdf = rc.hit ? abs(dot(s.rc_geometric_normal, delta * rsqrt(distance_sq))) / distance_sq : 1.0f;
    return s;
}

void restir_stream_leaf(inout PathSample selected, inout float weight_sum, PathSample leaf,
    float inverse_density, inout uint selection_seed, bool replay, PathSample requested)
{
    float target = target_scalar(leaf.F);
    float weight = target * inverse_density;
    if (!(weight > 0.0f) || !isfinite(weight))
        return;
    weight_sum += weight;
    bool choose = replay ? leaf.path_length == requested.path_length && leaf.endpoint_light == requested.endpoint_light
                         : random_float(selection_seed) * weight_sum < weight;
    if (choose)
        selected = leaf;
}

bool restir_sample_coverage(PathSurface surface, inout uint seed)
{
    if (surface.alpha_blend > 0.0f && surface.material_alpha < 1.0f)
        return random_float(seed) >= surface.material_alpha;
    return false;
}

bool restir_is_smooth_dielectric_primary(PathSurface surface)
{
    return restir_surface_is_dielectric(surface) && restir_dielectric_alpha(surface.roughness) == 0.0f;
}

RestirSurfaceSample restir_sample_scatter(PathSurface surface, float3 view, inout uint seed, RestirMediumState medium, bool pass_through, int forced_dielectric_branch = -1)
{
    bool dielectric = restir_surface_is_dielectric(surface);
    float eta = dielectric ? restir_surface_eta(surface, medium) : 1.0f;
    float2 xi = random_float2(seed);
    float lobe = dielectric ? random_float(seed) : 0.0f;
    if (pass_through)
    {
        RestirSurfaceSample scatter = (RestirSurfaceSample)0;
        scatter.direction = -view;
        scatter.weight = 1.0f;
        scatter.component = 2u;
        scatter.transmission = true;
        scatter.delta = true;
        scatter.valid = true;
        return scatter;
    }
    return restir_surface_sample(surface, view, float3(xi, lobe), 1.0f, dielectric, eta, restir_surface_transmission_tint(surface), forced_dielectric_branch);
}

// One BSDF spine with a light-ending leaf at each vertex. Reconnection is
// selected incrementally, so the walk needs no per-vertex array or second trace.
// The prefix uses random-number measure; the connection and RC outgoing edges
// retain their sampled lobes in solid-angle measure. initial_weight includes
// their joint direction/component densities, not the marginal footprint PDFs.
PathSample trace_path_from_primary(PathSurface camera_hit, float3 view, float3 camera_position,
    uint replay_seed, inout uint seed, out float3 reference_radiance, bool replay, PathSample requested, int forced_primary_dielectric_branch = -1)
{
    float3 dir = -view;
    PathSample selected = (PathSample)0;
    PathSample connection = (PathSample)0;
    float weight_sum = 0.0f;
    uint selection_seed = seed ^ 0x68bc21ebu;
    reference_radiance = 0.0f;
    PathSurface previous = (PathSurface)0;
    previous.hit_position = camera_position;
    float3 throughput = 1.0f;
    float3 reference_throughput = 1.0f;
    float connection_source_pdf = 1.0f;
    float3 suffix = 1.0f;
    float connection_density = 1.0f;
    float incoming_pdf = 1.0f;
    float incoming_joint_pdf = 1.0f;
    uint incoming_component = 0u;
    bool incoming_transmission = false;
    bool incoming_delta = true;
    RestirMediumState medium = (RestirMediumState)0;
    bool incoming_nee_supported = true;
    float roulette_weight = 1.0f;
    float threshold = RESTIR_RC_FOOTPRINT_C * restir_primary_footprint_sq(camera_hit.hit_position, camera_hit.geometric_normal, camera_position);
    float first_hit_distance = 0.0f;
    float3 first_hit_position = 0.0f;
    [loop] for (uint depth = 1u; depth <= RESTIR_MAX_PATH_LENGTH; ++depth)
    {
        RayDesc ray;
        ray.Origin = restir_ray_origin(previous.hit_position, previous.geometric_normal, incoming_transmission);
        ray.Direction = dir;
        ray.TMin = RESTIR_RAY_T_MIN;
        ray.TMax = RESTIR_RAY_T_MAX;
        bool at_camera_hit = depth == 1u;
        PathSurface current;
        if (at_camera_hit)
            current = camera_hit;
        else
            current = restir_trace_surface(ray);
        if (!at_camera_hit && medium.slots.x == 0u)
        {
            uint area_light_index;
            float area_hit_t;
            float3 area_hit_pos;
            float3 area_radiance;
            float max_area_t = current.hit ? current.hit_distance : RESTIR_RAY_T_MAX;
            if (restir_trace_analytic_area_light(ray.Origin, dir, max_area_t, area_light_index, area_hit_t, area_hit_pos, area_radiance))
            {
                if (depth == 2u)
                {
                    first_hit_distance = area_hit_t;
                    first_hit_position = area_hit_pos;
                }
                float area_nee_pdf = restir_analytic_area_source_pdf(area_light_index, ray.Origin, area_hit_pos, dir, depth - 1u);
                float area_mis = incoming_nee_supported ? restir_area_endpoint_mis(depth, false, area_nee_pdf, incoming_pdf) : 1.0f;
                reference_radiance += reference_throughput * area_radiance * area_mis * roulette_weight;
                PathSample area_leaf = connection;
                float area_inv_density = connection_density;
                if (has_reconnection(connection))
                {
                    area_leaf.rc_L_post = suffix * area_radiance * (depth == connection.rc_length + 1u ? 1.0f : area_mis);
                    area_leaf.F = throughput * area_radiance * area_mis * connection_source_pdf;
                }
                else
                {
                    area_leaf = (PathSample)0;
                    area_leaf.seed_path = replay_seed;
                    area_leaf.rc_pos = depth == 2u ? area_hit_pos : first_hit_position;
                    area_leaf.rc_normal = camera_hit.hit_normal;
                    area_leaf.rc_outgoing_dir = camera_hit.hit_normal;
                    area_leaf.F = throughput * area_radiance * area_mis;
                    area_inv_density = 1.0f;
                }
                area_leaf.endpoint_pooled = false;
                area_leaf.endpoint_environment = false;
                area_leaf.endpoint_geometry = 0u;
                area_leaf.rc_nee_pdf = area_nee_pdf;
                area_leaf.path_length = depth;
                area_leaf.endpoint_light = RESTIR_ENDPOINT_BSDF_AREA;
                restir_stream_leaf(selected, weight_sum, area_leaf, area_inv_density * roulette_weight, selection_seed, replay, requested);
                if (replay && requested.path_length == depth && requested.endpoint_light == RESTIR_ENDPOINT_BSDF_AREA)
                {
                    break;
                }
            }
        }
        float3 transmittance = current.hit ? restir_medium_transmittance(medium, current.hit_distance) : 1.0f;
        throughput *= transmittance;
        reference_throughput *= transmittance;
        if (has_reconnection(connection)) suffix *= transmittance;
        bool dielectric = restir_surface_is_dielectric(current);
        bool pass_through = restir_sample_coverage(current, seed);
        float eta = dielectric ? restir_surface_eta(current, medium) : 1.0f;
        if (depth == 2u)
        {
            first_hit_distance = current.hit ? length(current.hit_position - camera_hit.hit_position) : RESTIR_MISS_HIT_DISTANCE;
            first_hit_position = current.hit ? current.hit_position : dir;
        }
        // Match the reference's default useLightsInDielectricVolumes=false.
        // This affects surface emission, not environment misses or NEE leaves.
        float3 emitted = current.hit ? (medium.slots.x == 0u ? current.emission : 0.0f) : sample_sky(dir);
        float endpoint_nee_pdf = 0.0f;
        if (current.pooled_emitter)
        {
            EmissiveTriangle emitter;
            if (restir_hit_emitter_triangle(current.geometry, emitter))
                endpoint_nee_pdf = restir_emitter_source_pdf(emitter, ray.Origin, previous.hit_normal, current.hit_position, depth - 1u);
        }
        // Sky NEE has no support on surface emitters. An unpooled emissive
        // hit is sampled only by the BSDF and must keep its full contribution.
        float endpoint_mis = at_camera_hit ? 1.0f : current.pooled_emitter
            ? restir_pooled_endpoint_mis(depth, RESTIR_ENDPOINT_BSDF, endpoint_nee_pdf, incoming_pdf)
            : (current.hit ? 1.0f : restir_environment_endpoint_mis(depth, RESTIR_ENDPOINT_BSDF, previous.hit_normal, dir, incoming_pdf));
        if (!incoming_nee_supported) endpoint_mis = 1.0f;
        reference_radiance += reference_throughput * emitted * endpoint_mis * roulette_weight;
        PathSample leaf = connection;
        float inverse_density = connection_density;
        // A terminal emitter has no outgoing BRDF. Its normal describes the
        // actual surface for the connection footprint and solid-angle Jacobian,
        // not its normal map. Use the same normal when selecting and shifting
        // this endpoint so the reconnection domain remains reversible.
        PathSurface endpoint = current;
        endpoint.hit_normal = current.geometric_normal;
        if (has_reconnection(connection))
        {
            leaf.rc_L_post = suffix * emitted * (depth == connection.rc_length + 1u ? 1.0f : endpoint_mis);
        }
        else if (!at_camera_hit && !incoming_delta && restir_prefix_connection_allowed(previous, endpoint, incoming_pdf, RESTIR_RC_EMITTER_PDF, threshold, incoming_transmission, incoming_component))
        {
            leaf = restir_connection_descriptor(previous, endpoint, dir, depth, replay_seed, incoming_transmission, incoming_component, incoming_delta);
            leaf.flags |= PATH_FLAG_RC_EMIT;
            leaf.rc_L_nee = emitted;
            leaf.F = throughput * incoming_joint_pdf * emitted * endpoint_mis;
            inverse_density = 1.0f / incoming_joint_pdf;
        }
        else
        {
            // No connection: the entire leaf is parameterized by random numbers.
            leaf = (PathSample)0;
            leaf.seed_path = replay_seed;
            leaf.rc_pos = first_hit_position;
            leaf.rc_normal = camera_hit.hit_normal;
            leaf.rc_outgoing_dir = camera_hit.hit_normal;
            if (depth == 2u && !current.hit) leaf.flags = PATH_FLAG_SKY;
            leaf.F = throughput * emitted * endpoint_mis;
            inverse_density = 1.0f;
        }
        leaf.endpoint_pooled = current.pooled_emitter;
        leaf.endpoint_environment = !current.hit;
        leaf.endpoint_geometry = current.geometry;
        leaf.rc_nee_pdf = endpoint_nee_pdf;
        leaf.path_length = depth;
        leaf.endpoint_light = RESTIR_ENDPOINT_BSDF;
        if (has_reconnection(connection))
            // PathRISState retains pathContribution * sourcePdf. Re-evaluating
            // the RC BSDF loses discrete throughput and the sampled medium state.
            leaf.F = throughput * emitted * endpoint_mis * connection_source_pdf;
        restir_stream_leaf(selected, weight_sum, leaf, inverse_density * roulette_weight, selection_seed, replay, requested);
        if ((replay && requested.path_length == depth && requested.endpoint_light == RESTIR_ENDPOINT_BSDF) || !current.hit)
            break;
        if (depth == RESTIR_MAX_PATH_LENGTH)
            break;

        // A bounded pool admits direct light independently of the global
        // ocean. Only the open water column uses sea-level attenuation.
        uint medium_index = restir_medium_material(medium.slots.x);
        bool water_medium = false;
        bool ocean_medium = false;
        if (medium_index != RESTIR_NO_MEDIUM)
        {
            MaterialParameters water = material_parameters[medium_index];
            ocean_medium = buffer_frame.ocean_enabled > 0.5f && material_is_open_water(water);
            water_medium = ocean_medium || ((water.flags & (1u << 13u)) != 0u && water.thickness > 0.0f);
        }
        RestirLightSample light = sample_direct_lighting_at_vertex(current, -dir, seed,
            replay, depth, dielectric, eta, medium.slots.x == 0u || water_medium, restir_surface_transmission_tint(current), incoming_delta && depth <= 3u);
        float3 ocean_sun_attenuation = 1.0f;
        if (ocean_medium && light.direction.y > 0.0f)
        {
            float submerged_depth = max(buffer_frame.ocean_sea_level - current.hit_position.y, 0.0f);
            float underwater;
            float transmission = ocean_entry_transmission(light.direction.y, underwater);
            ocean_sun_attenuation = transmission * exp(-get_ocean_extinction() * (submerged_depth / underwater));
            light.radiance_sum *= ocean_sun_attenuation;
            light.incident *= ocean_sun_attenuation;
            light.endpoint_radiance *= ocean_sun_attenuation;
        }
        if (!pass_through)
            reference_radiance += reference_throughput * light.radiance_sum * roulette_weight;
        float light_bsdf_pdf;
        float3 light_f = restir_surface_evaluate(current, -dir, light.direction, light_bsdf_pdf, 1.0f, dielectric, eta, restir_surface_transmission_tint(current));
        float light_mis = 1.0f;
        if (light.light_index == RESTIR_ENDPOINT_EMTRI)
        {
            light_mis = restir_pooled_endpoint_mis(depth + 1u, light.light_index, light.endpoint_pdf, light_bsdf_pdf);
        }
        else if (light.endpoint_area > 0.0f)
        {
            light_mis = restir_area_endpoint_mis(depth + 1u, true, light.endpoint_pdf, light_bsdf_pdf);
        }
        else
        {
            light_mis = restir_rc_endpoint_mis(3u, depth + 1u, light.light_index, light.light_index == RESTIR_ENDPOINT_SKY,
                current.hit_normal, light.direction, light_bsdf_pdf);
        }
        leaf = connection;
        inverse_density = connection_density;
        if (has_reconnection(connection))
        {
            leaf.rc_L_post = suffix * light_f * light.incident * light_mis;
        }
        else if (!at_camera_hit && !incoming_delta && restir_prefix_connection_allowed(previous, current, incoming_pdf, light_bsdf_pdf, threshold, incoming_transmission, incoming_component))
        {
            leaf = restir_connection_descriptor(previous, current, dir, depth, replay_seed, incoming_transmission, incoming_component, incoming_delta);
            leaf.rc_outgoing_dir = light.direction;
            if (light.transmission) leaf.flags |= PATH_FLAG_TRANSMISSION_AFTER_RC;
            leaf.rc_L_post = light.incident;
            leaf.F = throughput * incoming_joint_pdf * light_f * light.incident * light_mis;
            inverse_density = 1.0f / incoming_joint_pdf;
        }
        else
        {
            // Section 6.2.3: force connection to the sampled NEE endpoint.
            leaf = restir_light_endpoint_descriptor(light, restir_light_sample_origin(light, current.hit_position, current.geometric_normal), depth, replay_seed);
            leaf.F = light.endpoint_valid ? throughput * light_f * light.endpoint_radiance * light.transmittance * light_mis : 0.0f;
            inverse_density = restir_pdf_valid(light.endpoint_pdf) ? 1.0f / light.endpoint_pdf : 0.0f;
        }
        leaf.endpoint_pooled = light.light_index == RESTIR_ENDPOINT_EMTRI;
        leaf.endpoint_environment = light.light_index == RESTIR_ENDPOINT_SKY;
        leaf.endpoint_geometry = light.endpoint_dirac || light.endpoint_area > 0.0f ? light.endpoint_identity : uint2(light.emitter_triangle, 0u);
        leaf.rc_nee_pdf = light.endpoint_pdf;
        leaf.path_length = depth + 1u;
        leaf.endpoint_light = light.light_index;
        // Forced NEE reconnection already has the endpoint's persistent type
        // tag. Only continuing surface paths need the suffix proposal index.
        if (!is_nee_sample(leaf))
            leaf.endpoint_emtri_draw = light.emtri_draw;
        if (has_reconnection(connection))
            leaf.F = throughput * light_f * light.incident * light_mis * connection_source_pdf;
        if (pass_through) leaf.F = 0.0f;
        restir_stream_leaf(selected, weight_sum, leaf, inverse_density * roulette_weight * light.initial_weight,
            selection_seed, replay, requested);

        if (depth + 1u > 3u + RESTIR_RR_START)
        {
            float rr = random_float(seed);
            if (!replay && rr >= RESTIR_RR_CONTINUATION) break;
            if (!replay) roulette_weight /= RESTIR_RR_CONTINUATION;
        }
        RestirSurfaceSample scatter = restir_sample_scatter(current, -dir, seed, medium, pass_through, at_camera_hit ? forced_primary_dielectric_branch : -1);
        if (!scatter.valid)
            break;
        // The ocean surface is not in the TLAS, so a wave slope reflecting below the horizon would hit the seabed instead of sky.
        if (at_camera_hit && !scatter.transmission && buffer_frame.ocean_enabled > 0.5f &&
            current.material_index != 0xffffffffu && material_is_open_water(material_parameters[current.material_index]))
        {
            scatter.direction.y = max(abs(scatter.direction.y), 0.01f);
            scatter.direction = normalize(scatter.direction);
        }
        float3 outgoing = scatter.direction;
        float outgoing_pdf = restir_path_sample_pdf(scatter);
        if (has_reconnection(connection))
            suffix *= scatter.weight;
        else if (!at_camera_hit && !incoming_delta && restir_prefix_connection_allowed(previous, current, incoming_pdf, outgoing_pdf, threshold, incoming_transmission, incoming_component))
        {
            connection = restir_connection_descriptor(previous, current, dir, depth, replay_seed, incoming_transmission, incoming_component, incoming_delta);
            connection.rc_nee_reflection_disabled = medium.slots.x != 0u;
            connection.rc_outgoing_dir = outgoing;
            connection.rc_after_specular = scatter.component == 2u;
            connection.rc_after_delta = scatter.delta;
            if (scatter.transmission) connection.flags |= PATH_FLAG_TRANSMISSION_AFTER_RC;
            connection_source_pdf = incoming_joint_pdf * restir_path_sample_joint_pdf(scatter);
            connection_density = 1.0f / connection_source_pdf;
            suffix = 1.0f;
        }
        throughput *= scatter.weight;
        reference_throughput *= scatter.weight;
        incoming_nee_supported = !scatter.delta && (medium.slots.x == 0u || scatter.transmission);
        if (!pass_through)
            restir_surface_cross_medium(medium, current, scatter);
        previous = current;
        dir = outgoing;
        incoming_pdf = outgoing_pdf;
        incoming_joint_pdf = restir_path_sample_joint_pdf(scatter);
        incoming_component = scatter.component;
        incoming_transmission = scatter.transmission;
        incoming_delta = scatter.delta;
    }
    selected.first_hit_distance = first_hit_distance;
    float target = target_scalar(selected.F);
    selected.initial_weight = !replay && target > 0.0f ? weight_sum / target : 1.0f;
    return selected;
}

// The raster primary also exists for displaced water and thin surfaces absent
// from the TLAS. Replay its camera edge exactly, then trace the remaining path.
PathSurface restir_camera_primary(float3 pos, float3 normal, float3 geometric_normal,
    float3 view, float3 albedo, float roughness, float metallic)
{
    uint material_index = restir_primary_bsdf_index;
    PathSurface surface = (PathSurface)0;
    surface.hit = true;
    surface.hit_position = pos;
    surface.front_facing = dot(geometric_normal, view) >= 0.0f;
    surface.geometric_normal = surface.front_facing ? geometric_normal : -geometric_normal;
    surface.hit_normal = dot(normal, view) >= 0.0f ? normal : -normal;
    surface.albedo = albedo;
    surface.roughness = roughness;
    surface.metallic = metallic;
    if (material_index == 0xffffffffu)
        return surface;
    MaterialParameters mat = material_parameters[material_index];
    surface.material_index = material_index;
    surface.layered = restir_layered(mat);
    surface.material_alpha = restir_primary_alpha;
    surface.alpha_blend = mat.alpha_blend;
    surface.ior = max(mat.ior, 1.0001f);
    surface.thin_walled = mat.is_thin_walled();
    surface.absorption = mat.absorption;
    surface.thickness = mat.thickness;
    if ((mat.flags & (1u << 13u)) != 0u)
    {
        surface.material_alpha = min(surface.material_alpha, 0.99999f);
        surface.ior = 1.333f;
        surface.alpha_blend = 0.0f;
        surface.thin_walled = false;
    }

    return surface;
}

// Exact primary specular RGB fraction for a path sample at the current pixel.
// Keeps diffuse and specular lobes cleanly separated for dual-lobe NRD denoising
// while conserving total radiance (diff + spec == total) without extra ray traces.
float3 restir_sample_specular_fraction(PathSample s, float3 pos, float3 normal,
    float3 geometric_normal, float3 view, float3 albedo, float roughness, float metallic)
{
    if (s.path_length == 0u)
    {
        return 0.0f;
    }

    PathSurface primary = restir_camera_primary(pos, normal, geometric_normal, view, albedo, roughness, metallic);
    if (restir_surface_is_dielectric(primary))
    {
        return 1.0f;
    }

    if (has_reconnection(s) && s.rc_length == 2u)
    {
        if (!is_nee_sample(s))
        {
            return s.rc_before_specular ? 1.0f : 0.0f;
        }

        float3 dir;
        if (is_sky_sample(s))
        {
            dir = s.rc_pos;
        }
        else
        {
            float3 delta = s.rc_pos - restir_reconnection_ray_origin(s, pos, geometric_normal);
            float dist_sq = dot(delta, delta);
            if (!(dist_sq > 0.0f))
            {
                return 0.0f;
            }
            dir = delta * rsqrt(dist_sq);
        }

        float unused_pdf;
        float3 f_diff = 0.0f;
        float3 f_spec = 0.0f;
        [loop] for (uint component = 1u; component <= 2u; ++component)
        {
            f_diff = f_spec;
            f_spec = restir_surface_evaluate(primary, view, dir, unused_pdf, 1.0f, false, 1.0f, 1.0f, component);
        }
        float3 total = f_diff + f_spec;
        return float3(
            total.x > 0.0f ? saturate(f_spec.x / total.x) : 0.0f,
            total.y > 0.0f ? saturate(f_spec.y / total.y) : 0.0f,
            total.z > 0.0f ? saturate(f_spec.z / total.z) : 0.0f
        );
    }

    // Prefix replay (rc_length > 2) or complete random replay (!has_reconnection):
    // recover the exact primary scatter component from seed_path without tracing.
    uint seed = s.seed_path;
    bool pass_through = restir_sample_coverage(primary, seed);
    random_float(seed); // primary NEE tile offset
    if (pass_through)
    {
        return 1.0f;
    }
    float xi_x = random_float(seed);
    float p_spec, coat_share, coat_alpha;
    restir_layered_clearcoat_params(primary, dot(primary.hit_normal, view), 1.0f, p_spec, coat_share, coat_alpha);
    return xi_x < 1.0f - p_spec ? 0.0f : 1.0f;
}

// FetchDenoiserData / TraceDenoiserReplayPath: the guide belongs to the selected
// reservoir path after reuse. Non-specular primary events supply zero distance.
float restir_denoiser_hit_distance(Reservoir reservoir, float3 position, float3 normal,
    float3 geometric_normal, float3 view, float3 albedo, float roughness, float metallic)
{
    if (!(reservoir.W > 0.0f)) return 0.0f;
    PathSurface surface = restir_camera_primary(position, normal, geometric_normal, view, albedo, roughness, metallic);
    float linear_roughness = restir_surface_is_dielectric(surface) ? sqrt(restir_dielectric_alpha(roughness))
        : sqrt(ggx_alpha_from_roughness(roughness));
    if (surface.layered)
    {
        MaterialParameters mat = material_parameters[surface.material_index];
        if (mat.clearcoat > 0.0f)
        {
            linear_roughness = min(linear_roughness, sqrt(max(mat.clearcoat_roughness, 0.004f)));
        }
    }
    // Reference PathTracerParams::specularRoughnessThreshold defaults to 0.25.
    // Its direct-reconnection branch accepts any sampled lobe on a smooth surface.
    if (reservoir.sample.rc_length == 2u)
    {
        if (linear_roughness >= 0.25f) return 0.0f;
        if (is_nee_sample(reservoir.sample))
        {
            float3 sf = restir_sample_specular_fraction(reservoir.sample, position, normal, geometric_normal, view, albedo, roughness, metallic);
            if (max(sf.x, max(sf.y, sf.z)) < 0.15f)
            {
                return 0.0f;
            }
        }
        return is_sky_sample(reservoir.sample) ? FLT_MAX_16U : length(reservoir.sample.rc_pos - position);
    }
    if (linear_roughness > 0.25f) return 0.0f;
    uint seed = reservoir.sample.seed_path;
    bool pass_through = restir_sample_coverage(surface, seed);
    random_float(seed); // primary NEE tile offset
    RestirSurfaceSample scatter = restir_sample_scatter(surface, view, seed, (RestirMediumState)0, pass_through);
    if (!scatter.valid || scatter.component != 2u) return 0.0f;
    RayDesc ray;
    ray.Origin = restir_ray_origin(position, surface.geometric_normal, scatter.transmission);
    ray.Direction = scatter.direction;
    ray.TMin = RESTIR_RAY_T_MIN;
    ray.TMax = RESTIR_RAY_T_MAX;
    float distance;
    restir_trace_hit(ray, distance);
    return distance >= 0.0f ? distance : FLT_MAX_16U;
}

// Replay just the prefix, reconnect the stored suffix, and require the first
// admissible connection to remain at the same index in both domains.
ShiftResult restir_shift_prefix(PathSample src, float3 pos, float3 normal, float3 view,
    float3 albedo, float roughness, float metallic, float3 camera_position, float3 primary_geometric_normal)
{
    ShiftResult result = (ShiftResult)0;
    result.sample = src;
    PathSurface vertices[RESTIR_MAX_PATH_LENGTH + 1u];
    float3 directions[RESTIR_MAX_PATH_LENGTH + 1u];
    float pdfs[RESTIR_MAX_PATH_LENGTH + 1u];
    uint components[RESTIR_MAX_PATH_LENGTH + 1u];
    uint delta_events = 0u;
    uint transmission_events = 0u;
    float vertex_eta[RESTIR_MAX_PATH_LENGTH + 1u];
    RestirMediumState medium = (RestirMediumState)0;
    vertices[1] = restir_camera_primary(pos, normal, primary_geometric_normal, view, albedo, roughness, metallic);
    directions[0] = -view;
    uint seed = src.seed_path;
    float3 prefix = 1.0f;
    [loop] for (uint i = 1u; i + 1u < src.rc_length; ++i)
    {
        PathSurface v = vertices[i];
        float3 incoming = i == 1u ? view : -directions[i - 1u];
        bool dielectric = restir_surface_is_dielectric(v);
        float eta = dielectric ? restir_surface_eta(v, medium) : 1.0f;
        vertex_eta[i] = eta;
        bool pass_through = restir_sample_coverage(v, seed);
        // Advance the same NEE and roulette dimensions as the initial path.
        sample_direct_lighting_at_vertex(v, incoming, seed, true, i, dielectric, eta, medium.slots.x == 0u, restir_surface_transmission_tint(v));
        if (i + 1u > 3u + RESTIR_RR_START)
            random_float(seed);
        RestirSurfaceSample scatter = restir_sample_scatter(v, incoming, seed, medium, pass_through);
        if (!scatter.valid)
            return result;
        float3 direction = scatter.direction;
        directions[i] = direction;
        pdfs[i] = restir_path_sample_pdf(scatter);
        components[i] = scatter.component;
        if (scatter.delta) delta_events |= 1u << i;
        if (scatter.transmission) transmission_events |= 1u << i;
        prefix *= scatter.weight;
        RayDesc ray;
        ray.Origin = restir_ray_origin(v.hit_position, v.geometric_normal, scatter.transmission);
        ray.Direction = direction;
        ray.TMin = RESTIR_RAY_T_MIN;
        ray.TMax = RESTIR_RAY_T_MAX;
        if (!pass_through) restir_surface_cross_medium(medium, v, scatter);
        vertices[i + 1u] = restir_trace_surface(ray);
        if (!vertices[i + 1u].hit)
            return result;
        prefix *= restir_medium_transmittance(medium, vertices[i + 1u].hit_distance);
    }
    uint k = src.rc_length;
    PathSurface previous = vertices[k - 1u];
    // A null coverage event carries no light-connection lobe.
    if (restir_sample_coverage(previous, seed)) return result;
    bool previous_dielectric = restir_surface_is_dielectric(previous);
    vertex_eta[k - 1u] = previous_dielectric ? restir_surface_eta(previous, medium) : 1.0f;
    float3 connection_origin = restir_reconnection_ray_origin(src, previous.hit_position, previous.geometric_normal);
    if (!restir_reconstruct_rc(src, connection_origin)) return result;
    result.sample = src;
    if (is_dirac_light_sample(src))
    {
        uint light_index;
        if (!restir_resolve_dirac_light(src, light_index))
            return result;
        src.endpoint_light = light_index;
        src.rc_pos = light_parameters[light_index].position;
        result.sample = src;
    }
    float3 delta = src.rc_pos - connection_origin;
    if (!is_sky_sample(src) && !restir_connection_distance_valid(dot(delta, delta)))
        return result;
    float3 direction = is_sky_sample(src) ? src.rc_pos : normalize(delta);
    bool connection_transmission = (src.flags & PATH_FLAG_TRANSMISSION_BEFORE_RC) != 0u;
    float connection_cos = dot(previous.hit_normal, direction);
    if (connection_transmission ? connection_cos >= 0.0f : connection_cos <= 0.0f)
        return result;
    bool connection_nee_supported = medium.slots.x == 0u || connection_transmission;
    RestirSurfaceSample connection_event = (RestirSurfaceSample)0;
    connection_event.transmission = connection_transmission;
    restir_surface_cross_medium(medium, previous, connection_event);
    src.rc_nee_reflection_disabled = medium.slots.x != 0u;
    result.sample.rc_nee_reflection_disabled = src.rc_nee_reflection_disabled;
    directions[k - 1u] = direction;
    float connect_pdf;
    float3 connect_f = restir_surface_evaluate(previous, -directions[k - 2u], direction, connect_pdf, 1.0f,
        previous_dielectric, vertex_eta[k - 1u], restir_surface_transmission_tint(previous), restir_component_before_rc(src));
    float threshold = RESTIR_RC_FOOTPRINT_C * restir_primary_footprint_sq(pos, primary_geometric_normal, camera_position);
    [loop] for (uint j = 2u; j < k; ++j)
    {
        PathSurface v = vertices[j];
        float pdf_out;
        // Re-evaluating a sampled delta event yields zero continuous density,
        // which would incorrectly admit an earlier reconnection during replay.
        if ((delta_events & (1u << j)) != 0u)
            pdf_out = pdfs[j];
        else
            restir_surface_evaluate(v, -directions[j - 1u], directions[j], pdf_out, 1.0f,
                restir_surface_is_dielectric(v), vertex_eta[j], restir_surface_transmission_tint(v));
        if ((delta_events & (1u << (j - 1u))) == 0u && restir_prefix_connection_allowed(vertices[j - 1u], v, pdfs[j - 1u], pdf_out, threshold,
            (transmission_events & (1u << (j - 1u))) != 0u, components[j - 1u]))
            return result;
    }
    PathSurface rc = (PathSurface)0;
    rc.hit = !is_sky_sample(src);
    rc.hit_position = src.rc_pos;
    rc.hit_normal = src.rc_normal;
    rc.geometric_normal = src.rc_geometric_normal;
    float pdf_out = is_rc_emissive(src) ? RESTIR_RC_EMITTER_PDF : 0.0f;
    if (k < src.path_length)
        restir_rc_bsdf_evaluate(src, -direction, src.rc_outgoing_dir, pdf_out);
    if (!is_nee_sample(src) && !restir_prefix_connection_allowed(previous, rc, connect_pdf, pdf_out, threshold, connection_transmission, restir_component_before_rc(src)))
        return result;
    if (!is_sky_sample(src) && !is_dirac_light_sample(src) && dot(src.rc_normal, -direction) <= 0.0f)
        return result;
    float geometry = is_sky_sample(src) || is_dirac_light_sample(src) ? 1.0f : abs(dot(rc.geometric_normal, -direction)) / dot(delta, delta);
    geometry *= restir_endpoint_area_measure(src);
    if (geometry <= 0.0f || src.rc_pdf <= 0.0f)
        return result;
    PathSample connection = src;
    connection.rc_length = 2u; // test the actual connecting edge, not primary-to-RC
    float3 edge_visibility = k > 2u ? trace_shift_transmittance(connection, previous.hit_position, previous.geometric_normal) : 1.0f;
    if (!any(edge_visibility > 0.0f))
        return result;
    float mis = 1.0f;
    if (k == src.path_length)
    {
        if (is_area_light_sample(src))
        {
            mis = restir_area_endpoint_mis(src.path_length, true,
                restir_analytic_area_source_pdf(src.endpoint_light, connection_origin, src.rc_pos, direction, src.path_length - 1u), connect_pdf);
        }
        else
        {
            mis = src.endpoint_pooled
                ? restir_pooled_endpoint_mis(src.path_length, src.endpoint_light,
                    restir_terminal_emitter_pdf(src, connection_origin, previous.hit_normal), connect_pdf)
                : restir_rc_endpoint_mis(3u, src.path_length, src.endpoint_light, src.endpoint_environment,
                    previous.hit_normal, direction, connect_pdf);
        }
    }
    if (k == src.path_length && !connection_nee_supported) mis = 1.0f;
    float3 radiance = rc_outgoing_radiance(src, direction);
    if (is_dirac_light_sample(src))
    {
        uint light_index;
        if (!restir_resolve_dirac_light(src, light_index) || !restir_dirac_light_radiance(light_index, connection_origin, radiance))
            return result;
        result.sample.rc_L_nee = radiance;
    }
    // The reference applies medium absorption at traced surface hits, not to NEE visibility segments.
    float3 connection_transmittance = is_sky_sample(src) || is_nee_sample(src) ? 1.0f : restir_medium_transmittance(medium, length(delta));
    result.f_dst = prefix * connect_f * radiance * mis * connection_transmittance * edge_visibility;
    result.jacobian = geometry / src.rc_pdf;
    result.sample.rc_pdf = geometry;
    result.sample.F = result.f_dst;
    result.ok = all(isfinite(result.f_dst)) && isfinite(result.jacobian) && result.jacobian > 0.0f;
    return result;
}

// Replay the complete random-number sample only in the no-reconnection domain.
// Both sides must remain in that domain; otherwise the two mappings overlap.
// Keep the selected leaf fixed. Initial RIS and roulette weights stay in the
// reservoir weight; rerunning either selection would change the shift domain.
ShiftResult try_random_replay_shift(PathSample src, float3 src_pos, float3 dst_pos,
    float3 dst_normal, float3 dst_view, float3 dst_albedo, float roughness, float metallic, float3 src_view,
    float3 camera_position, float3 dst_geometric_normal)
{
    ShiftResult result = (ShiftResult)0;
    result.sample = src;
    uint seed = src.seed_path;
    PathSurface surface = restir_camera_primary(dst_pos, dst_normal, dst_geometric_normal, dst_view, dst_albedo, roughness, metallic);
    float3 unused_reference;
    PathSample replayed = trace_path_from_primary(surface, dst_view, camera_position, src.seed_path, seed, unused_reference, true, src);
    if (has_reconnection(replayed) || replayed.path_length != src.path_length || replayed.endpoint_light != src.endpoint_light)
        return result;
    result.sample = replayed;
    result.f_dst = replayed.F;
    result.jacobian = 1.0f; // both complete paths use the same random-number coordinates
    result.ok = all(isfinite(result.f_dst));
    return result;
}
#endif
