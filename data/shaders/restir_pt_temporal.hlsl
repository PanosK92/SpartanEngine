/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================
#include "common.hlsl"
#include "restir_reservoir.hlsl"
//==============================

Texture2D<uint2> tex_normal_previous : register(t87);
Texture2D<float4> restir_primary_hit_previous : register(t94);
Texture2D<float4> restir_primary_surface_previous : register(t95);
// current tlas slot of every instance the history was written against, see UpdateAccelerationStructures
StructuredBuffer<uint> restir_instance_remap : register(t96);
// current emissive pool index of every pool triangle the history was written against, see BuildEmissiveTriangleNeePool
StructuredBuffer<uint> restir_pool_remap : register(t97);

// the history caches tlas slots, streaming and culling compact the instance list under it, false when the instance left the tlas
bool restir_remap_history_instance(inout uint slot)
{
    uint remap_count = pass_uint(pass_restir_temporal::instance_remap_count);
    if (remap_count == 0u)
        return true;
    if (slot >= remap_count)
        return false;
    slot = restir_instance_remap[slot];
    return slot != 0xffffffffu;
}

// the same for emissive pool indices, emitters entering or leaving the pool shift the triangles behind them
bool restir_remap_history_pool_index(inout uint index)
{
    uint remap_count = pass_uint(pass_restir_temporal::pool_remap_count);
    if (remap_count == 0u)
        return true;
    if (index >= remap_count)
        return false;
    index = restir_pool_remap[index];
    return index != 0xffffffffu;
}

// moves the reconnection vertex of a packed history sample to the current tlas slots or pool order, false when it is gone
bool restir_remap_history_endpoint(inout float4 tex0, float4 tex3)
{
    PathSample s = (PathSample)0;
    unpack_path_info(asuint(tex3.y), s);
    if (!is_triangle_reconnection(s))
        return true;
    bool pool_hit = s.endpoint_light == RESTIR_ENDPOINT_EMTRI && (s.flags & PATH_FLAG_NEE) != 0u;
    uint index = asuint(tex0.x);
    bool alive = pool_hit ? restir_remap_history_pool_index(index) : restir_remap_history_instance(index);
    if (alive)
        tex0.x = asfloat(index);
    return alive;
}

// Nearest reprojection must use the positions at which paths were traced.
// Snapping reduced-resolution samples to G-buffer centers shifts their grid
// (and makes it nonuniform at noninteger ratios).
int2 restir_history_pixel(float2 uv, uint2 sample_size)
{
    uint2 guide_size;
    tex_depth.GetDimensions(guide_size.x, guide_size.y);
    float2 position = uv * float2(guide_size);
    int2 lower = int2(floor(uv * float2(sample_size) - 0.5f));
    float2 lower_center = restir_guide_center(lower, sample_size, guide_size);
    lower -= int2(position.x < lower_center.x ? 1 : 0,
                  position.y < lower_center.y ? 1 : 0);
    lower_center = restir_guide_center(lower, sample_size, guide_size);
    float2 upper_center = restir_guide_center(lower + 1, sample_size, guide_size);
    float2 midpoint = 0.5f * (lower_center + upper_center);
    return lower + int2(position.x >= midpoint.x ? 1 : 0,
                        position.y >= midpoint.y ? 1 : 0);
}

float2 reproject_to_previous_frame(float2 current_uv, bool reverse_motion = false)
{
    float2 velocity_ndc = tex_velocity.SampleLevel(GET_SAMPLER(sampler_point_clamp), current_uv, 0).xy;
    float2 velocity_uv  = velocity_ndc * float2(0.5f, -0.5f);
    // ReSTIR temporal reuse performs nearest-texel lookup on the reservoir grid.
    // Adding sub-pixel TAA jitter deltas makes stationary pixels hop across
    // neighboring texels at full resolution; use unjittered motion directly.
    float2 previous_scale = get_render_uv_scale_previous();
    return current_uv * (previous_scale / get_render_uv_scale()) +
        (reverse_motion ? velocity_uv : -velocity_uv) * previous_scale;
}

