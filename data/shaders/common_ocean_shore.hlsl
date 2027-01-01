/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_OCEAN_SHORE
#define SPARTAN_COMMON_OCEAN_SHORE

// breaking surf where the fft ocean meets the terrain
// the fft is periodic deep water and cannot know where the beach is, so a shoreline field built on the
// cpu gives every point its signed distance to the coast, the shoreward direction and the beach slope
// swell trains travel down that field, slow and shorten as the bed rises, steepen and lean forward,
// break once they are taller than the water is deep and run up the sand as a thin sheet
// ocean_shore::evaluate in ocean.cpp mirrors this for buoyancy, keep the two in sync

static const float ocean_shore_g          = 9.81f;
static const float ocean_shore_breaker    = 0.78f; // breaking height over depth
static const float ocean_shore_rest_depth = 0.3f;  // setup at the waterline, keeps the last wavelength finite
static const float ocean_shore_obliquity  = 0.35f; // share of the deep swell direction that survives refraction
static const float ocean_shore_swash_span = 0.72f; // fraction of a period the sheet spends on the sand
static const float ocean_shore_runup      = 0.55f; // vertical run-up over the local swell height

struct OceanShore
{
    float3 displacement; // xz leans the crest shoreward, y is the surface height over sea level
    float  floor_y;      // world y of the swash sheet, far below the bed where the sheet has not reached
    float  breaking;     // 0 unbroken swell, 1 a fully broken bore
    float  crest;        // profile, 1 on the crest, 0 in the trough
    float  face;         // 1 on the steep shoreward face
    float  foam;         // whitewater coverage before the lace shaping
    float  sheet;        // 1 inside the swash sheet
    float  wet;          // sand still wet from the last run-up
    float  film;         // a mirror of water still standing on the sand, the first seconds after the sheet drains
    float  froth;        // foam the backwash left lying on the sand
    float  height;       // local wave height, crest to trough
    float  steepness;    // 1 as the wave nears its breaking height, thin enough for light to cross the lip
    float2 direction;    // shoreward
    float2 lace_offset;  // carries the lace with the water
};

float ocean_shore_hash(int n)
{
    return (hash_mix(uint(n)) & 0x00ffffffu) / 16777216.0f;
}

// where a point sits in the noise lattice, fields that differ only by their salt share it
struct OceanNoiseCell
{
    uint4  corners;
    float2 weight;
};

OceanNoiseCell ocean_shore_noise_cell(float2 p)
{
    float2 i = floor(p);
    float2 f = p - i;
    uint2 k  = uint2(int2(i)) * uint2(0x9e3779b1u, 0x85ebca77u);

    OceanNoiseCell cell;
    cell.corners = (k.xxxx + uint4(0u, 0x9e3779b1u, 0u, 0x9e3779b1u)) ^ (k.yyyy + uint4(0u, 0u, 0x85ebca77u, 0x85ebca77u));
    cell.weight  = f * f * (3.0f - 2.0f * f);
    return cell;
}

float ocean_shore_noise(OceanNoiseCell cell, int salt)
{
    // 24 bit integers are exact as floats, one scale at the end replaces one per corner
    float4 h = float4(hash_mix(cell.corners ^ (uint(salt) * 0xc2b2ae3du)) & 0x00ffffffu);
    float2 x = lerp(h.xz, h.yw, cell.weight.x);
    return lerp(x.x, x.y, cell.weight.y) * (1.0f / 16777216.0f);
}

float ocean_shore_noise(float2 p, int salt)
{
    return ocean_shore_noise(ocean_shore_noise_cell(p), salt);
}

// sets of bigger waves roll in every seven or so, with a random wave on top
float ocean_shore_group(float n)
{
    float set = 0.5f + 0.5f * cos(n * (6.2831853f / 7.0f));
    return lerp(0.55f, 1.45f, set * 0.6f + ocean_shore_hash(int(n)) * 0.4f);
}

