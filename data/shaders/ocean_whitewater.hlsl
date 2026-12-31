/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_OCEAN_WHITEWATER
#define SPARTAN_OCEAN_WHITEWATER

// whitewater where the sea works against a pile, a hull or a rock
// the search walks a disc on the water around the pixel, not a disc on the screen, so the foam keeps its width in
// metres at any view angle, each tap asks what opaque geometry the camera sees there and keeps it when it stands at
// the waterline within reach of the pixel, measured sideways and in height on their own, one 3d distance cannot tell
// a pile half a metre away from a wall half a metre down
float ocean_contact_foam(float3 water_position, float footprint, float wave_activity)
{
    // Only a crest running up a solid face leaves a contact fringe. A body entering the
    // water already generates impact foam through the displacement field.
    float crest    = max(water_position.y - buffer_frame.ocean_sea_level, 0.0f);
    float activity = smoothstep(0.04f, 0.25f, wave_activity) * smoothstep(0.25f, 1.25f, crest / max(wave_activity, 0.01f));
    if (activity <= 0.0f)
        return 0.0f;

    float reach    = min(crest + 0.35f * wave_activity, 0.45f);
    float resolved = smoothstep(0.75f, 2.0f, reach / max(footprint, 1e-4f));
    if (resolved <= 0.0f)
    {
        return 0.0f;
    }

    float2 wind_axis   = ocean_foam_axis();
    float nearest      = reach;
    const uint tap_count = 12u;
    float4x4 vp        = get_view_projection();
    float4 clip_base   = mul(float4(water_position, 1.0f), vp);
    float4 clip_dx     = vp[0] * reach;
    float4 clip_dz     = vp[2] * reach;
    [loop] for (uint i = 0; i < tap_count; ++i)
    {
        // golden angle spiral, even in area so a thin pile cannot hide between the taps
        float angle   = (float)i * 2.39996323f;
        float r_norm  = sqrt(((float)i + 0.5f) / (float)tap_count);
        float sa, ca;
        sincos(angle, sa, ca);
        float4 clip   = clip_base + clip_dx * (ca * r_norm) + clip_dz * (sa * r_norm);
        float2 tap_uv = (clip.xy / clip.w) * float2(0.5f, -0.5f) + 0.5f;
        if (!is_valid_uv(tap_uv))
        {
            continue;
        }
        float depth = tex4.SampleLevel(samplers[sampler_point_clamp], tap_uv, 0.0f).r;
        if (depth <= 1e-5f)
        {
            continue;
        }

        float3 contact = get_position(depth, tap_uv);
        float2 away    = contact.xz - water_position.xz;
        float beside   = length(away);
        float above    = contact.y - water_position.y;
        // the shaft above the water and the shaft seen through it both mark where the object stands in the surface
        float at_surface = above >= 0.0f ? 1.0f - smoothstep(0.0f, reach, above) : 1.0f - smoothstep(0.0f, reach, -above);
        if (at_surface <= 0.0f || beside >= nearest)
        {
            continue;
        }

        // the terrain already owns a world space wash, a second camera dependent rim does not belong on the same beach
        float bed_valid;
        float bed = sample_ocean_terrain_height(contact.xz, bed_valid);
        if (bed_valid > 0.5f && abs(contact.y - bed) < 0.15f)
        {
            continue;
        }

        // the side the wind drives the sea against throws its wash further than the lee,
        // geometry that only brushes the waterline band counts as further away
        float windward = saturate(0.5f + 0.5f * dot(away / max(beside, 1e-3f), wind_axis));
        nearest        = min(nearest, beside / (at_surface * lerp(0.8f, 1.0f, windward)));
    }
    if (nearest >= reach)
    {
        return 0.0f;
    }

    float2 drift = buffer_frame.wind.xz * (float)buffer_frame.time * 0.015f;
    float coverage = saturate(1.0f - nearest / reach);
    return ocean_foam_raft(0.85f * coverage * activity * resolved, water_position.xz - drift, wind_axis, footprint);
}