// Zeng et al. (2021), Eq. 6, used by Lin 2026 section 6.4:
// y is the old occluder's pixel, z is that triangle's CURRENT projected position.
// Retained hit identity provides z even when the occluder has left the screen.
bool find_dual_history_uv(float2 current_uv, float2 previous_uv, float3 current_position, out float2 dual_uv)
{
    dual_uv = previous_uv;
    uint width, height;
    restir_primary_hit_previous.GetDimensions(width, height);
    float2 size = float2(width, height);
    float2 uv_scale = get_render_uv_scale();
    float2 previous_scale = get_render_uv_scale_previous();
    if (!all(isfinite(previous_uv)) || any(previous_uv < 0.0f) || any(previous_uv >= previous_scale))
        return false;
    int2 previous_pixel = restir_history_pixel(previous_uv, uint2(width, height));
    if (any(previous_pixel < 0) || any(previous_pixel >= int2(floor(size * previous_scale))))
        return false;
    float4 stored_hit = restir_primary_hit_previous[previous_pixel];
    if (asuint(stored_hit.x) == 0u)
        return false;
    // Match the reference's isReprojectedToOccluder: measure both world-space
    // points from the current camera. The old primary position is independent
    // of the selected lighting path; every reuse pass re-stamps it at its pixel.
    float current_distance = length(current_position - get_camera_position());
    float occluder_distance = length(restir_primary_surface_previous[previous_pixel].xyz - get_camera_position());
    if (!isfinite(current_distance) || !isfinite(occluder_distance) ||
        current_distance - occluder_distance <= 0.1f * current_distance)
        return false;

    uint3 hit = asuint(stored_hit.xyz);
    hit.x -= 1u;
    if (!restir_remap_history_instance(hit.x))
        return false;
    GeometryInfo geometry = geometry_infos[hit.x];
    uint index_base = geometry.index_offset + hit.y * 3u;
    float3 bary = unpack_hit_barycentrics(hit.z);
    float3 p0 = load_pulled_vertex(geometry.vertex_offset + geometry_indices[index_base]).position;
    float3 p1 = load_pulled_vertex(geometry.vertex_offset + geometry_indices[index_base + 1u]).position;
    float3 p2 = load_pulled_vertex(geometry.vertex_offset + geometry_indices[index_base + 2u]).position;
    float3 local_position = p0 * bary.x + p1 * bary.y + p2 * bary.z;
    float3x3 transform = float3x3(geometry.object_to_world_0.xyz,
        geometry.object_to_world_1.xyz, geometry.object_to_world_2.xyz);
    float3 position = mul(local_position, transform) + float3(geometry.object_to_world_0.w,
        geometry.object_to_world_1.w, geometry.object_to_world_2.w);
    float4 clip = mul(float4(position, 1.0f), get_view_projection());
    if (!all(isfinite(clip)) || clip.w <= 0.0f)
        return false;
    float2 occluder_uv = (clip.xy / clip.w * float2(0.5f, -0.5f) + 0.5f) * uv_scale;
    float2 source_uv = restir_primary_uv(uint2(previous_pixel), uint2(size));
    float2 to_history = previous_scale / uv_scale;
    dual_uv = current_uv * to_history + source_uv - occluder_uv * to_history;
    // Select the occlusion correspondence even outside the history rectangle.
    // The reservoir bounds check must reject it, not fall back to the occluder.
    return all(isfinite(dual_uv));
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 dispatch_id : SV_DispatchThreadID)
{
    uint2 pixel = dispatch_id.xy;
    uint resolution_x, resolution_y;
    tex_uav.GetDimensions(resolution_x, resolution_y);
    float2 resolution = float2(resolution_x, resolution_y);

    if (pixel.x >= resolution_x || pixel.y >= resolution_y)
        return;

    // Use the same full-resolution texel centre as the primary position and
    // motion vector. The low-resolution cell centre can differ by half a pixel.
    float2 uv = restir_primary_uv(pixel, uint2(resolution));

    float depth = all(pixel < uint2(resolution * get_render_uv_scale()))
        ? tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r : 0.0f;
    if (depth <= 0.0f)
        return;

    float3 pos_ws    = restir_primary_position(uv);
    float3 normal_ws = get_normal(uv);
    float3 geometric_normal_ws = get_geometric_normal(uv);
    float3 view_dir  = normalize(get_camera_position() - pos_ws);
    float4 material  = get_material(uv);
    float3 albedo    = saturate(tex_albedo.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).rgb);
    float  roughness = max(material.r, 0.04f);
    float  metallic  = material.g;

    restir_load_primary_material(uv);
    if (restir_is_smooth_dielectric_primary(restir_camera_primary(pos_ws, normal_ws, geometric_normal_ws, view_dir, albedo, roughness, metallic)))
    {
        float4 e0, e1, e2, e3;
        pack_reservoir(create_empty_reservoir(), e0, e1, e2, e3);
        tex_reservoir0[pixel] = e0;
        tex_reservoir1[pixel] = e1;
        tex_reservoir2[pixel] = e2;
        tex_reservoir3[pixel] = e3;
        return;
    }

    Reservoir current = unpack_reservoir(
        tex_reservoir0[pixel],
        tex_reservoir1[pixel],
        tex_reservoir2[pixel],
        tex_reservoir3[pixel],
        restir_primary_surface(uv),
        restir_primary_material(uv)
    );

    if (!is_reservoir_valid(current))
        current = create_empty_reservoir();

    uint seed = create_seed_for_pass(pixel, buffer_frame.frame, 1);

    // own domain target from the initial pass finalize, same pixel and frame so re-evaluating
    // would only reintroduce an evaluation path mismatch for replay carried samples
    float target_cur = max(current.target_pdf, 0.0f);

    Reservoir combined   = create_empty_reservoir();
    combined.weight_sum  = 0.0f;
    combined.M           = 0.0f;
    combined.sample      = current.sample;
    combined.target_pdf  = target_cur;

    float2 prev_uv     = reproject_to_previous_frame(uv);

    // where the history reservoir is read from, prev_uv unless the dual motion vector takes over
    float2 history_uv   = prev_uv;
    bool   have_history = all(isfinite(prev_uv));

    // Section 6.4: offer the dual-motion correspondence as a resampling technique.
    // Bidirectional shifts and visibility checks below validate the reused path.
    float2 uv_scale     = get_render_uv_scale_previous();
    bool prev_on_screen = all(prev_uv >= 0.0f) && all(prev_uv < uv_scale);
    // Select the occlusion correspondence before checking the chosen history.
    // An on-screen ordinary coordinate may still refer to the foreground.
    float2 dual_uv;
    bool alternate_valid;
    if (prev_on_screen)
    {
        alternate_valid = find_dual_history_uv(uv, prev_uv, pos_ws, dual_uv);
    }
    else
    {
        // The reference's disocclusion-motion pass reverses motion when
        // ordinary reprojection is outside the image. Reverse physical
        // motion only: both lookups still target the same jittered history.
        dual_uv = reproject_to_previous_frame(uv, true);
        alternate_valid = all(isfinite(dual_uv)) && all(dual_uv >= 0.0f) && all(dual_uv < uv_scale);
    }
    if (alternate_valid)
    {
        history_uv   = dual_uv;
        have_history = true;
    }

    bool have_temporal = false;
    PathSample temporal_shifted_sample = (PathSample)0;
    Reservoir temporal = create_empty_reservoir();
    float  target_temp          = 0.0f;
    float  jacobian_temp        = 0.0f;
    float  target_cur_at_temp   = 0.0f;
    float  jacobian_cur_at_temp = 0.0f;
    // rgb integrand of the shifted temporal sample, kept for vector shading weights, lin 2026 6.3
    float3 f_temp               = float3(0, 0, 0);

    if (have_history && all(history_uv >= 0.0f) && all(history_uv < uv_scale))
    {
        int2 prev_pixel = restir_history_pixel(history_uv, uint2(resolution));
        int2 resolution_active = int2(floor(resolution * get_render_uv_scale_previous()));
        bool in_bounds = all(prev_pixel >= 0) && all(prev_pixel < resolution_active);
        if (in_bounds)
        {
            // Duplication confidence belongs to the selected reservoir too.
            history_uv = (float2(prev_pixel) + 0.5f) / resolution;

            float4 history0 = tex_reservoir_prev0[prev_pixel];
            float4 history3 = tex_reservoir_prev3[prev_pixel];
            bool endpoint_alive = restir_remap_history_endpoint(history0, history3);
            temporal = unpack_reservoir(
                history0,
                tex_reservoir_prev1[prev_pixel],
                tex_reservoir_prev2[prev_pixel],
                history3,
                restir_primary_surface_previous[prev_pixel],
                asuint(restir_primary_hit_previous[prev_pixel].w)
            );

            // A valid zero-weight history is still a sampled technique. Dropping it based
            // on its draw biases the blend toward the histories that happened to find light.
            // Match TemporalPathRetrace / GenerateRetraceWorkload: a temporal
            // technique needs a valid prior primary hit, not a similar surface.
            // Normal/depth confidence rejection discards usable paths under
            // jitter and motion, especially when tracing a reduced guide grid.
            // Both shift directions below still evaluate transport and visibility.
            // a sample whose reconnection instance was streamed out or whose pool index went stale has no path to shift
            bool usable = asuint(restir_primary_hit_previous[prev_pixel].x) != 0u && endpoint_alive &&
                is_reservoir_valid(temporal) && temporal.M > 0.0f;

            if (usable)
            {
                uint instance = asuint(restir_primary_hit_previous[prev_pixel].x) - 1u;
                usable = restir_remap_history_instance(instance);
                if (usable)
                {
                    uint old_index = geometry_infos[instance].material_index;
                    MaterialParameters old_material = material_parameters[old_index];
                    bool old_interface = restir_layered(old_material) || old_material.color.a < 1.0f || (old_material.flags & (1u << 13u)) != 0u;
                    // Coverage of a blended pixel can change independently of the triangle.
                    if (old_interface || restir_primary_bsdf_index != 0xffffffffu)
                        usable = old_index == restir_primary_bsdf_index && old_material.alpha_blend <= 0.0f;
                }
            }

            if (usable)
            {
                have_temporal = true;
                // use the stored source primary g-buffer, correct even for moving objects
                float3 src_primary_pos = temporal.sample.src_pos;
                float3 src_normal_ws   = temporal.sample.src_normal;
                float2 source_guide_uv = restir_primary_uv(uint2(prev_pixel), uint2(resolution));
                float3 src_geometric_normal_ws = gbuffer_unpack_geometric_normal(tex_normal_previous[gbuffer_texel(source_guide_uv)]);
                float3 src_albedo      = temporal.sample.src_albedo;
                float  src_roughness   = max(temporal.sample.src_roughness, 0.04f);
                float  src_metallic    = temporal.sample.src_metallic;
                float3 src_view_dir    = normalize(buffer_frame.camera_position_previous - src_primary_pos);

                // Evaluate both MIS directions independently. Keep one copy of the
                // full reconnection and visibility code, even on long replay paths.
                [loop]
                for (uint direction = 0u; direction < 2u; ++direction)
                {
                    bool reverse = direction != 0u;
                    if ((reverse ? current.W : temporal.W) <= 0.0f)
                        continue;

                    PathSample source = temporal.sample;
                    if (reverse)
                        source = current.sample;
                    float3 dst_pos = reverse ? src_primary_pos : pos_ws;
                    float3 dst_geo = reverse ? src_geometric_normal_ws : geometric_normal_ws;
                    ShiftResult shift = try_reconnection_shift(
                        source,
                        reverse ? pos_ws : src_primary_pos,
                        dst_pos,
                        reverse ? src_normal_ws : normal_ws,
                        reverse ? src_view_dir : view_dir,
                        reverse ? src_albedo : albedo,
                        reverse ? src_roughness : roughness,
                        reverse ? src_metallic : metallic,
                        reverse ? view_dir : src_view_dir,
                        dst_geo,
                        reverse
                    );
                    if (!shift.ok)
                        continue;

                    shift.f_dst *= trace_shift_transmittance(shift.sample, dst_pos, dst_geo);
                    if (reverse)
                    {
                        target_cur_at_temp   = target_scalar(shift.f_dst);
                        jacobian_cur_at_temp = shift.jacobian;
                    }
                    else if (any(shift.f_dst > 0.0f))
                    {
                        target_temp   = target_scalar(shift.f_dst);
                        jacobian_temp = shift.jacobian;
                        f_temp        = shift.f_dst;
                        temporal_shifted_sample = shift.sample;
                        temporal_shifted_sample.F = f_temp;
                    }
                }
            }
        }
    }

    // cap temporal M so lighting changes are tracked, M is the c_i for the balance heuristic
    // the cap shrinks adaptively with the duplication score of the temporal neighbor, lin 2026 5,
    // correlated regions decay faster which trades a small bias for far fewer correlation blobs
    if (have_temporal)
    {
        float duplication = tex2.SampleLevel(GET_SAMPLER(sampler_point_clamp), history_uv, 0).r;
        float m_cap       = get_restir_m_cap_decorrelated(duplication);

        // a lighting change that kept the reservoirs, stale cached radiance halves every frame
        float history_m_cap = pass_float(pass_restir_temporal::history_m_cap);
        if (history_m_cap > 0.0f)
        {
            m_cap = min(m_cap, history_m_cap);
        }
        clamp_reservoir_M(temporal, m_cap);
    }

    // balance heuristic with confidence weights over the two techniques, lin 2022 5.2
    // each share evaluates one sample under both techniques' densities, own domain target in
    // the numerator, shifted target times the shift jacobian in the other denominator term
    // this is deliberately not the defensive pairwise form the spatial pass uses, defensive
    // weights floor the canonical at 0.5 which is the right trade against three sibling pixels
    // of equal confidence but ruinous here, it hands a fresh single frame estimate half the
    // image every frame no matter how deep the history is, so nothing ever settles, the plain
    // balance heuristic lets accumulated confidence reduce the canonical share
    float weight_cur = 0.0f;
    float weight_tmp = 0.0f;
    // kept in scope for the vector shading sum further down
    float m_cur      = 1.0f;
    float m_temp     = 0.0f;

    if (have_temporal)
    {
        // canonical sample x_c, own target vs the temporal technique's density at x_c
        float canon_denom = current.M * target_cur + temporal.M * target_cur_at_temp * jacobian_cur_at_temp;
        float canon_share = (canon_denom > 0.0f) ? (current.M * target_cur) / canon_denom : 1.0f;

        // temporal sample x_t, own domain target stored in the reservoir from last frame
        float target_temp_own = max(temporal.target_pdf, 0.0f);
        float temp_denom      = temporal.M * target_temp_own + current.M * target_temp * jacobian_temp;
        float temp_share      = (temp_denom > 0.0f) ? (temporal.M * target_temp_own) / temp_denom : 0.0f;

        m_cur  = canon_share;
        m_temp = temp_share;

        // gris streaming weights, w = m_i * p_hat * jacobian * W
        weight_cur = (target_cur > 0.0f) ? (m_cur  * target_cur  * current.W)                : 0.0f;
        weight_tmp = (target_temp > 0.0f) ? (m_temp * target_temp * jacobian_temp * temporal.W) : 0.0f;
        weight_tmp = max(weight_tmp, 0.0f);
    }
    else if (target_cur > 0.0f)
    {
        // no temporal candidate, canonical takes full mis mass
        weight_cur = target_cur * current.W;
    }

    weight_cur = restir_sanitize_resampling_weight(weight_cur);
    weight_tmp = restir_sanitize_resampling_weight(weight_tmp);
    combined.weight_sum = weight_cur;
    combined.M          = current.M;

    if (have_temporal)
    {
        combined.weight_sum += max(weight_tmp, 0.0f);
        combined.M          += temporal.M;

        if (combined.weight_sum > 0.0f && random_float(seed) * combined.weight_sum < weight_tmp)
        {
            combined.sample     = temporal_shifted_sample;
            combined.target_pdf = target_temp;
        }
    }

    // Confidence is summed here; only the temporal input is capped (paper section 2.2).

    // Every reused candidate was visibility-tested before RIS. The canonical
    // candidate was traced this frame. A second, post-selection rejection with
    // a canonical fallback would condition the estimator on the selected draw.

    // finalize, W = weight_sum / target, no /M since the m_i factors are already normalized
    // the selection time target is reused instead of a re-evaluation, for replay shifted
    // samples the two evaluation paths differ slightly and a mismatched divide skews W
    combined.W = restir_sanitize_resampling_weight(
        (combined.target_pdf > 0.0f) ? (combined.weight_sum / combined.target_pdf) : 0.0f);

    // re-stamp the source primary g-buffer, downstream shifts originate from the current pixel
    combined.sample.src_pos       = pos_ws;
    combined.sample.src_normal    = normal_ws;
    combined.sample.src_normal_roughness = (tex_normal[gbuffer_texel(uv)].x & 0x00ffffffu) |
        ((tex_material[gbuffer_texel(uv)] & 255u) << 24u);
    combined.sample.src_albedo    = albedo;
    combined.sample.src_roughness = roughness;
    combined.sample.src_metallic  = metallic;

    float4 t0, t1, t2, t3;
    pack_reservoir(combined, t0, t1, t2, t3);
    tex_reservoir0[pixel] = t0;
    tex_reservoir1[pixel] = t1;
    tex_reservoir2[pixel] = t2;
    tex_reservoir3[pixel] = t3;

    // vector resampling weights for shading, lin 2026 6.3, gi = sum_i m_i f_i W_i J_i in rgb
    // scalar weights keep driving resampling while the rgb sum averages out the chroma noise
    // that a luminance only target cannot importance sample, both integrands are already evaluated
    ShiftResult canonical = self_shift_evaluate(current.sample, pos_ws, normal_ws, view_dir, albedo, roughness, metallic);
    float3 cur_contrib = m_cur * canonical.f_dst * max(current.W, 0.0f);
    float3 gi = cur_contrib;
    float3 specular = cur_contrib * restir_sample_specular_fraction(current.sample, pos_ws, normal_ws,
        geometric_normal_ws, view_dir, albedo, roughness, metallic);

    if (have_temporal)
    {
        float3 contribution = m_temp * f_temp * max(temporal.W, 0.0f) * jacobian_temp;
        gi += contribution;
        specular += contribution * restir_sample_specular_fraction(temporal_shifted_sample, pos_ws, normal_ws,
            geometric_normal_ws, view_dir, albedo, roughness, metallic);
    }

    // Demodulate once; composition restores the primary albedo.
    gi = gi / restir_gi_demodulator(albedo);
    specular = specular / restir_gi_demodulator(albedo);

    if (any(isnan(gi)) || any(isinf(gi)))
    {
        gi = float3(0, 0, 0);
        specular = float3(0, 0, 0);
    }
    if (any(isnan(specular)) || any(isinf(specular)))
    {
        specular = float3(0, 0, 0);
    }

    float hit_dist = restir_denoiser_hit_distance(combined, pos_ws, normal_ws, geometric_normal_ws,
        view_dir, albedo, roughness, metallic);

    // fall back to the trace pass estimate only when the reservoir is genuinely empty, keying
    // this on a small gi value instead swaps in a different estimator exactly on the pixels
    // where the resampled one came out dark, which is a one sided lift of every shadowed pixel
    // and reads as boiling because the switch flips frame to frame
    float4 trace_stage = tex_uav[pixel];
    float4 trace_spec  = restir_specular_output[pixel];
    if (combined.M <= 0.0f)
    {
        gi = trace_stage.rgb;
        specular = trace_spec.rgb;
        hit_dist = trace_spec.a;
    }

    tex_uav[pixel] = float4(gi, trace_stage.a);
    restir_specular_output[pixel] = float4(clamp(specular, 0.0f, gi), hit_dist);

}