// seconds for a crest to travel from this distance to the waterline over a bed of the given slope
// shallow water speed sqrt(g h) with h = slope * distance + rest depth, capped at the deep water speed
float ocean_shore_travel_time(float distance, float slope, float c_deep)
{
    float s      = max(distance, 0.0f);
    float h0     = ocean_shore_rest_depth;
    float s_deep = max((c_deep * c_deep / ocean_shore_g - h0) / slope, 0.0f);
    float k      = 2.0f / (slope * sqrt(ocean_shore_g));
    return k * (sqrt(slope * min(s, s_deep) + h0) - sqrt(h0)) + max(s - s_deep, 0.0f) / c_deep;
}

// shoaled height, soft limited by the depth so a wave never stands taller than the breaker index allows
float ocean_shore_limit(float height, float depth)
{
    float limit = ocean_shore_breaker * max(depth, 0.0f);
    float ratio = height / max(limit, 1e-4f);
    return height * rsqrt(sqrt(1.0f + ratio * ratio * ratio * ratio));
}

// the bed without its triangle edges, a cubic b-spline over the height grid, a wave feels the mean depth over its
// own length and a breaker that followed the 25 m facets would kink wherever two of them meet
// the weights are computed here, a hardware filter has 256 steps between texels, ten centimetres on this grid, and the
// normal is a difference over about that distance, it would light every step as a flat tile
float ocean_shore_smooth_bed(float2 world_xz)
{
    float2 size;
    tex_terrain_height.GetDimensions(size.x, size.y);
    float2 p  = saturate((world_xz - buffer_frame.terrain_height_mapping.xy) * buffer_frame.terrain_height_mapping.zw) * (size - 1.0f);
    float2 i  = floor(p);
    float2 f  = p - i;
    float2 f2 = f * f;
    float2 f3 = f2 * f;
    float2 w0 = (1.0f - 3.0f * f + 3.0f * f2 - f3) / 6.0f;
    float2 w1 = (4.0f - 6.0f * f2 + 3.0f * f3) / 6.0f;
    float2 w3 = f3 / 6.0f;
    float2 w2 = 1.0f - w0 - w1 - w3;
    float2 t0 = i / size;
    float2 t1 = (i + 2.0f) / size;
    // gathers return the texels as (0, 1), (1, 1), (1, 0), (0, 0)
    float4 a  = tex_terrain_height.GatherRed(samplers[sampler_point_clamp], t0);
    float4 b  = tex_terrain_height.GatherRed(samplers[sampler_point_clamp], float2(t1.x, t0.y));
    float4 c  = tex_terrain_height.GatherRed(samplers[sampler_point_clamp], float2(t0.x, t1.y));
    float4 d  = tex_terrain_height.GatherRed(samplers[sampler_point_clamp], t1);
    float4 wx = float4(w0.x, w1.x, w2.x, w3.x);
    float r0  = dot(float4(a.w, a.z, b.w, b.z), wx);
    float r1  = dot(float4(a.x, a.y, b.x, b.y), wx);
    float r2  = dot(float4(c.w, c.z, d.w, d.z), wx);
    float r3  = dot(float4(c.x, c.y, d.x, d.y), wx);
    return dot(float4(r0, r1, r2, r3), float4(w0.y, w1.y, w2.y, w3.y)) + buffer_frame.terrain_height_y;
}

