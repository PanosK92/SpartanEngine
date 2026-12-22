/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "split_rc_common.hlsl"

static const uint node_count = 4 * SPLIT_RC_MAX_PROBES;

#if defined(RC_GATHER) || defined(RC_MARK) || defined(RC_COUNT)
[numthreads(8, 8, 1)]
void main_cs(uint2 gid : SV_DispatchThreadID)
{
#if defined(RC_COUNT)
    gid = primary_pixel(gid, pass_uint(pass_split_rc::phase));
#endif
    if (any(gid >= uint2(rc_width, rc_height)))
    {
        return;
    }
    uint pixel = gid.y * rc_width + gid.x;
    float3 eye = get_camera_position();

#if defined(RC_GATHER)
    // Use the visible raster surface for probe placement and the geometric normal for GI ray offsets.
    Receiver receiver = empty_receiver();
    float depth       = 0.0f;
    float z           = get_depth(gid);
    if (z > 0.0f)
    {
        // The inverse projection is unjittered. Reconstruct relative to the eye
        // before adding the world translation, as in ray_traced_shadows.hlsl.
        float2 uv       = (float2(gid) + 0.5f) / get_render_resolution_active();
        float2 ndc      = uv_to_ndc(uv) - buffer_frame.taa_jitter_current;
        float4 view     = mul(float4(ndc, z, 1.0f), get_projection_inverted());
        float3 relative = mul(view.xyz / view.w, (float3x3)get_view_inverted());
        float3 normal   = gbuffer_unpack_geometric_normal(tex_normal[gid]);
        if (dot(normal, normal) == 0.0f)
        {
            normal = get_normal(gid);
        }
        receiver = make_receiver(eye + relative, dot(normal, relative) > 0.0f ? -normal : normal);
        depth    = view.z / view.w;
    }
    rc_receivers[pixel] = receiver;
    rc_depths[pixel]    = depth;
#else
    Receiver receiver = rc_receivers[pixel];
#endif

#if defined(RC_MARK)
    if (pass_bool(pass_split_rc::previous) && all(gid < secondary_size()))
    {
        uint2 previous = secondary_pixel(gid, buffer_frame.frame);
        if (all(previous < uint2(rc_width, rc_height)))
        {
            SavedHit hit = rc_hits[previous.y * rc_width + previous.x];
            if (hit.instance != ~0u)
            {
                float3 pos = asfloat(uint3(hit.vertex_offset, hit.index_offset, hit.material));
                uint key   = nearest_probe(pos, secondary_lod(pos, eye));
                uint probe = find_probe_index(0, key);
                if (probe < SPLIT_RC_MAX_PROBES)
                {
                    InterlockedMax(rc_life[probe], 10u);
                }
            }
        }
    }
#endif
    if (missed(receiver))
    {
        return;
    }
    float2 weights;
    uint2 lods            = probe_level_range(receiver.position, eye, 12.0f, weights);
    float3 probe_position = primary_probe_position(receiver);
    for (uint l = 0; l < 2; ++l)
    {
        if (weights[l] <= 0.0f)
        {
            continue;
        }
        uint key = nearest_probe(probe_position, lods[l]);
#if defined(RC_GATHER)
        insert_probe(0, key);
#else
        uint index = find_probe_index(0, key);
        if (index < SPLIT_RC_MAX_PROBES)
        {
#if defined(RC_MARK)
            InterlockedMax(rc_life[index], 1u);
#else
            InterlockedAdd(rc_rays[index], primary_ray_count());
#endif
        }
#if defined(RC_COUNT)
        break;
#endif
#endif
    }
}
#else
[numthreads(64, 1, 1)]
void main_cs(uint2 gid : SV_DispatchThreadID)
{
    uint id    = gid.x + gid.y * SPLIT_RC_MAX_PROBES;
    uint c     = pass_uint(pass_split_rc::cascade);
    uint start = c * SPLIT_RC_MAX_PROBES;
    uint index = start + id;
#if defined(RC_RESET)
    if (id < node_count * 2)
    {
        rc_rays[id] = 0;
    }
    if (id < node_count)
    {
        rc_votes[id] = 0;
    }
    if (id < 8)
    {
        rc_args[id] = (id % 4 == 1 || id % 4 == 2) ? 1u : 0u;
    }
    if (id < 32 && (pass_bool(pass_split_rc::reset) || id >= 15 || id % 4 == 1))
    {
        rc_totals[id] = 0;
    }
    if (pass_bool(pass_split_rc::reset))
    {
        if (id < node_count)
        {
            rc_probes[id]  = 0;
            rc_life[id]    = 0;
            rc_quality[id] = 0;
        }
        if (id < SPLIT_RC_BINS_PER_CASCADE)
        {
            rc_merged[SPLIT_RC_FEEDBACK_OFFSET + id] = 0;
        }
        rc_fluence[id] = 0;
        rc_counts[id]  = 0;
        rc_heads[id]   = 0;
    }
#elif defined(RC_CLEAR)
    rc_keys[id] = 0;
    if (id < 4)
    {
        rc_totals[id * 4]     = 0;
        rc_totals[id * 4 + 2] = 0;
        rc_totals[id * 4 + 3] = 0;
    }
#elif defined(RC_REBUILD)
    uint key = rc_probes[index];
    if (key && rc_life[index])
    {
        rc_life[index]--;
        rc_quality[index] *= pass_float(pass_split_rc::falloff);
        if (c == 0)
        {
            rc_quality[sky_vote_index(id)] *= pass_float(pass_split_rc::falloff);
        }
        uint slot;
        if (claim(c, key, slot))
        {
            rc_indices[slot] = id;
        }
        InterlockedMax(rc_totals[c * 4], id + 1);
        return;
    }
    if (key)
    {
        uint dirs   = 32u << (2 * c);
        uint offset = c * SPLIT_RC_BINS_PER_CASCADE + id * dirs;
        for (uint i = 0; i < dirs; ++i)
        {
            rc_fluence[offset + i] = 0;
            rc_counts[offset + i]  = 0;
        }
        rc_quality[index] = 0;
        rc_probes[index]  = 0;
        if (c == 0)
        {
            rc_quality[sky_vote_index(id)] = 0;
        }
    }
    uint cursor;
    InterlockedAdd(rc_totals[c * 4 + 2], 1u, cursor);
    rc_free_list[start + cursor] = id;
#elif defined(RC_OFFSETS)
    if (c == 3)
    {
        if (rc_probes[index])
        {
            uint first;
            InterlockedAdd(rc_totals[15], rc_rays[index], first);
            rc_rays[node_count + index] = first;
        }
        return;
    }
    uint parent = index + SPLIT_RC_MAX_PROBES;
    uint key    = rc_probes[parent];
    if (!key)
    {
        return;
    }
    uint3 cell;
    uint lod;
    unpack_probe_key(key, cell, lod);
    uint first = rc_rays[node_count + parent];
    for (uint corner = 0; corner < 8; ++corner)
    {
        uint3 child = (cell << 1) + uint3(corner & 1u, (corner >> 1) & 1u, corner >> 2);
        uint probe  = find_probe_index(c, pack_probe_key(int3(child), lod));
        if (probe < SPLIT_RC_MAX_PROBES)
        {
            rc_rays[node_count + start + probe] = first;
            first += rc_rays[start + probe];
        }
    }
#else
    uint child = index - SPLIT_RC_MAX_PROBES;
    uint key   = rc_probes[child];
    if (!key)
    {
        return;
    }
    uint3 cell;
    uint lod;
    unpack_probe_key(key, cell, lod);
    uint ancestor = pack_probe_key(int3(cell >> 1), lod);
#if defined(RC_FILL)
    insert_probe(c, ancestor);
#else
    uint parent = find_probe_index(c, ancestor);
    if (parent < SPLIT_RC_MAX_PROBES)
    {
#if defined(RC_PARENT)
        InterlockedMax(rc_life[start + parent], rc_life[child]);
#elif defined(RC_SUM)
        InterlockedAdd(rc_rays[start + parent], rc_rays[child]);
#endif
    }
#endif
#endif
}
#endif