// Break up stretched patches on steep slopes in metres on the displaced
// surface. A tilted projection keeps detail on the sides of the crest.
float ocean_spume(float3 position, float footprint)
{
    float2 p = position.xz + position.y * float2(0.37f, -0.54f);
    float2 r = float2(p.x * 0.6f + p.y * 0.8f, p.y * 0.6f - p.x * 0.8f);
    // Crossfade between fixed world-space octaves. Keep the smallest
    // surviving wisps several input pixels wide before temporal upscaling.
    float level = clamp(log2(max(footprint * 2.0f, 0.005f) / 0.005f), 0.0f, 7.0f);
    float spacing = 0.005f * exp2(floor(level));
    float blend = smoothstep(0.0f, 1.0f, frac(level));
    float2 warp = float2(ocean_foam_band(p, 0.12f, footprint, 113),
                         ocean_foam_band(p, 0.12f, footprint, 127));
    r += warp * 0.055f;
    float grain = ocean_shore_noise(r / (0.5f * spacing), 137) - 0.5f;
    float fine = ocean_shore_noise(r / spacing, 137) - 0.5f;
    float coarse = ocean_shore_noise(r / (2.0f * spacing), 137) - 0.5f;
    float flecks = lerp(fine, coarse, blend) * rsqrt(1.0f - 2.0f * blend * (1.0f - blend));
    float strands = ocean_foam_band(r * float2(1.0f, 0.38f), 0.17f, footprint, 131);
    float scatter = lerp(grain, fine, blend);
    float mask = smoothstep(-0.22f, 0.34f, flecks + 0.52f * scatter + 0.58f * strands);
    return lerp(1.48f * mask, 1.0f, smoothstep(0.075f, 0.21f, footprint));
}

void ocean_whitewater(Surface surface, out float foam, out float foam_churn)
{
    foam = 0.0f;
    foam_churn = 0.0f;

    if (surface.is_river() || surface.is_pool())
    {
        foam = surface.albedo.r;
        foam_churn = foam;
        return;
    }

    if (surface.is_water() && buffer_frame.ocean_enabled > 0.5f)
    {
        // recover the undisplaced fft grid so foam sits on the crest that produced it
        float2 grid_xz = get_ocean_grid_xz(surface.position.xz);
        float view_distance = length(surface.position - get_camera_position());
        float wave_activity;
        float wake;
        foam = get_ocean_foam(grid_xz, surface.position, view_distance, wave_activity, foam_churn, wake);
        float contact = ocean_contact_foam(surface.position, ocean_foam_footprint(view_distance, surface.position), wave_activity);
        foam = max(foam, contact);
        float footprint = ocean_foam_footprint(view_distance);
        if (max(foam, wake) > 0.0f && footprint < 0.21f)
        {
            float spume = ocean_spume(surface.position, footprint);
            foam = saturate(foam * spume);
            wake *= lerp(1.0f, spume, 0.36f);
        }
        // the g-buffer pass left the surf in the albedo the water has no use for, foam in red
        foam = max(max(foam, wake), surface.albedo.r);
        foam_churn = max(max(foam_churn, contact), surface.albedo.r);
    }
}

// A dilute plume below a crest should leave the openings in the surface
// film transparent. Keep a weak residual return for decaying boat wakes.
float ocean_bubble_fraction(float churn, float foam)
{
    return saturate(churn) * (0.014f + 0.10f * foam);
}

float ocean_foam_albedo(float foam)
{
    return lerp(0.42f, 0.84f, saturate(foam));
}

// the lip of a wave about to break is thin enough for daylight to cross it from behind, that is the green glow
// a beach sees in every face, the screen has no picture of the light behind the wave so it is rebuilt from the
// sky and the sun, returns the glow and how much of the refracted view it replaces
// crest and steepness come from the g-buffer, see sample_ocean_surface
float4 ocean_crest_glow(float crest, float steepness, float3 view, float3 normal, float3 daylight)
{
    float2 away  = view.xz * rsqrt(max(dot(view.xz, view.xz), 1e-4f));
    float facing = smoothstep(0.08f, 0.55f, -dot(normal.xz, away));
    float weight = facing * smoothstep(0.08f, 0.75f, crest) * lerp(0.35f, 1.0f, steepness);
    float path   = lerp(12.0f, 5.0f, saturate(crest));
    return float4(0.7f * daylight * exp(-get_ocean_extinction() * path), saturate(weight) * 0.65f);
}

float ocean_shore_coverage(Surface surface, float2 edge_uv)
{
    float  bed_raw  = tex4.SampleLevel(samplers[sampler_point_clamp], edge_uv, 0.0f).r;
    float  column   = bed_raw > 0.0f ? surface.position.y - get_position(bed_raw, edge_uv).y : 10.0f;
    float  lobes    = ocean_foam_noise(surface.position.xz * 0.45f) * 0.65f + ocean_foam_noise(surface.position.xz * 1.7f) * 0.35f;
    return smoothstep(0.0f, 0.006f + 0.04f * lobes, column);
}
#endif