// the shoreline field, bilinear at full precision for the same reason
float4 ocean_shore_field(float2 uv)
{
    float2 size;
    tex_ocean_shore.GetDimensions(size.x, size.y);
    float2 p = clamp(uv * size - 0.5f, 0.0f, size - 1.0f);
    int2 i   = min(int2(p), int2(size) - 2);
    float2 f = p - i;
    float4 a = tex_ocean_shore.Load(int3(i, 0));
    float4 b = tex_ocean_shore.Load(int3(i + int2(1, 0), 0));
    float4 c = tex_ocean_shore.Load(int3(i + int2(0, 1), 0));
    float4 d = tex_ocean_shore.Load(int3(i + int2(1, 1), 0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float ocean_shore_time(float offset)
{
    return buffer_frame.ocean_shore_wave.z + offset;
}

// spacing is the distance between surface samples (mesh cell or pixel footprint), waves it cannot resolve flatten instead of aliasing
OceanShore ocean_shore_evaluate(float2 grid_xz, float time, float spacing = 0.0f)
{
    OceanShore o  = (OceanShore)0;
    o.floor_y     = -100000.0f;
    float4 wave   = buffer_frame.ocean_shore_wave;
    if (wave.w < 0.5f || buffer_frame.terrain_height_enabled < 0.5f)
        return o;

    float2 uv = (grid_xz - buffer_frame.ocean_shore_mapping.xy) * buffer_frame.ocean_shore_mapping.zw;
    if (any(uv <= 0.0f) || any(uv >= 1.0f))
        return o;

    float4 field   = ocean_shore_field(uv);
    float distance = field.x;
    float reach    = buffer_frame.ocean_shore_swell.z;
    if (distance > reach)
        return o;

    float bed_valid = 0.0f;
    float bed       = sample_ocean_terrain_height(grid_xz, bed_valid);
    if (bed_valid < 0.5f)
        return o;

    float2 swell = buffer_frame.ocean_shore_swell.xy;
    float2 dir   = field.yz;
    float len    = length(dir);
    dir          = len > 1e-3f ? dir / len : swell;
    float slope  = clamp(field.w, 0.01f, 0.3f);

    float period  = wave.y;
    float c_deep  = ocean_shore_g * period / 6.2831853f;
    float depth   = buffer_frame.ocean_sea_level - bed; // negative on the sand
    float wet_d   = max(buffer_frame.ocean_sea_level - ocean_shore_smooth_bed(grid_xz), 0.0f);

    // exposed coasts take the swell, the lee side sees a fraction of it
    // the swell only turns shore parallel and builds once it feels the bed, deep water belongs to the fft
    float exposure = lerp(0.7f, 1.1f, saturate(dot(dir, swell) * 0.6f + 0.5f));
    float fade     = 1.0f - smoothstep(reach * 0.5f, reach, distance);
    float l_deep   = c_deep * period;
    float shoaling = 1.0f - smoothstep(0.03f * l_deep, 0.1f * l_deep, wet_d);
    float offshore = wave.x * exposure * fade * shoaling;

    // the deep swell direction survives partly, so crests arrive along the coast at different times and peel
    float psi    = -ocean_shore_obliquity * dot(grid_xz, swell) / (c_deep * period) + ocean_shore_noise(grid_xz / 240.0f, 7) * 0.6f + ocean_shore_noise(grid_xz / 34.0f, 13) * 0.09f;
    float travel = ocean_shore_travel_time(distance, slope, c_deep);
    float cycles = (travel + time) / period + psi;

    // location mean, independent of the individual wave so the profile stays continuous across troughs
    float shoal      = clamp(pow(8.0f / max(wet_d, 0.05f), 0.25f), 1.0f, 1.7f);
    float h_loc_raw  = offshore * lerp(0.7f, 1.3f, ocean_shore_noise(grid_xz / 90.0f, 3)) * shoal;
    float h_loc      = ocean_shore_limit(h_loc_raw, wet_d);
    float ratio_loc  = h_loc_raw / max(ocean_shore_breaker * wet_d, 1e-3f);
    float peak_loc   = lerp(1.0f, 2.8f, saturate(h_loc_raw / max(wet_d, 0.05f) * 1.1f));
    float mean_loc   = min(0.5f, rsqrt(3.14159265f * peak_loc));

    // the face steepens as the wave feels the bed, the front half of the cycle shrinks
    float asym       = min(saturate(ratio_loc * 0.6f) * 0.65f + smoothstep(0.9f, 1.4f, ratio_loc) * 0.2f, 0.85f);
    float half_front = 0.5f * (1.0f - asym);
    float shifted    = cycles + half_front;
    float n          = floor(shifted);
    float u          = shifted - n - half_front;                       // crest at 0, shoreward face negative
    float un         = u < 0.0f ? u / (1.0f - asym) : u / (1.0f + asym); // back to a symmetric -0.5..0.5

    OceanNoiseCell wave_cell = ocean_shore_noise_cell(grid_xz / 60.0f);
    float h_raw  = offshore * lerp(0.6f, 1.4f, ocean_shore_noise(wave_cell, int(n))) * ocean_shore_group(n) * shoal;
    float height = ocean_shore_limit(h_raw, wet_d);
    float ratio  = h_raw / max(ocean_shore_breaker * wet_d, 1e-3f);
    float breaking = smoothstep(0.75f, 1.25f, ratio);
    float peak   = lerp(lerp(1.0f, 2.8f, saturate(h_raw / max(wet_d, 0.05f) * 1.1f)), 1.5f, breaking);
    float crest  = pow(0.5f + 0.5f * cos(6.2831853f * un), peak);

    // crest pushed ahead of its face, strongest right as it trips, never folded past the face width
    float c_local   = min(sqrt(ocean_shore_g * (slope * max(distance, 0.0f) + ocean_shore_rest_depth)), c_deep);
    float face_span = half_front * c_local * period;
    float push      = min(height * 0.6f * smoothstep(0.6f, 1.1f, ratio), 0.35f * face_span);
    float crest3    = crest * crest * crest;
    float resolve   = 1.0f - smoothstep(c_local * period / 16.0f, c_local * period / 6.0f, spacing);

    o.displacement = float3(dir.x * push * crest3, height * crest - h_loc * mean_loc, dir.y * push * crest3) * resolve;
    o.breaking     = breaking;
    o.crest        = crest;
    o.face         = u < 0.0f ? smoothstep(-half_front, 0.0f, u) : 0.0f;
    o.height       = height;
    o.steepness    = smoothstep(0.35f, 0.9f, ratio);
    o.direction    = dir;

    // run-up, the bore reaches the waterline as its crest arrives and climbs the slope as a thin sheet
    // fast uprush, slower backwash, the sheet edge sits exactly where the front height meets the sand
    float shore_cycles = time / period + psi;
    float ns           = floor(shore_cycles);
    float x            = shore_cycles - ns;
    float swell_shore  = wave.x * exposure * lerp(0.6f, 1.4f, ocean_shore_noise(wave_cell, int(ns))) * ocean_shore_group(ns);
    // every swash runs up in lobes and tongues a few metres wide, a front that only traced the height of the
    // sand would cut straight lines along the terrain triangles
    float lobes        = 1.0f + (ocean_shore_noise(grid_xz / 4.0f, int(ns) * 3 + 11) - 0.5f) * 0.35f + (ocean_shore_noise(grid_xz / 1.6f, int(ns) * 3 + 12) - 0.5f) * 0.2f;
    float runup        = ocean_shore_runup * swell_shore * lobes;
    float y            = saturate(x / ocean_shore_swash_span);
    float front        = x < ocean_shore_swash_span ? runup * sin(3.14159265f * pow(y, 0.75f)) : -1.0f;
    float above        = -depth;
    float excess       = front - above;
    o.floor_y          = excess > -2.0f ? bed + clamp(excess * 0.2f, -0.4f, lerp(0.05f, 0.015f, y)) : -100000.0f;
    o.sheet            = saturate(excess / 0.02f) * saturate((above + 0.3f) / 0.3f);

    // seconds since the sheet drained off this sand
    float since = 0.0f;
    if (excess <= 0.0f && above > 0.0f)
    {
        float leave = runup > above ? pow(1.0f - asin(saturate(above / runup)) / 3.14159265f, 4.0f / 3.0f) * ocean_shore_swash_span : 0.0f;
        since       = runup > above ? (x > leave ? x - leave : x + 1.0f - leave) * period : 1000.0f;
    }

    // the sheet leaves a mirror of water that soaks into the sand within a couple of seconds, the pores
    // below stay saturated far longer, so the sand darkens at once and pales over tens of seconds
    // the bigger waves of a set reach higher than the rest, which keeps a band below their reach damp all
    // the time, its upper edge wanders with the swash instead of tracing the terrain triangles
    float runup_max = wave.x * exposure * ocean_shore_runup * 1.6f;
    float wander    = (ocean_shore_noise(grid_xz / 7.0f, 5) - 0.5f) * 0.45f + (ocean_shore_noise(grid_xz / 1.7f, 9) - 0.5f) * 0.15f;
    float damp      = 1.0f - smoothstep(0.1f, 1.0f, (above + wander * runup_max) / max(runup_max, 1e-3f));
    o.wet           = max(exp(-since / 20.0f), damp * 0.7f);
    o.film          = exp(-since / 1.6f);
    // the film is a surface against air, a submerged bed has none and keeps the paler colour of loose sand
    float submerged = saturate(depth / 0.25f);
    o.film         *= 1.0f - submerged;
    o.wet           = lerp(o.wet, 0.45f, submerged);

    // whitewater, the roller rides the face, a trail decays behind the crest, the surf zone keeps a residue
    // a coast does not break all at once, sections trip early or late with the alongshore swell, so the
    // white water peels along the beach while the sections between stay glassy and green
    float water   = saturate(depth / 0.1f);
    float roller  = 0.0f;
    float trail   = 0.0f;
    float surf    = 0.0f;
    [branch]
    if (water > 0.0f)
    {
        OceanNoiseCell section_cell = ocean_shore_noise_cell(grid_xz / 38.0f);
        OceanNoiseCell detail_cell  = ocean_shore_noise_cell(grid_xz / 13.0f);
        float spill   = ocean_shore_noise(grid_xz / 9.0f, int(n) + 17);
        float section = ocean_shore_noise(section_cell, int(n) + 41) * 0.7f + ocean_shore_noise(detail_cell, int(n) + 43) * 0.3f;
        float tripped = smoothstep(0.75f, 1.25f, ratio * lerp(0.7f, 1.3f, section));
        roller        = water * tripped * lerp(0.45f, 1.0f, spill) * (u < 0.0f ? smoothstep(-half_front * lerp(0.15f, 0.8f, spill), 0.0f, u) : 1.0f - smoothstep(0.0f, 0.05f, u));
        // Age from the passing crest in seconds. A breaker leaves a patchy apron
        // which drains into streamers. Carry the previous wave across the phase wrap.
        float age        = frac(u) * period;
        float last_break = tripped;
        [branch]
        if (u < 0.0f)
        {
            float previous_ratio   = offshore * lerp(0.6f, 1.4f, ocean_shore_noise(wave_cell, int(n) - 1))
                                   * ocean_shore_group(n - 1.0f) * shoal / max(ocean_shore_breaker * wet_d, 1e-3f);
            float previous_section = ocean_shore_noise(section_cell, int(n) + 40) * 0.7f + ocean_shore_noise(detail_cell, int(n) + 42) * 0.3f;
            last_break             = smoothstep(0.75f, 1.25f, previous_ratio * lerp(0.7f, 1.3f, previous_section));
        }
        float drainage = lerp(1.5f, 4.0f, ocean_shore_noise(grid_xz / 5.0f, 87));
        trail          = water * last_break * lerp(0.65f, 1.0f, spill) * exp(-age / drainage);
        surf           = water * smoothstep(0.8f, 1.6f, ratio_loc) * 0.26f;
    }
    // the bore front is a ragged rim of foam, thick where it carries a broken roller and thin between
    float lip   = 0.0f;
    float swash = o.sheet * lerp(0.44f, 0.16f, y);
    [branch]
    if (o.sheet > 0.0f)
    {
        float rim = lerp(0.25f, 1.0f, smoothstep(0.2f, 0.8f, ocean_shore_noise(grid_xz / 6.0f, int(ns) + 29)));
        lip       = o.sheet * (1.0f - smoothstep(0.0f, 0.05f + 0.09f * rim, excess)) * lerp(0.55f, 1.0f, rim) * lerp(0.7f, 1.0f, ocean_shore_noise(grid_xz / 2.5f, int(ns) + 23));
    }
    o.foam        = saturate(max(max(roller, trail), max(surf, max(lip, swash))));
    o.foam       *= saturate(offshore * 4.0f + o.sheet);

    // broken water is a heap of froth, not a painted wave, the cpu leaves these decimetres out of buoyancy
    float2 heap_xz = grid_xz - swell * time * 0.6f;
    float heap     = (roller + 0.35f * trail) * min(height, 1.2f) * (1.0f - smoothstep(0.25f, 1.0f, spacing));
    if (heap > 0.01f)
    {
        // value noise is flat along its lattice lines, turned and warped octaves keep that grid out of the lighting
        OceanNoiseCell warp_cell = ocean_shore_noise_cell(heap_xz / 1.9f);
        float2 warp       = float2(ocean_shore_noise(warp_cell, 205), ocean_shore_noise(warp_cell, 207)) * 1.3f;
        float2 a          = float2(heap_xz.x * 0.8f - heap_xz.y * 0.6f, heap_xz.x * 0.6f + heap_xz.y * 0.8f) + warp;
        float2 b          = float2(heap_xz.x * 0.39f + heap_xz.y * 0.92f, heap_xz.y * 0.39f - heap_xz.x * 0.92f) + warp.yx;
        float lumps       = ocean_shore_noise(a / 1.3f, 201) * 0.5f + ocean_shore_noise(b / 0.71f, 203) * 0.32f + ocean_shore_noise(a / 0.37f, 209) * 0.18f;
        o.displacement.y += heap * 0.42f * (lumps - 0.35f);
    }

    // the lace travels with the water, up and down the slope with the sheet, shoreward through the surf zone
    // the surf drift runs along the uniform swell, an offset built from the wave count times sampled field values
    // grows to kilometres and turns the field's filtering steps into blocks of torn foam
    float sheet_travel = max(front, 0.0f) / slope;
    o.lace_offset      = o.sheet > 0.0f ? -dir * sheet_travel * 0.25f : -swell * time * 0.6f;

    // what the sheet carried stays where the edge passed, the same pattern at the same place, so foam runs across the
    // waterline without a seam
    if (excess <= 0.0f && above > 0.0f)
    {
        o.froth       = 0.27f * exp(-since / 3.0f);
        o.lace_offset = -dir * (above / slope) * 0.25f;
    }

    return o;
}

// the shore surface only, fft excluded, for normals from finite differences in the fft grid
float3 ocean_shore_surface(OceanShore o, float2 grid_xz)
{
    float y = max(buffer_frame.ocean_sea_level + o.displacement.y, o.floor_y);
    return float3(grid_xz.x + o.displacement.x, y, grid_xz.y + o.displacement.z);
}

// Signed distance to the nearest opening in a film of bubbles, in cell units.
// The four nearest lattice points suffice because jitter + radius + edge
// width stays below one cell. One hash provides centre and radius.
float ocean_foam_pores(float2 p, float pixel, int salt)
{
    float detail = 1.0f - smoothstep(0.12f, 0.55f, pixel);
    if (detail <= 0.0f)
        return 0.5f;

    int2 base = int2(floor(p));
    float2 f = frac(p);
    float gap = 1.0f;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        int2 offset = int2(i & 1, i >> 1);
        int2 cell = base + offset;
        uint bits = hash_mix(uint(cell.x) * 0x9e3779b1u ^ uint(cell.y) * 0x85ebca77u ^ uint(salt));
        float2 jitter = (float2(bits & 1023u, (bits >> 10u) & 1023u) / 1023.0f - 0.5f) * 0.56f;
        float radius = 0.20f + 0.32f * float(bits >> 20u) / 4095.0f;
        gap = min(gap, length(f - offset - jitter) - radius);
    }
    float width = min(0.18f, 0.035f + 0.6f * pixel);
    float film = smoothstep(-width, width, gap);
    // A thin scattering rim surrounds each clear opening.
    float rim = 1.0f - smoothstep(0.0f, width + 0.045f, abs(gap));
    return lerp(0.5f, 0.78f * film + 0.38f * rim, detail);
}

float ocean_foam_band(float2 p, float spacing, float footprint, int salt)
{
    float detail = 1.0f - smoothstep(0.12f, 0.65f, footprint / spacing);
    return detail > 0.0f ? (ocean_shore_noise(p / spacing, salt) - 0.5f) * detail : 0.0f;
}

// two independent bands over the same lattice, for warping
float2 ocean_foam_warp(float2 p, float spacing, float footprint, int salt_x, int salt_y)
{
    float detail = 1.0f - smoothstep(0.12f, 0.65f, footprint / spacing);
    if (detail <= 0.0f)
        return 0.0f;

    OceanNoiseCell cell = ocean_shore_noise_cell(p / spacing);
    return (float2(ocean_shore_noise(cell, salt_x), ocean_shore_noise(cell, salt_y)) - 0.5f) * detail;
}

// Foam history describes the likelihood of breaking across a whole FFT texel.
// Resolve it into wind-stretched filaments, turbulent clumps and bubble films.
// Filter each layer independently so a distant cap retains its larger gaps.
float ocean_foam_raft(float foam, float2 p, float2 along, float footprint)
{
    if (foam <= 0.0f)
        return 0.0f;

    float density = saturate(foam);
    float mean = density * lerp(0.055f, 0.24f, density);
    if (footprint >= 1.5f)
        return mean;

    float2 q = float2(dot(p, float2(-along.y, along.x)), dot(p, along));
    q += 0.63f * ocean_foam_warp(q, 0.81f, footprint, 29, 31);
    q += 0.14f * ocean_foam_warp(q, 0.16f, footprint, 37, 39);
    float2 streak = q * float2(1.0f, 0.42f);
    float2 r = float2(q.x * 0.8f - q.y * 0.6f, q.x * 0.6f + q.y * 0.8f);
    float eddy = ocean_foam_band(streak, 1.35f, footprint, 41)
               + ocean_foam_band(streak, 0.39f, footprint, 47)
               + ocean_foam_band(r, 0.105f, footprint, 53);
    float tuft = ocean_foam_band(q, 0.042f, footprint, 59)
               + ocean_foam_band(r, 0.012f, footprint, 93);
    float field = eddy + 0.72f * tuft;
    float edge = 0.065f + 0.26f * smoothstep(0.004f, 0.24f, footprint);
    float threshold = lerp(0.42f, 0.025f, density);
    float clumps = smoothstep(threshold - edge, threshold + edge, field);
    float strands = 1.0f - smoothstep(0.0f, edge + 0.045f, abs(field - threshold + 0.19f));
    float film = ocean_foam_pores(r / 0.063f, footprint / 0.063f, 71);
    float bubbles = ocean_foam_pores(q / 0.017f, footprint / 0.017f, 83);
    float grain = ocean_foam_band(r, 0.005f, footprint, 101);
    float pores = (0.28f + 0.72f * film) * (0.45f + 0.55f * bubbles);
    float coverage = max(clumps, 0.64f * strands) * pores * saturate(0.84f + tuft * 0.48f + grain);
    return lerp(density * coverage, mean, smoothstep(0.19f, 1.5f, footprint));
}

// surf foam starts as a closed white sheet, it tears into rafts with ragged holes as it drains and ends as broken
// threads, density is how far along that a patch is, every octave fades to its mean before it aliases
float ocean_surf_lace(float density, float2 p, float2 along, float footprint)
{
    density = saturate(density);
    if (density <= 0.01f)
        return 0.0f;

    float mean = density * lerp(0.3f, 0.95f, density);
    float far  = smoothstep(0.35f, 1.6f, footprint);
    if (far >= 1.0f)
        return mean;

    // eddies fold the foam, two rounds of warping at different scales leave no trace of the noise lattice
    float2 q  = float2(dot(p, float2(-along.y, along.x)), dot(p, along) * 0.75f);
    q        += 1.5f  * ocean_foam_warp(q, 2.9f, footprint, 211, 213);
    q        += 0.5f  * ocean_foam_warp(q, 0.8f, footprint, 217, 219);
    q        += 0.12f * ocean_foam_warp(q, 0.2f, footprint, 221, 222);
    float2 r  = float2(q.x * 0.8f - q.y * 0.6f, q.x * 0.6f + q.y * 0.8f);
    float2 s  = float2(q.x * 0.28f + q.y * 0.96f, q.y * 0.28f - q.x * 0.96f);

    float raft    = 0.95f * ocean_foam_band(r, 2.4f, footprint, 223)
                  + 0.62f * ocean_foam_band(s, 0.95f, footprint, 227)
                  + 0.36f * ocean_foam_band(q, 0.37f, footprint, 229)
                  + 0.22f * ocean_foam_band(r, 0.14f, footprint, 231)
                  + 0.14f * ocean_foam_band(s, 0.05f, footprint, 233);
    float level   = lerp(0.5f, -0.62f, density);
    float edge    = 0.07f + 0.3f * smoothstep(0.01f, 0.5f, footprint);
    float sheet   = smoothstep(level - edge, level + edge, raft);

    // threads run along the folds between the rafts, broken into short lengths
    float fold    = abs(ocean_foam_band(s, 1.3f, footprint, 235) + 0.45f * ocean_foam_band(r, 0.5f, footprint, 237));
    float width   = 0.018f + 0.05f * density + 0.25f * footprint;
    float broken  = smoothstep(-0.08f, 0.16f, ocean_foam_band(q, 1.7f, footprint, 239) + 0.5f * ocean_foam_band(r, 0.24f, footprint, 241));
    float threads = (1.0f - smoothstep(0.1f * width, width, fold)) * broken * smoothstep(0.03f, 0.2f, density) * (1.0f - smoothstep(0.06f, 0.3f, footprint));
    threads      *= smoothstep(-0.3f, 0.35f, ocean_foam_band(q, 0.11f, footprint, 247) + 0.6f * ocean_foam_band(s, 0.045f, footprint, 249) + 0.4f * (raft - level));

    // the film between the bubbles is thinner toward the edge of a raft
    float body    = saturate((raft - level) * 1.6f + density * 0.5f);
    // two sizes of bubble in uneven patches, one even lattice of them reads as scales
    float patchy  = saturate(0.5f + 1.6f * ocean_foam_band(s, 0.55f, footprint, 257) + 1.2f * ocean_foam_band(q, 0.16f, footprint, 259));
    float pores   = lerp(ocean_foam_pores(r / 0.019f, footprint / 0.019f, 243), ocean_foam_pores(s / 0.047f, footprint / 0.047f, 245), patchy * 0.6f);
    float bubbles = lerp(1.0f, 0.74f + 0.5f * pores, (1.0f - body) * patchy);
    // clots and thin spots keep a wide sheet from reading as paint
    float clots   = ocean_foam_band(s, 0.3f, footprint, 251) + 0.8f * ocean_foam_band(r, 0.085f, footprint, 253) + 0.7f * ocean_foam_band(q, 0.022f, footprint, 255);
    float cover   = max(sheet * saturate(lerp(0.66f, 0.97f, body) + 0.42f * clots), 0.5f * threads) * bubbles;
    return saturate(lerp(cover, mean, far));
}

float ocean_shore_foam_shape(OceanShore o, float2 world_xz, float footprint)
{
    // the foam is carried by the water and drawn out along the way the swell runs
    // the stretch axis must be the same everywhere, rotating world coordinates kilometres from the origin by the
    // sampled shore direction turns its filtering steps into jumps of the whole pattern
    return ocean_surf_lace(o.foam, world_xz + o.lace_offset, buffer_frame.ocean_shore_swell.xy, footprint);
}

#endif
