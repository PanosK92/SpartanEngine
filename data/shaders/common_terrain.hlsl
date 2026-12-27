/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_TERRAIN
#define SPARTAN_COMMON_TERRAIN

#include "common.hlsl"
#include "terrain_habitat.h"

// terrain surface evaluator
//
// the layer set lives in the bindless material table as a contiguous block, the surface material
// points at its base and every layer carries its own procedural rule. per pixel this file scores
// all layers against the baked heightfield analysis, keeps the highest weighted few, samples them
// with hex tiling or biplanar projection, and resolves them with a height blend.
//
// Raster and ray shaders share this evaluator. The caller supplies the derivatives.

// hex tiling, mikkelsen jcgt 2022
// soft blend, a high exponent paints a diamond waffle across mid distance hills
static const float terrain_hex_exponent          = 4.0f;
static const float terrain_hex_rotation_strength = 0.55f;
// the two tiling scales share no harmonics, so their repeats never line up, this takes over from the
// hex lattice where that stops and is the only thing breaking the repeat in the far field
static const float terrain_macro_scale_ratio = 8.7f;
static const float terrain_macro_fade_start  = 120.0f;
static const float terrain_macro_fade_end    = 600.0f;

// noise_perlin already scales its input by 0.1, so a wavelength of w meters needs 10 / w
//
// the perlin texture is 256 texels with blobs about eight texels across, so every octave below
// actually lands at a thirty second of the wavelength written against it, correcting that makes
// the per layer breakup low frequency enough to bias whole hillsides toward one layer, so the
// scale stays as it is until the breakup amplitude is reworked to match
static const float terrain_noise_rcp_scale = 10.0f;

static const uint terrain_layer_max_shader = 8;
static const uint terrain_layer_pick_max   = 4;

// rule domains, an edge at or past one of these means the rule does not bound that side
// slope is measured from horizontal so it can never leave zero to ninety degrees, the ceiling sits a
// hair under ninety so a rule written as ninety reads as open regardless of float rounding
static const float terrain_slope_domain_min  = 0.0f;
static const float terrain_slope_domain_max  = 1.5698f; // 89.94 degrees
static const float terrain_height_domain_min = -99999.0f;
static const float terrain_height_domain_max = 99999.0f;

// ramp widths, wide enough that a 25 m cell still holds a real mix instead of a hard isoline
static const float terrain_slope_feather_max  = 0.35f; // about 20 degrees
static const float terrain_height_feather_max = 6.0f;

// a height rule is an altitude contour, so a feather measured in metres of altitude is not what you
// see, what you see is its width along the ground and that shrinks as the ground steepens, six metres
// of altitude is about sixty metres across on a gentle slope and one metre across on a cliff, which is
// the knife edge, scaling the feather by the local gradient holds this width along the surface instead
static const float terrain_blend_width_world = 14.0f;
static const float terrain_gradient_max      = 8.0f; // about 83 degrees

// how far the projection switch is smeared either side of the biplanar threshold, a hard switch draws
// a razor line straight across every slope that happens to sit at the crossover
static const float terrain_biplanar_threshold = 0.55f;
static const float terrain_biplanar_feather   = 0.12f;

// threshold wobble, large enough to turn a slope contour into a coastline
static const float terrain_slope_jitter  = 0.22f; // about 13 degrees
static const float terrain_height_jitter = 4.0f;

// past this range the per layer detail work, hex tiling variants and the third and fourth picks, stops
// paying for itself
static const float terrain_detail_distance = 140.0f;
static const float terrain_detail_fade     = 140.0f;
// the interface between two layers is a different thing to the detail inside one, a layer patch is tens
// to hundreds of metres across so its boundary stays resolvable all the way out, collapsing to a single
// pick at the detail range is what turns the mid field into a hard edged patchwork
static const float terrain_blend_distance = 1800.0f;
static const float terrain_blend_fade     = 1400.0f;
// three anisotropic taps per layer, far hills fill the screen so the lattice has to die off before
// that, planar plus macro variation covers the repeat past this range
static const float terrain_hex_distance = 1200.0f;
static const float terrain_hex_fade     = 1000.0f;
// the lattice also stands down right around the camera, a tile is several metres across so the few that fit
// in the near field cannot read as a repeat, while the three way blend costs every map three taps and smears
// the texels that are actually being looked at, the plain projection is sharper, a third of the fetches, and
// it is the one height field the parallax march can walk, the lattice fades in past the reach of the march
static const float terrain_hex_near_start = 30.0f;
static const float terrain_hex_near_end   = 60.0f;

// parallax, the march runs out before the lattice comes in so the two never disagree about where a stone is
static const float terrain_parallax_fade_start = 8.0f;
static const float terrain_parallax_fade_end   = 18.0f;
// a layer only joins the march while it is one of the two leading picks, its share is its lead over the third
// one, so a layer entering or leaving the pair does so at zero and the height field never steps
static const float terrain_parallax_share_min  = 0.02f;

// bare ground between the grass pockets, the layer flagged for it scores this much in the heart of a clearing
// whatever its own rule says, and the cover that would have grown there gives up this share of its score
static const float terrain_clearing_score    = 1.6f;
static const float terrain_clearing_takeover = 0.64f;

// how hard the height maps steer a blend, in octaves of weight across the whole height range at a contrast of
// one, the taller texels of each layer win the interface so stones stand through soil instead of fading into it
static const float terrain_height_blend_gain = 6.0f;

// debug views, must match TerrainDebugView in terrain_layer.h
static const uint terrain_debug_off        = 0;
static const uint terrain_debug_weights    = 1;
static const uint terrain_debug_dominant   = 2;
static const uint terrain_debug_curvature  = 3;
static const uint terrain_debug_flow       = 4;
static const uint terrain_debug_occlusion  = 5;
static const uint terrain_debug_insolation = 6;
static const uint terrain_debug_deposition = 7;
static const uint terrain_debug_wear       = 8;
static const uint terrain_debug_talus      = 9;
static const uint terrain_debug_wetness    = 10;

//= analysis =====================================================================================

struct TerrainAnalysis
{
    float curvature;   // -1 convex ridge, +1 concave gully
    float flow;        // 0 dry divide, 1 channel
    float occlusion;   // 0 buried, 1 open sky
    float deposition;  // 0 bare, 1 thick sediment
    float wear;        // 0 untouched, 1 scoured bedrock
    float insolation;  // 0 permanently shaded, 1 baked
    float river;       // sediment coverage along carved channels
    float river_sand;  // how the sediment splits, 0 gravel, 1 sand
    float talus;       // 0 no scree, 1 scree fan
};

TerrainAnalysis terrain_analysis_neutral()
{
    TerrainAnalysis a;
    a.curvature   = 0.0f;
    a.flow        = 0.25f;
    a.occlusion   = 0.85f;
    a.deposition  = 0.3f;
    a.wear        = 0.3f;
    a.insolation  = 0.5f;
    a.river       = 0.0f;
    a.river_sand  = 0.57f;
    a.talus       = 0.2f;
    return a;
}

// the maps are stored in normalized terrain xz, world_mapping turns a world position into that
TerrainAnalysis terrain_sample_analysis(MaterialParameters surface, float3 position_world, float lod)
{
    if (!surface.terrain_has_maps())
    {
        return terrain_analysis_neutral();
    }

    float2 normalized = (position_world.xz - surface.terrain_world_mapping.xy) * surface.terrain_world_mapping.zw;

    // sample 0 sits at the world minimum and sample n-1 at the maximum, so the maps span n-1 intervals
    // while the texture spans n, rebasing onto the texel centres is what keeps this agreeing with the
    // cpu prop mask, which indexes the same maps as normalized * (n - 1)
    uint map_w;
    uint map_h;
    tex_terrain_map_a.GetDimensions(map_w, map_h);
    float2 map_size = float2(map_w, map_h);
    float2 uv       = (normalized * (map_size - 1.0f) + 0.5f) / map_size;

    float4 map_a = tex_terrain_map_a.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, lod);
    float4 map_b = tex_terrain_map_b.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, lod);

    TerrainAnalysis a;
    a.curvature   = map_a.r * 2.0f - 1.0f;
    a.flow        = map_a.g;
    a.occlusion   = map_a.b;
    a.deposition  = map_a.a;
    a.wear        = map_b.r;
    a.insolation  = map_b.g;
    a.river       = map_b.b;
    a.river_sand  = 0.57f;
    a.talus       = map_b.a;
    return a;
}

//= weights ======================================================================================

// low frequency fbm used to perturb every rule threshold, this is the single change that stops
// layer boundaries from reading as altitude contour lines
float terrain_jitter(float3 position_world, float seed)
{
    float2 p = position_world.xz * terrain_noise_rcp_scale;
    float n  = noise_perlin(p * (1.0f / 700.0f) + seed * 0.4f) * 1.1f; // 700 m
    n       += noise_perlin(p * (1.0f / 250.0f) + seed);               // 250 m
    n       += noise_perlin(p * (1.0f / 77.0f)  + seed * 1.7f) * 0.5f; //  77 m
    n       += noise_perlin(p * (1.0f / 24.0f)  + seed * 2.9f) * 0.25f;//  24 m
    return n / 2.85f;
}

// soft band, one at the centre and zero outside
//
// an edge sitting on the domain boundary is open and contributes nothing, without this a layer whose
// slope floor is zero scores half weight on perfectly flat ground, because the ramp is centred on the
// edge and half of it falls outside the domain, that is the one place the fallback layer should win
//
// the feather also comes from a closed span only, an open ended range has no meaningful width and
// feathering across it fades the layer out over its own open end
//
// a closed span feathers across its own width at most, past that the band peaks below one, which is
// harmless because the picks are normalized against each other, only their ratio decides the surface
float terrain_band(float value, float low, float high, float feather_max, float domain_min, float domain_max)
{
    bool open_low  = low  <= domain_min;
    bool open_high = high >= domain_max;

    float span    = (open_low || open_high) ? (feather_max * 2.0f) : (high - low);
    float feather = max(min(span, feather_max), 1e-4f);

    float rise = open_low  ? 1.0f : smoothstep(low  - feather, low  + feather, value);
    float fall = open_high ? 1.0f : 1.0f - smoothstep(high - feather, high + feather, value);
    return rise * fall;
}

float terrain_snow_weight(
    MaterialParameters surface,
    TerrainAnalysis    analysis,
    float3             position_world,
    float3             normal_world,
    float              jitter
)
{
    if (surface.terrain_snow_amount <= 0.0f)
    {
        return 0.0f;
    }

    // the snow line wanders, a straight one across a mountain range is an instant tell
    float snow_line = surface.terrain_snow_level + jitter * 70.0f;
    float altitude  = position_world.y - snow_line;
    float weight    = saturate(altitude / 130.0f);

    // steep faces shed, the exponent is what keeps cliffs bare while ledges hold
    weight *= pow(saturate(normal_world.y), 2.5f);

    // packs into concavities and crevices rather than sitting evenly
    weight *= lerp(0.55f, 1.15f, analysis.curvature * 0.5f + 0.5f);
    weight *= lerp(0.65f, 1.1f, 1.0f - analysis.occlusion);

    // windward faces get scoured down to the rock
    float3 wind        = buffer_frame.wind;
    float  wind_length = length(wind);
    if (wind_length > 0.001f)
    {
        weight *= lerp(1.0f, 0.4f, saturate(dot(normal_world, wind / wind_length)));
    }

    return weight * surface.terrain_snow_amount;
}

float terrain_layer_weight(
    MaterialParameters layer,
    MaterialParameters surface,
    TerrainAnalysis    analysis,
    float3             position_world,
    float3             normal_world,
    float              slope_radians,
    float              jitter,
    inout float        woodland
)
{
    float slope_jittered = slope_radians + jitter * terrain_slope_jitter;

    if (layer.terrain_layer_snow())
    {
        // the accumulation model sheds off steep faces on its own, the authored slope band still caps it
        float slope_band = terrain_band(
            slope_jittered,
            layer.terrain_slope_range.x,
            layer.terrain_slope_range.y,
            terrain_slope_feather_max,
            terrain_slope_domain_min,
            terrain_slope_domain_max
        );
        return terrain_snow_weight(surface, analysis, position_world, normal_world, jitter) * slope_band * layer.terrain_weight_bias;
    }

    // the height band is measured against sea level for the layers that care about the shore
    float height = position_world.y - (layer.terrain_layer_below_sea() ? surface.terrain_sea_level : 0.0f);

    float height_jittered = height + jitter * terrain_height_jitter;

    // altitude gained per metre travelled horizontally, the tangent of the slope, this is the factor
    // between a feather written in altitude and the width it actually covers on the ground
    float normal_y = max(normal_world.y, 0.125f);
    float gradient = min(sqrt(saturate(1.0f - normal_y * normal_y)) / normal_y, terrain_gradient_max);

    float height_feather = max(
        terrain_blend_width_world * gradient,
        terrain_height_feather_max * 0.25f
    );

    float weight = terrain_band(
        slope_jittered,
        layer.terrain_slope_range.x,
        layer.terrain_slope_range.y,
        terrain_slope_feather_max,
        terrain_slope_domain_min,
        terrain_slope_domain_max
    );
    weight *= terrain_band(
        height_jittered,
        layer.terrain_height_range.x,
        layer.terrain_height_range.y,
        height_feather,
        terrain_height_domain_min,
        terrain_height_domain_max
    );

    // Deposited sand and gravel also occur above the coastal altitude band.
    float sediment = layer.terrain_layer_sand() ? 4.2f * analysis.river_sand : (layer.terrain_talus_influence > 0.0f ? 4.2f * (1.0f - analysis.river_sand) : 0.0f);
    if (weight <= 0.0f)
    {
        return analysis.river * sediment;
    }

    if ((layer.terrain_flags & 192u) != 0u)
    {
        // The habitat field is identical for all layers at this point. Evaluate it on first use.
        [branch]
        if (woodland < 0.0f)
        {
            woodland = habitat_woodland(position_world.x, position_world.z,
                position_world.y - surface.terrain_sea_level, slope_radians * 57.2957795f,
                analysis.insolation, analysis.deposition);
        }
        if ((layer.terrain_flags & 64u) != 0u) weight *= woodland;
        if ((layer.terrain_flags & 128u) != 0u) weight *= 1.0f - woodland * 0.8f;
    }

    // every influence is a signed push around neutral, summed then applied multiplicatively so a
    // layer that scores zero on the bands can never be resurrected by a strong analysis channel
    float push = 0.0f;
    push += layer.terrain_curvature_influence  * analysis.curvature;
    push += layer.terrain_flow_influence       * (analysis.flow       * 2.0f - 1.0f);
    push += layer.terrain_occlusion_influence  * (1.0f - analysis.occlusion * 2.0f);
    push += layer.terrain_insolation_influence * (analysis.insolation * 2.0f - 1.0f);
    push += layer.terrain_wear_influence       * (analysis.wear       * 2.0f - 1.0f);
    push += layer.terrain_deposition_influence * (analysis.deposition * 2.0f - 1.0f);
    push += layer.terrain_talus_influence      * (analysis.talus      * 2.0f - 1.0f);

    // the influences bias a layer, they must not decide it, an unclamped sum of seven signed channels
    // fed into exp2 lets a layer with strong influences outscore the slope and height rules by an order
    // of magnitude, which is how gravel ends up on flat ground it has no business being on
    float score = weight * exp2(clamp(push, -1.0f, 1.0f) * 1.25f) * layer.terrain_weight_bias;
    return lerp(score, sediment, analysis.river);
}

// Sand stays visibly granular when wet. Flow-map basins at sea level must not
// turn an entire beach into the same near-black mirror used for inland pools.
// With surf, the sand darkens where the swash last ran and dries within seconds of it draining.
float terrain_coastal_wetness(float3 position_world, float3 normal_world)
{
    if (buffer_frame.ocean_enabled < 0.5f) return 0.0f;
    float altitude = position_world.y - buffer_frame.ocean_sea_level;
    float flat     = smoothstep(0.75f, 0.95f, normal_world.y);
    if (buffer_frame.ocean_shore_wave.w > 0.5f && altitude < 3.0f)
        return ocean_shore_evaluate(position_world.xz, ocean_shore_time(0.0f)).wet * flat;
    return (1.0f - smoothstep(0.15f, 1.25f, altitude)) * flat;
}

// the back of a beach is loose dry soil and grit, without water on it nothing there is smooth enough to shine
float terrain_coastal_dry_roughness(float3 position_world, float roughness)
{
    float coast = buffer_frame.ocean_enabled < 0.5f ? 0.0f : 1.0f - smoothstep(6.0f, 12.0f, position_world.y - buffer_frame.ocean_sea_level);
    return max(roughness, 0.92f * coast);
}

// the same with the standing film, a mirror of water the swash leaves for the first seconds after it drains
float terrain_coastal_wetness(float3 position_world, float3 normal_world, float footprint, out float film, out float froth)
{
    film  = 0.0f;
    froth = 0.0f;
    if (buffer_frame.ocean_enabled < 0.5f) return 0.0f;
    float altitude = position_world.y - buffer_frame.ocean_sea_level;
    float flat     = smoothstep(0.75f, 0.95f, normal_world.y);
    if (buffer_frame.ocean_shore_wave.w > 0.5f && altitude < 3.0f)
    {
        OceanShore o = ocean_shore_evaluate(position_world.xz, ocean_shore_time(0.0f));
        film  = o.film * flat;
        froth = ocean_surf_lace(o.froth, position_world.xz + o.lace_offset, buffer_frame.ocean_shore_swell.xy, footprint) * flat;
        return o.wet * flat;
    }
    return (1.0f - smoothstep(0.15f, 1.25f, altitude)) * flat;
}

uint terrain_sand_hash(int2 cell)
{
    uint h = (asuint(cell.x) * 0x8da6b343u) ^ (asuint(cell.y) * 0xd8163841u);
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}

float terrain_sand_noise(float2 p)
{
    float2 i = floor(p);
    float2 f = p - i;
    float2 u = f * f * (3.0f - 2.0f * f);
    int2 c   = int2(i);
    float a  = (terrain_sand_hash(c)              & 0xffffu) / 65535.0f;
    float b  = (terrain_sand_hash(c + int2(1, 0)) & 0xffffu) / 65535.0f;
    float d  = (terrain_sand_hash(c + int2(0, 1)) & 0xffffu) / 65535.0f;
    float e  = (terrain_sand_hash(c + int2(1, 1)) & 0xffffu) / 65535.0f;
    return lerp(lerp(a, b, u.x), lerp(d, e, u.x), u.y);
}

// loose quartz with dark lithic and white shell grains, the ripples the wind combs into the dry beach and the
// glints of grain facets, every scale fades out once a pixel covers several of it so nothing shimmers
// dry is 0 where the swash keeps the sand saturated, ripples and glints only live on the dry beach
void terrain_sand_detail(float3 position_world, float3 dpdx, float3 dpdy, float sand, float dry, inout float3 albedo, inout float roughness, inout float3 gradient)
{
    float footprint = max(max(length(dpdx), length(dpdy)), 1e-5f);

    // the layer texture is an orange ochre, the ionian beaches are pale golden quartz and shell
    float3 tint   = float3(1.0f, 0.8f, 0.56f);
    float  lum    = max(luminance(albedo), 0.2f);
    albedo        = lerp(albedo, tint * (lum / luminance(tint)), sand * 0.7f);

    // grains are sorted by the swash into patches of finer and coarser, darker sand
    float2 p       = position_world.xz;
    float sorting  = terrain_sand_noise(p / 0.35f) * 0.6f + terrain_sand_noise(p / 1.7f) * 0.4f;
    albedo        *= lerp(1.0f, lerp(0.86f, 1.08f, sorting), sand);

    // wind ripples, crests across the wind with a gentle windward back and a steeper lee face
    float2 wind     = buffer_frame.wind.xz;
    float  wind_len = length(wind);
    float2 along    = wind_len > 0.01f ? wind / wind_len : float2(0.89f, 0.45f);
    float  ripple_fade = (1.0f - smoothstep(0.015f, 0.04f, footprint)) * dry * sand;
    if (ripple_fade > 0.0f)
    {
        // three trains a few degrees and a few millimetres of wavelength apart, a single train draws
        // endless parallel lines that read as tyre tracks, where three drift out of step the crests
        // pinch out and fork, spread them much wider than this and the field turns into cross hatching
        static const float3 angle      = float3(-0.07f, 0.0f, 0.09f);     // radians off the wind
        static const float3 wavelength = float3(0.124f, 0.133f, 0.145f);  // metres
        static const float3 share      = float3(0.4f, 0.35f, 0.25f);
        static const float  skew       = 0.45f;   // how far the crest leans downwind
        static const float  amplitude  = 0.0055f; // metres either side of the mean

        // the trains share one slow phase wander, under a cycle over a couple of metres, so the crests meander
        float  wander  = (terrain_sand_noise(p / 0.9f) - 0.5f) * 2.0f + (terrain_sand_noise(p / 2.7f) - 0.5f) * 3.0f;
        float  height  = 0.0f;
        float2 slope   = 0.0f;
        for (uint i = 0; i < 3; i++)
        {
            float  s, c;
            sincos(angle[i], s, c);
            float2 direction = float2(along.x * c - along.y * s, along.x * s + along.y * c);
            float  k         = PI2 / wavelength[i];
            float  phase     = dot(p, direction) * k + wander + i * 2.1f;
            float  skewed    = phase - skew * sin(phase);
            height          += share[i] * sin(skewed);
            slope           += direction * (share[i] * cos(skewed) * (1.0f - skew * cos(phase)) * k);
        }

        // the wind leaves some of the beach combed and some of it smooth
        float  combed = lerp(0.25f, 1.0f, smoothstep(0.25f, 0.65f, terrain_sand_noise(p / 2.1f + 3.1f))) * ripple_fade;
        gradient     += float3(slope.x, 0.0f, slope.y) * amplitude * combed;
        // finer sand settles in the troughs, the coarse grains ride the crests
        albedo       *= lerp(1.0f, lerp(0.93f, 1.04f, height * 0.5f + 0.5f), combed);
    }

    // single grains, about 3 mm, resolved only up close
    float grain_fade = (1.0f - smoothstep(0.0025f, 0.009f, footprint)) * sand;
    if (grain_fade > 0.0f)
    {
        float2 q = p - floor(p / 32.0f) * 32.0f;
        uint  h  = terrain_sand_hash(int2(floor(q / 0.003f)));
        float r0 = (h & 0xffffu) / 65535.0f;
        float r1 = (h >> 16) / 65535.0f;
        float3 grain = lerp(0.84f, 1.14f, r1).xxx * lerp(float3(1.04f, 0.98f, 0.92f), float3(0.96f, 1.0f, 1.04f), r1);
        grain        = r0 < 0.05f ? float3(0.3f, 0.27f, 0.25f) : grain;
        grain        = r0 > 0.94f ? float3(1.3f, 1.27f, 1.2f) : grain;
        albedo      *= lerp(1.0f, grain, grain_fade);

        // a few percent of the grains are quartz faces turned toward the sun
        float glint  = r0 > 0.5f && r0 < 0.53f ? 1.0f : 0.0f;
        float2 tilt  = float2(r1, frac(r1 * 37.1f)) * 2.0f - 1.0f;
        gradient    += float3(tilt.x, 0.0f, tilt.y) * 0.6f * glint * grain_fade * dry;
        roughness    = lerp(roughness, 0.12f, glint * grain_fade * dry);
    }
}

struct TerrainLayerPick
{
    uint  index[terrain_layer_pick_max];  // bindless material index of the layer
    float weight[terrain_layer_pick_max]; // normalized across the picks
    uint  count;
};

// score every layer, keep the highest weighted few and renormalize, the layers that lost their
// place hand their weight to the winners which is what makes a missing folder harmless
// clearing is how deep the point sits in the bare ground between grass pockets, only the raster pass knows
// the pocket field, every other caller passes zero and gets the rules alone
TerrainLayerPick terrain_pick_layers(
    MaterialParameters surface,
    TerrainAnalysis    analysis,
    float3             position_world,
    float3             normal_world,
    float              slope_radians,
    float              clearing,
    bool               winner_only = false
)
{
    TerrainLayerPick pick;
    pick.count = 0;

    [unroll]
    for (uint clear_index = 0; clear_index < terrain_layer_pick_max; clear_index++)
    {
        pick.index[clear_index]  = surface.terrain_layer_base;
        pick.weight[clear_index] = 0.0f;
    }

    uint layer_count = min(surface.terrain_layer_count, terrain_layer_max_shader);
    if (layer_count == 0)
    {
        return pick;
    }

    uint  keep   = winner_only ? 1u : clamp(surface.terrain_layer_quality(), 1u, terrain_layer_pick_max);
    float jitter = terrain_jitter(position_world, 0.0f);
    // Separate the patches visible at boot scale before choosing the
    // parallax pair. The same patches then drive relief, colour and normals.
    float2 eye_offset = position_world.xz - buffer_frame.camera_position.xz;
    float patch_weight = 1.0f - smoothstep(8.0f * 8.0f, 24.0f * 24.0f, dot(eye_offset, eye_offset));

    // snow lies over a clearing like it lies over everything else
    if (clearing > 0.0f)
    {
        clearing *= 1.0f - saturate(terrain_snow_weight(surface, analysis, position_world, normal_world, jitter) * 4.0f);
    }

    // Keep the sorted winners as each score is produced. Constant-index slots
    // avoid repeatedly scanning and dynamically indexing the full score array.
    float rejected = 0.0f;
    float woodland = -1.0f;
    [loop]
    for (uint i = 0; i < layer_count; i++)
    {
        uint layer_index = surface.terrain_layer_base + i * surface.terrain_layer_stride;
        MaterialParameters layer = material_parameters[NonUniformResourceIndex(layer_index)];

        // zero-bias layers can never win, skip the slope/height/analysis work
        if (layer.terrain_weight_bias <= 0.0f && !layer.terrain_layer_snow())
        {
            continue;
        }

        float score = terrain_layer_weight(
            layer,
            surface,
            analysis,
            position_world,
            normal_world,
            slope_radians,
            jitter,
            woodland
        );

        // Sparse grass exposes litter in woodland. The woodland score already
        // contains the habitat mask, so let it compete with the bare soil.
        if (clearing > 0.0f && !layer.terrain_layer_snow())
        {
            if (layer.terrain_layer_clearing())
                score = max(score, clearing * terrain_clearing_score * layer.terrain_weight_bias);
            else if ((layer.terrain_flags & 64u) == 0u)
                score *= 1.0f - clearing * terrain_clearing_takeover;
        }

        // A distant single-layer hit needs only the winner. Outside the patch
        // range, breakup can amplify an unpainted layer by at most 1.45.
        if (winner_only && patch_weight == 0.0f && (layer.terrain_flags & (1u << 18)) == 0u &&
            score * 1.451f < pick.weight[0])
            continue;

        // per layer noise so the isoline grows fingers instead of tracing a slope contour
        if (score > 0.0f)
        {
            float breakup = terrain_jitter(position_world, 3.1f + (float)i * 2.3f);
            score *= lerp(0.55f, 1.45f, saturate(breakup * 0.5f + 0.5f));
            if (patch_weight > 0.0f && layer.has_texture_height() && !layer.terrain_layer_snow() && !layer.terrain_layer_sand())
            {
                float2 offset = float2(1.37f, 3.81f) * float(i);
                float patches = noise_perlin(position_world.xz * 0.43f + offset);
                float edge = noise_perlin(position_world.zx * 1.91f - offset);
                score *= exp2((1.65f * patches + 0.82f * edge) * patch_weight * layer.terrain_blend_contrast);
            }
        }
        if ((layer.terrain_flags & (1u << 18)) != 0)
        {
            float2 uv = saturate((position_world.xz - surface.terrain_world_mapping.xy) * surface.terrain_world_mapping.zw);
            // Mask endpoints coincide with the terrain bounds (Terrain::paint_resolution).
            uv = (uv * 511.0f + 0.5f) / 512.0f;
            uint mask = layer.texture_indices[material_texture_index_packed + 1];
            float paint = material_textures[NonUniformResourceIndex(mask)].SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0).r;
            score += paint / max(1.0f - paint, 0.0001f);
        }
        if (score > 0.0f)
        {
            pick.count = min(pick.count + 1u, keep);
            [unroll] for (uint slot = 0u; slot < terrain_layer_pick_max; ++slot)
            {
                if (slot < keep && (score > pick.weight[slot] ||
                    (score > 0.0f && score == pick.weight[slot] && layer_index < pick.index[slot])))
                {
                    float displaced_score = pick.weight[slot];
                    uint displaced_index = pick.index[slot];
                    pick.weight[slot] = score;
                    pick.index[slot] = layer_index;
                    score = displaced_score;
                    layer_index = displaced_index;
                }
            }
            rejected = max(rejected, score);
        }
    }

    // nothing scored, fall back to layer zero so the terrain is never untextured
    if (pick.count == 0)
    {
        pick.index[0]  = surface.terrain_layer_base;
        pick.weight[0] = 1.0f;
        pick.count     = 1;
        return pick;
    }

    // the selection is a rank cut, and a rank cut is a step, the layer that just lost its slot walks
    // off with the weight it held and the one that took it walks on with the same amount, which is
    // exactly the knife edge, subtracting the highest rejected score pins both sides of that swap to
    // zero so a layer fades in as it climbs the ranking instead of appearing at full strength
    float total = 0.0f;
    [unroll]
    for (uint n = 0; n < terrain_layer_pick_max; n++)
    {
        pick.weight[n] = max(pick.weight[n] - rejected, 0.0f);
        total         += pick.weight[n];
    }

    // every kept layer tied the cut exactly, rare enough to just hand the pixel to the winner
    if (total <= 0.0f)
    {
        pick.weight[0] = 1.0f;
        total          = 1.0f;
    }

    float inverse_total = 1.0f / total;
    [unroll]
    for (uint m = 0; m < terrain_layer_pick_max; m++)
    {
        pick.weight[m] *= inverse_total;
    }

    return pick;
}

TerrainLayerPick terrain_pick_layers(
    MaterialParameters surface,
    TerrainAnalysis    analysis,
    float3             position_world,
    float3             normal_world,
    float              slope_radians
)
{
    return terrain_pick_layers(surface, analysis, position_world, normal_world, slope_radians, 0.0f);
}

//= hex tiling ===================================================================================

// integer bit mix, a multi kilometre terrain pushes lattice indices into the thousands, where the
// usual frac(sin(x) * large) hash has no entropy left in fp32 and every site gets the same offset
uint terrain_hash_bits(int2 vertex)
{
    uint h = asuint(vertex.x) * 0x9E3779B1u ^ asuint(vertex.y) * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2545F491u;
    h ^= h >> 13;
    h *= 0xC2B2AE35u;
    h ^= h >> 16;
    return h;
}

// per site uv offset, the two halves of one mix are independent enough to use as a pair
float2 terrain_hash2(int2 vertex)
{
    uint h = terrain_hash_bits(vertex);
    return float2(h & 0xFFFFu, (h >> 16) & 0xFFFFu) * (1.0f / 65536.0f);
}

// hex lattice barycentrics, the three nearest lattice sites and their coverage
void terrain_hex_lattice(float2 uv, out float3 weights, out int2 vertex1, out int2 vertex2, out int2 vertex3)
{
    uv *= 3.4641016f; // 2 * sqrt(3)

    // must stay the exact inverse of terrain_hex_center's matrix, a transposed pair still produces a
    // lattice but the reconstructed centre drifts with distance and shears the texture into streaks
    const float2x2 grid_to_skewed = float2x2(1.0f, -0.57735027f, 0.0f, 1.15470054f);
    float2 skewed                 = mul(grid_to_skewed, uv);

    int2 base   = int2(floor(skewed));
    float3 temp = float3(frac(skewed), 0.0f);
    temp.z      = 1.0f - temp.x - temp.y;

    if (temp.z > 0.0f)
    {
        weights = float3(temp.z, temp.y, temp.x);
        vertex1 = base;
        vertex2 = base + int2(0, 1);
        vertex3 = base + int2(1, 0);
    }
    else
    {
        weights = float3(-temp.z, 1.0f - temp.y, 1.0f - temp.x);
        vertex1 = base + int2(1, 1);
        vertex2 = base + int2(1, 0);
        vertex3 = base + int2(0, 1);
    }
}

float2 terrain_hex_center(int2 vertex)
{
    const float2x2 inverse_skew = float2x2(1.0f, 0.5f, 0.0f, 1.0f / 1.15470054f);
    return mul(inverse_skew, float2(vertex)) / 3.4641016f;
}

float2x2 terrain_hex_rotation(int2 vertex, float strength)
{
    // hashed so the angle stays uniform however far out the site sits, deriving it from
    // vertex.x * vertex.y and folding with fmod quantizes as soon as the product outgrows fp32
    uint  h     = terrain_hash_bits(vertex + int2(0x51, 0x2D));
    float angle = (float(h >> 8) * (1.0f / 16777216.0f) * PI2 - PI) * strength;

    float c = cos(angle);
    float s = sin(angle);
    return float2x2(c, -s, s, c);
}

// samplegrad without hardware af picks the mip from the stretched axis, so grazing ground
// a few metres out collapses to a single colour. cap at 16x, the same ratio the sampler uses
void terrain_limit_aniso(inout float2 duvdx, inout float2 duvdy)
{
    float lx    = length(duvdx);
    float ly    = length(duvdy);
    float minor = max(min(lx, ly), 1e-6f);
    float major = max(lx, ly);
    const float max_aniso = 16.0f;
    if (major > minor * max_aniso)
    {
        float scale = (minor * max_aniso) / major;
        if (lx > ly)
        {
            duvdx *= scale;
        }
        else
        {
            duvdy *= scale;
        }
    }
}

struct TerrainHexSetup
{
    float3   weights;
    float2x2 rotation[3];
    float2   uv[3];
    float2   duvdx[3];
    float2   duvdy[3];
};

// the lattice, rotations and offsets are shared by every map of a layer, so resolve them once and
// reuse them for albedo, normal and packed
TerrainHexSetup terrain_hex_setup(float2 uv, float2 duvdx, float2 duvdy)
{
    terrain_limit_aniso(duvdx, duvdy);

    float3 weights;
    int2 vertex1, vertex2, vertex3;
    terrain_hex_lattice(uv, weights, vertex1, vertex2, vertex3);

    float2x2 rotation1 = terrain_hex_rotation(vertex1, terrain_hex_rotation_strength);
    float2x2 rotation2 = terrain_hex_rotation(vertex2, terrain_hex_rotation_strength);
    float2x2 rotation3 = terrain_hex_rotation(vertex3, terrain_hex_rotation_strength);

    float2 center1 = terrain_hex_center(vertex1);
    float2 center2 = terrain_hex_center(vertex2);
    float2 center3 = terrain_hex_center(vertex3);

    TerrainHexSetup setup;
    // All channels of a surface scan must pick the same stones at the same
    // sites. Luminance weighting each map independently separated the detail.
    float3 w = pow(max(0.0f, weights), terrain_hex_exponent);
    setup.weights = w / max(w.x + w.y + w.z, 1e-6f);
    setup.rotation[0] = rotation1;
    setup.rotation[1] = rotation2;
    setup.rotation[2] = rotation3;

    setup.uv[0] = mul(uv - center1, rotation1) + center1 + terrain_hash2(vertex1);
    setup.uv[1] = mul(uv - center2, rotation2) + center2 + terrain_hash2(vertex2);
    setup.uv[2] = mul(uv - center3, rotation3) + center3 + terrain_hash2(vertex3);

    setup.duvdx[0] = mul(duvdx, rotation1);
    setup.duvdx[1] = mul(duvdx, rotation2);
    setup.duvdx[2] = mul(duvdx, rotation3);

    setup.duvdy[0] = mul(duvdy, rotation1);
    setup.duvdy[1] = mul(duvdy, rotation2);
    setup.duvdy[2] = mul(duvdy, rotation3);

    return setup;
}

float4 terrain_hex_sample(TerrainHexSetup setup, uint texture_index)
{
    float4 tap0 = material_textures[NonUniformResourceIndex(texture_index)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), setup.uv[0], setup.duvdx[0], setup.duvdy[0]);
    float4 tap1 = material_textures[NonUniformResourceIndex(texture_index)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), setup.uv[1], setup.duvdx[1], setup.duvdy[1]);
    float4 tap2 = material_textures[NonUniformResourceIndex(texture_index)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), setup.uv[2], setup.duvdx[2], setup.duvdy[2]);

    return setup.weights.x * tap0 + setup.weights.y * tap1 + setup.weights.z * tap2;
}

//= biplanar =====================================================================================

struct TerrainBiplanarSetup
{
    int3   axis_major;
    int3   axis_median;
    float2 weights;
    float2 uv[2];
    float2 duvdx[2];
    float2 duvdy[2];
};

// quilez biplanar, only the two dominant axes are fetched, which is what removes the vertical
// smear on cliff faces without paying for a third projection nobody can see
TerrainBiplanarSetup terrain_biplanar_setup(float3 position, float3 normal, float3 dpdx, float3 dpdy, float sharpness)
{
    float3 n = abs(normal);

    int3 major = (n.x > n.y && n.x > n.z) ? int3(0, 1, 2) :
                 (n.y > n.z)              ? int3(1, 2, 0) :
                                            int3(2, 0, 1);
    int3 minor = (n.x <= n.y && n.x <= n.z) ? int3(0, 1, 2) :
                 (n.y <= n.z)               ? int3(1, 2, 0) :
                                            int3(2, 0, 1);
    int3 median = 3 - minor - major;

    // Match the planar XZ footprint on the upper face through the transition.
    if (major.x == 1)
        major = int3(1, 0, 2);
    if (median.x == 1)
        median = int3(1, 0, 2);

    TerrainBiplanarSetup setup;
    setup.axis_major  = major;
    setup.axis_median = median;

    setup.uv[0]  = float2(position[major.y],  position[major.z]);
    setup.uv[1]  = float2(position[median.y], position[median.z]);
    setup.duvdx[0] = float2(dpdx[major.y],  dpdx[major.z]);
    setup.duvdx[1] = float2(dpdx[median.y], dpdx[median.z]);
    setup.duvdy[0] = float2(dpdy[major.y],  dpdy[major.z]);
    setup.duvdy[1] = float2(dpdy[median.y], dpdy[median.z]);
    terrain_limit_aniso(setup.duvdx[0], setup.duvdy[0]);
    terrain_limit_aniso(setup.duvdx[1], setup.duvdy[1]);

    // local support, the remap is what keeps the two weights from bleeding across the whole sphere
    float2 w      = float2(n[major.x], n[median.x]);
    w             = saturate((w - 0.5773f) / (1.0f - 0.5773f));
    w             = pow(w, sharpness / 8.0f);
    setup.weights = w / max(w.x + w.y, 1e-6f);

    return setup;
}

float4 terrain_biplanar_sample(TerrainBiplanarSetup setup, uint texture_index)
{
    float4 tap0 = material_textures[NonUniformResourceIndex(texture_index)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), setup.uv[0], setup.duvdx[0], setup.duvdy[0]);
    float4 tap1 = material_textures[NonUniformResourceIndex(texture_index)].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), setup.uv[1], setup.duvdx[1], setup.duvdy[1]);
    return setup.weights.x * tap0 + setup.weights.y * tap1;
}

//= surface gradients ============================================================================

// a tangent space normal expressed as a height gradient, mikkelsen's surface gradient framework
// gradients from different projections and different layers can be summed directly, which is what
// lets planar and biplanar layers share one resolve at the end
float2 terrain_normal_to_gradient(float3 tangent_normal)
{
    // reconstruct z for the two channel bc5 normal maps the material system produces
    float3 n = tangent_normal;
    n.xy     = n.xy * 2.0f - 1.0f;
    n.z      = fast_sqrt(max(0.0f, 1.0f - dot(n.xy, n.xy)));
    return -n.xy / max(n.z, 1e-3f);
}

// gradient for a planar world xz projection, u runs along world x and v along world z
float3 terrain_gradient_planar(float2 gradient)
{
    return float3(gradient.x, 0.0f, gradient.y);
}

// gradient for one of the biplanar projections, the sampled axes map straight onto world axes
float3 terrain_gradient_axis(float2 gradient, int3 axis)
{
    float3 world = 0.0f;
    world[axis.y] = gradient.x;
    world[axis.z] = gradient.y;
    return world;
}

// project the accumulated gradient onto the surface tangent plane and tilt the geometric normal
float3 terrain_resolve_normal(float3 geometric_normal, float3 gradient, float intensity)
{
    float3 surface_gradient = gradient - dot(gradient, geometric_normal) * geometric_normal;
    return normalize(geometric_normal - surface_gradient * intensity);
}

//= surface ======================================================================================

struct TerrainSurface
{
    float3 albedo;
    float3 normal;    // world space
    float  roughness;
    float  metalness;
    float  occlusion;
    float  height;    // resolved blend height, drives tessellation displacement
    float  wetness;
    float  sand;      // weight of layers flagged as sand
};

// the height field the parallax march walks, the two leading picks blended into one surface
// each layer says how many metres its height map spans, so the blend is done in metres and then normalized,
// a pebble bed meeting bedrock ramps from one relief to the other instead of tearing along the boundary
struct TerrainParallax
{
    uint  texture_index[2]; // packed map of each layer, alpha carries height
    float tiling[2];        // layer uv per terrain uv
    float share[2];         // weight of each layer in the normalized height, they sum to one
    float depth;            // metres between the lowest and the highest point of the blended field
    uint  axis;             // projection normal, 1 for ground and 0 or 2 for cliff faces
};

float2 terrain_parallax_project(float3 v, uint axis)
{
    return axis == 1u ? v.xz : (axis == 0u ? v.yz : v.xy);
}

float terrain_parallax_layer_depth(MaterialParameters layer)
{
    return (layer.terrain_layer_pom() && layer.has_texture_height()) ? layer.height : 0.0f;
}

TerrainParallax terrain_parallax_setup(TerrainLayerPick pick, float3 normal_world)
{
    TerrainParallax parallax;
    parallax.texture_index[0] = 0;
    parallax.texture_index[1] = 0;
    parallax.tiling[0]        = 1.0f;
    parallax.tiling[1]        = 1.0f;
    parallax.share[0]         = 1.0f;
    parallax.share[1]         = 0.0f;
    parallax.depth            = 0.0f;
    parallax.axis             = 1u;

    if (pick.count == 0)
    {
        return parallax;
    }

    MaterialParameters layer0 = material_parameters[NonUniformResourceIndex(pick.index[0])];
    MaterialParameters layer1 = material_parameters[NonUniformResourceIndex(pick.index[1])];

    // the picks are sorted, so the lead over the third one is never negative
    float third   = pick.count > 2 ? pick.weight[2] : 0.0f;
    float weight0 = max(pick.weight[0] - third, 0.0f);
    float weight1 = pick.count > 1 ? max(pick.weight[1] - third, 0.0f) : 0.0f;

    float metres0 = weight0 * terrain_parallax_layer_depth(layer0);
    float metres1 = weight1 * terrain_parallax_layer_depth(layer1);
    float metres  = metres0 + metres1;
    if (metres <= 0.0f)
    {
        return parallax;
    }

    parallax.texture_index[0] = get_material_texture_index(pick.index[0], material_texture_index_packed);
    parallax.texture_index[1] = get_material_texture_index(pick.index[1], material_texture_index_packed);
    parallax.tiling[0]        = layer0.terrain_tiling_scale;
    parallax.tiling[1]        = layer1.terrain_tiling_scale;
    parallax.share[0]         = metres0 / metres;
    parallax.share[1]         = metres1 / metres;

    // A steep cliff uses the dominant projection of the same biplanar scan.
    // Fade at projection ties so each pixel only pays for one height march.
    float3 n = abs(normal_world);
    float layer_support = max(weight0 + weight1, 1e-5f);
    if (n.y < terrain_biplanar_threshold && layer0.terrain_layer_biplanar())
    {
        float side = 1.0f - smoothstep(terrain_biplanar_threshold - terrain_biplanar_feather, terrain_biplanar_threshold, n.y);
        side *= smoothstep(0.0f, 0.18f, abs(n.x - n.z));
        parallax.axis     = n.x > n.z ? 0u : 2u;
        parallax.share[0] = 1.0f;
        parallax.share[1] = 0.0f;
        parallax.depth    = metres0 * side / layer_support;
    }
    else
    {
        float ground = smoothstep(terrain_biplanar_threshold, terrain_biplanar_threshold + terrain_biplanar_feather, n.y);
        parallax.depth = metres * ground / layer_support;
    }

    return parallax;
}

// normalized height of the blended field at a terrain uv, the second layer is only fetched while it has a say
float terrain_parallax_height(TerrainParallax parallax, float4 origin, float2 offset, float2 duvdx, float2 duvdy)
{
    float height = 0.0f;
    if (parallax.share[0] > terrain_parallax_share_min)
    {
        height += parallax.share[0] * material_textures[NonUniformResourceIndex(parallax.texture_index[0])]
            .SampleGrad(GET_SAMPLER(sampler_bilinear_wrap), origin.xy + offset * parallax.tiling[0], duvdx * parallax.tiling[0], duvdy * parallax.tiling[0]).a;
    }
    // Keep the optional second texture lookup inside the branch throughout the height march.
    [branch]
    if (parallax.share[1] > terrain_parallax_share_min)
    {
        height += parallax.share[1] * material_textures[NonUniformResourceIndex(parallax.texture_index[1])]
            .SampleGrad(GET_SAMPLER(sampler_bilinear_wrap), origin.zw + offset * parallax.tiling[1], duvdx * parallax.tiling[1], duvdy * parallax.tiling[1]).a;
    }
    return height;
}

// one layer resolved into albedo, a world space gradient and orm
struct TerrainLayerSample
{
    float4 albedo;
    float3 gradient;
    float3 orm;    // occlusion, roughness, metalness
    float  height;
};

// one method's raw maps, albedo is still encoded, packed and gradient are ready to blend
struct TerrainMapFetch
{
    float4 albedo;
    float4 packed;
    float3 gradient;
};

TerrainMapFetch terrain_fetch_biplanar(
    uint               layer_index,
    MaterialParameters layer,
    float3             position_world,
    float3             dpdx,
    float3             dpdy,
    float3             normal_world
)
{
    TerrainMapFetch fetch;
    fetch.gradient = 0.0f;

    // Planar UVs already include the terrain's base repeats per metre.
    // Apply that scale here too, since these projections start in world space.
    float base_scale           = buffer_frame.terrain_blend_tiling;
    float scale                = layer.terrain_tiling_scale * (base_scale > 0.0f ? base_scale : 1.0f);
    TerrainBiplanarSetup setup = terrain_biplanar_setup(
        position_world * scale, normal_world, dpdx * scale, dpdy * scale, 8.0f
    );

    fetch.albedo = terrain_biplanar_sample(setup, get_material_texture_index(layer_index, material_texture_index_albedo));
    fetch.packed = terrain_biplanar_sample(setup, get_material_texture_index(layer_index, material_texture_index_packed));

    if (layer.has_texture_normal())
    {
        float4 normal0 = material_textures[NonUniformResourceIndex(get_material_texture_index(layer_index, material_texture_index_normal))].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), setup.uv[0], setup.duvdx[0], setup.duvdy[0]);
        float4 normal1 = material_textures[NonUniformResourceIndex(get_material_texture_index(layer_index, material_texture_index_normal))].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), setup.uv[1], setup.duvdx[1], setup.duvdy[1]);

        fetch.gradient  = terrain_gradient_axis(terrain_normal_to_gradient(normal0.xyz), setup.axis_major)  * setup.weights.x;
        fetch.gradient += terrain_gradient_axis(terrain_normal_to_gradient(normal1.xyz), setup.axis_median) * setup.weights.y;
        fetch.gradient *= layer.normal;
    }

    return fetch;
}

TerrainMapFetch terrain_fetch_hex(
    uint               layer_index,
    MaterialParameters layer,
    float2             uv,
    float2             duvdx,
    float2             duvdy
)
{
    TerrainMapFetch fetch;
    fetch.gradient = 0.0f;

    float2 layer_uv       = uv * layer.terrain_tiling_scale;
    TerrainHexSetup setup = terrain_hex_setup(layer_uv, duvdx * layer.terrain_tiling_scale, duvdy * layer.terrain_tiling_scale);

    fetch.albedo = terrain_hex_sample(setup, get_material_texture_index(layer_index, material_texture_index_albedo));
    fetch.packed = terrain_hex_sample(setup, get_material_texture_index(layer_index, material_texture_index_packed));

    if (layer.has_texture_normal())
    {
        // We rotate each site's coordinates as a row vector. Transform each
        // sampled height gradient back as a column vector before blending.
        uint normal_index = get_material_texture_index(layer_index, material_texture_index_normal);
        float2 gradient = 0.0f;
        [unroll]
        for (uint i = 0; i < 3; ++i)
        {
            float3 n = material_textures[NonUniformResourceIndex(normal_index)].SampleGrad(
                GET_SAMPLER(sampler_anisotropic_wrap), setup.uv[i], setup.duvdx[i], setup.duvdy[i]).xyz;
            gradient += mul(setup.rotation[i], terrain_normal_to_gradient(n)) * setup.weights[i];
        }
        fetch.gradient = terrain_gradient_planar(gradient) * layer.normal;
    }

    return fetch;
}

TerrainMapFetch terrain_fetch_planar(
    uint               layer_index,
    MaterialParameters layer,
    float2             uv,
    float2             duvdx,
    float2             duvdy
)
{
    TerrainMapFetch fetch;
    fetch.gradient = 0.0f;

    float2 layer_uv = uv * layer.terrain_tiling_scale;
    float2 layer_dx = duvdx * layer.terrain_tiling_scale;
    float2 layer_dy = duvdy * layer.terrain_tiling_scale;
    terrain_limit_aniso(layer_dx, layer_dy);

    fetch.albedo = material_textures[NonUniformResourceIndex(get_material_texture_index(layer_index, material_texture_index_albedo))].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), layer_uv, layer_dx, layer_dy);
    fetch.packed = material_textures[NonUniformResourceIndex(get_material_texture_index(layer_index, material_texture_index_packed))].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), layer_uv, layer_dx, layer_dy);

    if (layer.has_texture_normal())
    {
        float4 normal_sample = material_textures[NonUniformResourceIndex(get_material_texture_index(layer_index, material_texture_index_normal))].SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), layer_uv, layer_dx, layer_dy);
        fetch.gradient       = terrain_gradient_planar(terrain_normal_to_gradient(normal_sample.xyz)) * layer.normal;
    }

    return fetch;
}

TerrainMapFetch terrain_lerp_fetch(TerrainMapFetch a, TerrainMapFetch b, float t)
{
    TerrainMapFetch fetch;
    fetch.albedo   = lerp(a.albedo, b.albedo, t);
    fetch.packed   = lerp(a.packed, b.packed, t);
    fetch.gradient = lerp(a.gradient, b.gradient, t);
    return fetch;
}

// the ground projection, planar at range and hex tiled up close, one entry point so the biplanar
// blend fades into the exact same thing the non biplanar path would have produced
TerrainMapFetch terrain_fetch_ground(
    uint               layer_index,
    MaterialParameters layer,
    float2             uv,
    float2             duvdx,
    float2             duvdy,
    float              hex_weight
)
{
    // Keep one call site per projection so inlining doesn't duplicate the texture and gradient work.
    TerrainMapFetch ground = (TerrainMapFetch)0;
    if (hex_weight < 1.0f)
    {
        ground = terrain_fetch_planar(layer_index, layer, uv, duvdx, duvdy);
    }
    if (hex_weight > 0.0f)
    {
        TerrainMapFetch hex = terrain_fetch_hex(layer_index, layer, uv, duvdx, duvdy);
        if (hex_weight >= 1.0f)
            return hex;
        ground = terrain_lerp_fetch(ground, hex, hex_weight);
    }
    return ground;
}

// 1 inside the range, 0 past it, linear across fade_width so the change is not pinched into a ring
float terrain_lod_weight(float distance_to_camera, float cutoff, float fade_width, float distance_offset)
{
    float start = max(cutoff - fade_width, 0.0f);
    float span  = max(cutoff - start, 1e-5f);
    return 1.0f - saturate((distance_to_camera + distance_offset - start) / span);
}

TerrainLayerSample terrain_sample_layer(
    uint   layer_index,
    MaterialParameters layer,
    float2 uv,
    float2 duvdx,
    float2 duvdy,
    float3 position_world,
    float3 dpdx,
    float3 dpdy,
    float3 normal_world,
    float  biplanar_weight,
    float  hex_weight
)
{
    TerrainLayerSample result;
    result.gradient = 0.0f;
    float4 packed   = 1.0f;

    // biplanar is for cliff faces, y still dominates until about 45 degrees so a looser
    // threshold projects a side axis onto rolling ground and shears the uv into streaks
    //
    // the threshold is feathered, a bare comparison swaps the whole projection between two adjacent
    // pixels and the two projections agree on nothing, so it draws a seam along the iso line of the
    // normal, which is a contour across every slope that grazes the crossover
    float projection_fade = 1.0f - smoothstep(
        terrain_biplanar_threshold - terrain_biplanar_feather,
        terrain_biplanar_threshold + terrain_biplanar_feather,
        abs(normal_world.y)
    );
    biplanar_weight    *= projection_fade;
    bool want_biplanar  = layer.terrain_layer_biplanar() && biplanar_weight > 0.0f;

    TerrainMapFetch fetch = (TerrainMapFetch)0;
    if (!want_biplanar || biplanar_weight < 1.0f)
    {
        fetch = terrain_fetch_ground(layer_index, layer, uv, duvdx, duvdy, hex_weight);
    }
    if (want_biplanar)
    {
        TerrainMapFetch cliff = terrain_fetch_biplanar(layer_index, layer, position_world, dpdx, dpdy, normal_world);
        if (biplanar_weight < 1.0f)
            fetch = terrain_lerp_fetch(fetch, cliff, biplanar_weight);
        else
            fetch = cliff;
    }

    result.albedo   = fetch.albedo;
    result.gradient = fetch.gradient;
    packed          = fetch.packed;

    // bc compressed albedo carries srgb bits the format does not declare, decode it here or every
    // layer reads washed out against the rest of the scene
    if (layer.is_albedo_srgb())
    {
        result.albedo.rgb = srgb_to_linear(result.albedo.rgb);
    }
    result.albedo.rgb *= layer.color.rgb;

    // orm the same way the standard path resolves it, a missing map falls back to the scalar
    result.orm.r = layer.has_texture_occlusion() ? packed.r : 1.0f;
    result.orm.g = layer.roughness * (layer.has_texture_roughness() ? packed.g : 1.0f);
    result.orm.b = layer.metalness * (layer.has_texture_metalness() ? packed.b : 1.0f);

    // without a height map the albedo luminance is a workable stand in, darker crevices sit lower
    result.height = layer.has_texture_height() ? packed.a : luminance(result.albedo.rgb);

    return result;
}

// Resolve the finest grain of a scan once more below walking distance.
// Subtract a coarser mip so that roots, large stones and cast shadows
// don't appear a second time at miniature scale. The integer rotation
// and stretch allow us to wrap first, retaining precision far from zero.
void terrain_scan_grain(uint index, MaterialParameters layer, float2 uv, float2 dx, float2 dy,
                        float amount, inout TerrainLayerSample sample)
{
    const float2x2 transform = float2x2(3.0f, -2.0f, 2.0f, 3.0f);
    float2 layer_uv = frac(uv * layer.terrain_tiling_scale);
    float2 p = mul(transform, layer_uv) + float2(0.29f, 0.76f);
    dx = mul(transform, dx * layer.terrain_tiling_scale);
    dy = mul(transform, dy * layer.terrain_tiling_scale);
    terrain_limit_aniso(dx, dy);

    uint color_index = get_material_texture_index(index, material_texture_index_albedo);
    float3 fine = material_textures[NonUniformResourceIndex(color_index)].SampleGrad(
        GET_SAMPLER(sampler_anisotropic_wrap), p, dx, dy).rgb;
    float3 local = material_textures[NonUniformResourceIndex(color_index)].SampleGrad(
        GET_SAMPLER(sampler_anisotropic_wrap), p, dx * 6.0f, dy * 6.0f).rgb;
    float grain = (luminance(fine) - luminance(local)) / max(0.18f, luminance(local));
    grain = clamp(grain, -0.48f, 0.48f) * amount;
    sample.albedo.rgb *= 1.0f + grain * (layer.is_albedo_srgb() ? 0.92f : 0.48f);

    float3 n = material_textures[NonUniformResourceIndex(get_material_texture_index(index, material_texture_index_normal))]
        .SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), p, dx, dy).xyz;
    // Pull the measured slopes back through the rotation, without
    // multiplying their amplitude by the extra repeats.
    float2 slope = mul(clamp(terrain_normal_to_gradient(n), -1.0f, 1.0f), transform) * rsqrt(13.0f);
    sample.gradient += terrain_gradient_planar(slope) * (0.38f * layer.normal * amount);

    // Compare the hit with the surrounding 16 mm of the same height field.
    // Only recesses lose sky visibility, including on fully overcast days.
    float width_uv = 0.016f * buffer_frame.terrain_blend_tiling * layer.terrain_tiling_scale;
    uint packed_index = get_material_texture_index(index, material_texture_index_packed);
    float neighbourhood = material_textures[NonUniformResourceIndex(packed_index)].SampleGrad(
        GET_SAMPLER(sampler_bilinear_wrap), layer_uv, float2(width_uv, 0.0f), float2(0.0f, width_uv)).a;
    float recess = saturate((neighbourhood - sample.height) * layer.height / 0.005f);
    sample.orm.r *= 1.0f - 0.32f * recess * amount;
}

// three octaves of perlin multiplied together, multiplying is what produces patchiness, adding
// just produces a soft grey wash that reads as fog
float terrain_macro_variation(float3 position_world)
{
    float2 p = position_world.xz * terrain_noise_rcp_scale;
    float a  = noise_perlin(p * (1.0f / 15.0f))  * 0.5f + 0.5f; //  15 m
    float b  = noise_perlin(p * (1.0f / 60.0f))  * 0.5f + 0.5f; //  60 m
    float c  = noise_perlin(p * (1.0f / 250.0f)) * 0.5f + 0.5f; // 250 m
    // three halves multiplied average to an eighth, scale back to a mean of one and bound the
    // tails, the raw product spikes hard enough to blow out albedo where all three octaves peak
    return clamp(a * b * c * 8.0f, 0.4f, 1.6f);
}

// bare slopes are never one even colour, bedding runs across them and soil washes down over it
// returns an albedo multiplier that averages around 0.7, flat ground and sand are untouched
float3 terrain_slope_weathering(float3 position_world, float3 geometric_normal, float sand)
{
    float steep = (1.0f - smoothstep(0.80f, 0.90f, geometric_normal.y)) * (1.0f - saturate(sand));
    if (steep <= 0.0f)
    {
        return 1.0f;
    }

    float2 p     = position_world.xz * terrain_noise_rcp_scale;
    float  warp  = noise_perlin(p * (1.0f / 45.0f));
    float  bands = noise_perlin(float2(position_world.y * terrain_noise_rcp_scale * (1.0f / 14.0f) + warp * 1.5f, dot(p, float2(0.0031f, 0.0043f))));
    float  soil  = noise_perlin(p * (1.0f / 22.0f) + 5.3f) * 0.65f + noise_perlin(p * (1.0f / 7.0f) + 2.1f) * 0.35f;

    float  shade = 0.79f + 0.34f * bands + 0.18f * warp;
    float3 stain = lerp(1.0f, float3(0.74f, 0.59f, 0.45f), smoothstep(-0.12f, 0.38f, soil));
    return lerp(1.0f, clamp(shade, 0.55f, 1.15f) * stain, steep);
}

// resolve an already selected layer set
TerrainSurface terrain_evaluate(
    MaterialParameters surface,
    TerrainLayerPick   pick,
    TerrainAnalysis    analysis,
    float3             position_world,
    float3             geometric_normal,
    float2             uv,
    float2             duvdx,
    float2             duvdy,
    float3             dpdx,
    float3             dpdy,
    float              distance_to_camera
)
{
    TerrainSurface output;
    output.albedo           = 0.5f;
    output.normal           = geometric_normal;
    output.roughness        = 1.0f;
    output.metalness        = 0.0f;
    output.occlusion        = 1.0f;
    output.height           = 0.5f;
    output.wetness          = 0.0f;
    output.sand             = 0.0f;

    if (pick.count == 0)
    {
        return output;
    }

    // wobble each cutoff so the fade is not a geometric circle around the camera
    float lod_noise     = terrain_jitter(position_world, 4.2f);
    float detail_weight = terrain_lod_weight(distance_to_camera, terrain_detail_distance, terrain_detail_fade, lod_noise * terrain_detail_fade * 0.75f);
    float blend_weight  = terrain_lod_weight(distance_to_camera, terrain_blend_distance,  terrain_blend_fade,  lod_noise * terrain_blend_fade  * 0.75f);
    float hex_weight    = terrain_lod_weight(distance_to_camera, terrain_hex_distance,    terrain_hex_fade,    lod_noise * terrain_hex_fade    * 0.75f);
    hex_weight         *= saturate((distance_to_camera - terrain_hex_near_start) / (terrain_hex_near_end - terrain_hex_near_start));

    // two layers stay in play at every distance, dropping to one is the hard split, the third and
    // fourth pick collapse over the blend range rather than at the detail range
    uint count = pick.count;
    if (blend_weight <= 0.0f)
    {
        count = min(pick.count, 2u);
    }

    // the soft selection leaves a tail pick at exactly zero wherever it lost the cut cleanly, and the
    // picks come out sorted, so trailing zeros are dead weight, nine texture fetches for no
    // contribution, dropping them is what pays for keeping a third layer in play at all
    [loop]
    while (count > 1 && pick.weight[count - 1] <= 0.0f)
    {
        count--;
    }

    // mix by pick weight, height only nips the interface up close
    // a hard height gate painted the sawtooth and flickered with taa
    //
    // both modifiers are multiplicative on purpose, anything added here would give a layer that enters
    // the pick set at zero weight a floor to appear at, which puts the rank cut step back
    float deposition_bias = analysis.deposition * 0.35f;
    float4 resolved = 0.0f;
    float weight_sum = 0.0f;

    float4 albedo   = 0.0f;
    float3 gradient = 0.0f;
    float3 orm      = 0.0f;
    float  height   = 0.0f;
    float  porosity = 0.0f;
    float  macro    = 0.0f;
    float  sand     = 0.0f;

    // Screen footprint also rejects grazing views and broad ray cones.
    float footprint = max(length(dpdx), length(dpdy));
    float close_weight = (1.0f - smoothstep(2.5f, 7.0f, distance_to_camera))
                       * (1.0f - smoothstep(0.0025f, 0.010f, footprint));
    float grain_weight = close_weight * smoothstep(0.55f, 0.78f, abs(geometric_normal.y));

    [loop]
    for (uint r = 0; r < count; r++)
    {
        MaterialParameters layer = material_parameters[NonUniformResourceIndex(pick.index[r])];
        TerrainLayerSample sample = terrain_sample_layer(
            pick.index[r], layer, uv, duvdx, duvdy, position_world, dpdx, dpdy, geometric_normal, detail_weight, hex_weight
        );
        // Weight by support, never by rank. Two layers trading first
        // place should keep their grain continuous through the crossing.
        float amount = grain_weight * smoothstep(0.16f, 0.62f, pick.weight[r]);
        if (amount > 0.0f && layer.has_texture_height() && layer.has_texture_albedo() &&
            layer.has_texture_normal() && !layer.terrain_layer_sand())
            terrain_scan_grain(pick.index[r], layer, uv, duvdx, duvdy, amount, sample);
        float bias = layer.terrain_deposition_influence > 0.0f ? deposition_bias : 0.0f;
        float contrast = layer.terrain_blend_contrast * detail_weight;
        float height_mod = exp2((sample.height - 0.5f) * contrast * terrain_height_blend_gain);
        float w = pick.weight[r] * (1.0f + bias * 0.5f) * height_mod;
        if (r >= 2u) w *= blend_weight;
        resolved[r] = w;
        weight_sum += w;
        albedo   += sample.albedo * w;
        gradient += sample.gradient * w;
        orm      += sample.orm * w;
        height   += sample.height * w;
        porosity += layer.terrain_porosity * w;
        macro    += layer.terrain_macro_strength * w;
        sand     += layer.terrain_layer_sand() ? w : 0.0f;
    }

    // Normalize the accumulated numerators once. Only one layer sample stays
    // live across the texture-fetch loop, rather than an indexed array of four.
    float inverse_sum = 1.0f / max(weight_sum, 1e-6f);
    albedo *= inverse_sum;
    gradient *= inverse_sum;
    orm *= inverse_sum;
    height *= inverse_sum;
    porosity *= inverse_sum;
    macro *= inverse_sum;
    sand *= inverse_sum;

    // dual scale tiling on the dominant layer's albedo, a second copy at a non integer scale
    // ratio breaks the mid distance repeat that no amount of per tile randomization can hide
    float macro_fade = saturate(
        (distance_to_camera - terrain_macro_fade_start) /
        max(terrain_macro_fade_end - terrain_macro_fade_start, 1.0f)
    );
    if (macro_fade > 0.0f)
    {
        MaterialParameters dominant = material_parameters[NonUniformResourceIndex(pick.index[0])];
        float scale                 = dominant.terrain_tiling_scale / terrain_macro_scale_ratio;
        float2 far_dx               = duvdx * scale;
        float2 far_dy               = duvdy * scale;
        terrain_limit_aniso(far_dx, far_dy);
        float4 far_albedo           = material_textures[NonUniformResourceIndex(get_material_texture_index(pick.index[0], material_texture_index_albedo))]
            .SampleGrad(GET_SAMPLER(sampler_anisotropic_wrap), uv * scale, far_dx, far_dy);

        if (dominant.is_albedo_srgb())
        {
            far_albedo.rgb = srgb_to_linear(far_albedo.rgb);
        }

        // keep luminance so the layer colour does not drift
        float3 mixed   = albedo.rgb * far_albedo.rgb * 2.0f;
        float  lum_src = max(luminance(albedo.rgb), 1e-4f);
        float  lum_dst = max(luminance(mixed), 1e-4f);
        mixed         *= lum_src / lum_dst;
        albedo.rgb     = lerp(albedo.rgb, mixed, macro_fade * 0.55f);
    }

    // large scale colour and roughness breakup
    float variation = lerp(1.0f, terrain_macro_variation(position_world), saturate(macro));
    albedo.rgb     *= lerp(1.0f, variation, 0.45f);
    albedo.rgb     *= terrain_slope_weathering(position_world, geometric_normal, sand);
    orm.g          *= lerp(1.0f, 2.0f - variation, 0.25f);

    float film    = 0.0f;
    float froth   = 0.0f;
    float coastal = terrain_coastal_wetness(position_world, geometric_normal, max(length(dpdx), length(dpdy)), film, froth);
    if (sand > 0.0f)
    {
        terrain_sand_detail(position_world, dpdx, dpdy, sand, 1.0f - saturate(coastal * 1.5f), albedo.rgb, orm.g, gradient);
    }

    // wetness, lagarde 2013, water fills the pores which darkens the diffuse and smooths the
    // specular, puddles want concave, high flow and flat all at once
    // flow is the channel most prone to plateauing, and at one it darkens albedo to a fifth and
    // drops roughness to 0.06, so a saturated basin reads as a slab of dark glass rather than damp
    // ground, the artist control is left free to go all the way up
    // the wetness index peaks on every flat plateau (slope in the denominator), without rain it only
    // means moist soil, darker and slightly smoother, standing water and the glossy film need the
    // weather wetness, otherwise a sunny meadow reads as a wet sheet at grazing angles
    float moist = saturate(analysis.flow * 1.4f - 0.35f) * 0.25f;
    float wet   = max(moist, surface.terrain_wetness);
    float pool  = saturate(analysis.curvature) * saturate(analysis.flow * 1.6f - 0.4f) * pow(saturate(geometric_normal.y), 8.0f) * surface.terrain_wetness;
    wet         = saturate(max(wet, pool));
    float damp  = saturate(max(coastal, wet * 0.5f));

    wet = max(wet, coastal * 0.8f);
    pool *= 1.0f - coastal;
    float3 albedo_soil = albedo.rgb * lerp(1.0f, lerp(1.0f, lerp(0.2f, 0.55f, coastal), saturate(porosity)), wet);
    // moist soil only darkens, a dry summer plain at sea level has no water on it to shine
    float  sheen       = max(max(surface.terrain_wetness, pool), coastal * 0.8f);
    float  rough_soil  = lerp(terrain_coastal_dry_roughness(position_world, orm.g), lerp(0.06f, 0.32f, coastal), sheen * 0.9f);

    // sand drinks the water into its pores, it darkens and saturates but stays a matte granular surface, it
    // only turns to a mirror while a film still stands on it, the seconds after the backwash drains
    float  lum         = luminance(albedo.rgb);
    float3 soaked      = max(lerp(lum.xxx, albedo.rgb, 1.3f), 0.0f) * 0.56f;
    float3 albedo_sand = lerp(albedo.rgb, soaked, damp) * lerp(1.0f, 0.85f, film);
    // dry grains shade each other, a loose beach has no sheen even against a low sun
    float  rough_sand  = lerp(lerp(max(orm.g, 0.93f), 0.45f, damp), 0.035f, film);
    albedo.rgb = lerp(albedo_soil, albedo_sand, sand);
    orm.g      = lerp(rough_soil, rough_sand, sand);

    // foam the backwash left behind lies on the sand until its bubbles burst
    albedo.rgb = lerp(albedo.rgb, 0.8f, froth);
    orm.g      = lerp(orm.g, 0.6f, froth);

    // wet ground is a plane, flatten the detail gradient in proportion
    gradient *= lerp(1.0f, 0.25f, pool);
    gradient *= lerp(1.0f, 0.08f, film * sand);

    output.albedo           = albedo.rgb;
    output.normal           = terrain_resolve_normal(geometric_normal, gradient, 1.0f);
    output.occlusion        = orm.r;
    output.roughness        = saturate(orm.g);
    output.metalness        = saturate(orm.b);
    output.height           = height;
    output.wetness          = wet;
    output.sand             = sand;

    // debug views, without these the rule set is untunable, you cannot see why a layer won
    uint debug = surface.terrain_debug_view();
    if (debug != terrain_debug_off)
    {
        float3 view = 0.0f;

        if (debug == terrain_debug_weights)
        {
            // the top three picks as rgb, a single flat colour means one layer owns the pixel
            view = float3(
                pick.count > 0 ? resolved[0] * inverse_sum : 0.0f,
                pick.count > 1 ? resolved[1] * inverse_sum : 0.0f,
                pick.count > 2 ? resolved[2] * inverse_sum : 0.0f
            );
        }
        else if (debug == terrain_debug_dominant)
        {
            uint slot = (pick.index[0] - surface.terrain_layer_base) / max(surface.terrain_layer_stride, 1u);
            view      = float3(hash(float2(slot, 0.5f)), hash(float2(slot, 1.5f)), hash(float2(slot, 2.5f)));
        }
        else if (debug == terrain_debug_curvature)  { view = float3(saturate(-analysis.curvature), saturate(analysis.curvature), 0.0f); }
        else if (debug == terrain_debug_flow)       { view = analysis.flow; }
        else if (debug == terrain_debug_occlusion)  { view = analysis.occlusion; }
        else if (debug == terrain_debug_insolation) { view = analysis.insolation; }
        else if (debug == terrain_debug_deposition) { view = analysis.deposition; }
        else if (debug == terrain_debug_wear)       { view = analysis.wear; }
        else if (debug == terrain_debug_talus)      { view = analysis.talus; }
        else if (debug == terrain_debug_wetness)    { view = float3(0.0f, 0.0f, wet); }

        output.albedo    = view;
        output.normal    = geometric_normal;
        output.roughness = 1.0f;
        output.metalness = 0.0f;
        output.occlusion = 1.0f;
    }

    return output;
}

TerrainSurface terrain_shade(
    MaterialParameters surface,
    float3             position_world,
    float3             geometric_normal,
    float2             uv,
    float2             duvdx,
    float2             duvdy,
    float3             dpdx,
    float3             dpdy,
    float              distance_to_camera,
    float              analysis_lod
)
{
    TerrainAnalysis analysis = terrain_sample_analysis(surface, position_world, analysis_lod);
    float slope_radians      = acos(saturate(dot(geometric_normal, float3(0.0f, 1.0f, 0.0f))));
    TerrainLayerPick pick    = terrain_pick_layers(surface, analysis, position_world, geometric_normal, slope_radians);

    return terrain_evaluate(
        surface, pick, analysis, position_world, geometric_normal, uv, duvdx, duvdy, dpdx, dpdy, distance_to_camera
    );
}

// ray tracing variant, the same weights so gi and reflections agree with the raster image, but a
// single layer, no hex tiling and an explicit mip from the ray cone
TerrainSurface terrain_shade_lod(
    MaterialParameters surface,
    float3             position_world,
    float3             geometric_normal,
    float2             uv,
    float              lod
)
{
    TerrainSurface output;
    output.albedo           = 0.5f;
    output.normal           = geometric_normal;
    output.roughness        = 1.0f;
    output.metalness        = 0.0f;
    output.occlusion        = 1.0f;
    output.height           = 0.5f;
    output.wetness          = 0.0f;
    output.sand             = 0.0f;

    if (surface.terrain_layer_count == 0)
    {
        return output;
    }

    TerrainAnalysis analysis = terrain_sample_analysis(surface, position_world, min(lod, 4.0f));
    float slope_radians      = acos(saturate(dot(geometric_normal, float3(0.0f, 1.0f, 0.0f))));
    TerrainLayerPick pick    = terrain_pick_layers(surface, analysis, position_world, geometric_normal, slope_radians, 0.0f, true);

    MaterialParameters layer = material_parameters[NonUniformResourceIndex(pick.index[0])];
    float2 layer_uv          = uv * layer.terrain_tiling_scale;

    float4 albedo = material_textures[NonUniformResourceIndex(get_material_texture_index(pick.index[0], material_texture_index_albedo))].SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), layer_uv, lod);
    float4 packed = material_textures[NonUniformResourceIndex(get_material_texture_index(pick.index[0], material_texture_index_packed))].SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), layer_uv, lod);

    if (layer.is_albedo_srgb())
    {
        albedo.rgb = srgb_to_linear(albedo.rgb);
    }
    albedo.rgb *= layer.color.rgb;

    float variation = lerp(1.0f, terrain_macro_variation(position_world), saturate(layer.terrain_macro_strength));
    albedo.rgb     *= lerp(1.0f, variation, 0.45f);
    albedo.rgb     *= terrain_slope_weathering(position_world, geometric_normal, layer.terrain_layer_sand() ? 1.0f : 0.0f);

    float film    = 0.0f;
    float froth   = 0.0f;
    float coastal = terrain_coastal_wetness(position_world, geometric_normal, 10.0f, film, froth);
    float flow_wet = max(saturate(analysis.flow * 1.4f - 0.35f) * 0.7f, surface.terrain_wetness);
    float wet   = saturate(max(flow_wet, coastal * 0.8f));
    float rough = layer.roughness * (layer.has_texture_roughness() ? packed.g : 1.0f);

    if (layer.terrain_layer_sand())
    {
        float3 tint = float3(1.0f, 0.8f, 0.56f);
        albedo.rgb  = lerp(albedo.rgb, tint * (max(luminance(albedo.rgb), 0.2f) / luminance(tint)), 0.7f);
        float damp  = saturate(max(coastal, flow_wet * 0.5f));
        float lum   = luminance(albedo.rgb);
        albedo.rgb  = lerp(albedo.rgb, max(lerp(lum.xxx, albedo.rgb, 1.3f), 0.0f) * 0.56f, damp) * lerp(1.0f, 0.85f, film);
        rough       = lerp(lerp(max(rough, 0.93f), 0.45f, damp), 0.035f, film);
    }
    else
    {
        albedo.rgb *= lerp(1.0f, lerp(1.0f, lerp(0.2f, 0.55f, coastal), saturate(layer.terrain_porosity)), wet);
        rough       = lerp(terrain_coastal_dry_roughness(position_world, rough), lerp(0.06f, 0.32f, coastal), max(surface.terrain_wetness, coastal * 0.8f) * 0.9f);
    }

    output.albedo    = albedo.rgb;
    output.occlusion = layer.has_texture_occlusion() ? packed.r : 1.0f;
    output.roughness = saturate(rough);
    output.metalness = saturate(layer.metalness * (layer.has_texture_metalness() ? packed.b : 1.0f));
    output.height    = packed.a;
    output.wetness   = wet;
    output.sand      = layer.terrain_layer_sand() ? 1.0f : 0.0f;

    return output;
}

//= ground blending ==============================================================================

// anything that sinks into the heightfield gets the ground drawn over its lower part, so a rock, a
// tree base or a kerb reads as part of the surface instead of an object parked on top of it
// the ground is resolved with the terrain's own material and layer weights, a cheaper approximation
// would land on a different colour than the terrain pixel right next to the prop and draw a ring

// how far past the dirt line the shading normal keeps bending, in multiples of the band, a fillet
// only reads as round if it has far more room than the material transition does
static const float terrain_blend_fillet_reach = 3.5f;

// how far around the arc the normal is allowed to travel
// a real fillet between a wall and flat ground carries a normal pointing out and up at forty five degrees
// where it touches the ground, and only reaches straight up once it is out on the terrain itself
// only the prop's own pixels are ours to shade, so only the upper half of that arc is ours to draw, and
// rotating all the way to the ground normal there flattens the bank into a sheet lying against the wall
// stopping on the bisector leaves the curve reading as soil banked up rather than paint
static const float terrain_blend_fillet_arc = 0.55f;

struct TerrainBlend
{
    float  weight;        // material, follows the broken up dirt line
    float  weight_normal; // fillet, smooth and reaching much further up the prop
    float3 albedo;
    float3 normal;
    float  roughness;
    float  metalness;
    float  occlusion;
};

TerrainBlend terrain_blend_none()
{
    TerrainBlend output;
    output.weight        = 0.0f;
    output.weight_normal = 0.0f;
    output.albedo        = 0.0f;
    output.normal        = float3(0.0f, 1.0f, 0.0f);
    output.roughness     = 1.0f;
    output.metalness     = 0.0f;
    output.occlusion     = 1.0f;
    return output;
}

// rotate one normal onto the other along the arc between them, a straight lerp shortcuts through the
// chord and leaves the contact reading as a corner instead of a curve
float3 terrain_blend_normal_arc(float3 from, float3 to, float t)
{
    float cos_angle = clamp(dot(from, to), -1.0f, 1.0f);
    float angle     = acos(cos_angle);
    float sin_angle = sin(angle);

    // antiparallel has no preferred axis to rotate about and a lerp through it normalizes a zero
    if (sin_angle < 1e-3f)
    {
        return cos_angle > 0.0f ? normalize(lerp(from, to, t)) : (t < 0.5f ? from : to);
    }

    return normalize(from * sin((1.0f - t) * angle) + to * sin(t * angle));
}

// metre scale breakup, a level cut across a boulder is the tell that this is a shader effect
float terrain_blend_noise(float3 position_world)
{
    float2 p = position_world.xz * terrain_noise_rcp_scale;
    float n  = noise_perlin(p * (1.0f / 3.0f));        // 3 m
    n       += noise_perlin(p * (1.0f / 0.9f)) * 0.5f; // 0.9 m
    return n / 1.5f;
}

float terrain_blend_fetch(float2 normalized, float2 size)
{
    float2 uv = (saturate(normalized) * (size - 1.0f) + 0.5f) / max(size, 1.0f);
    return tex_terrain_height.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0.0f);
}

// one texel is one terrain vertex, so a point tap is the vertex height with nothing filtered into it
float terrain_blend_fetch_vertex(float2 texel, float2 size)
{
    float2 uv = (clamp(texel, 0.0f, size - 1.0f) + 0.5f) / max(size, 1.0f);
    return tex_terrain_height.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0.0f);
}

// world y of the heightfield under an xz, reconstructed the way the terrain mesh triangulates its
// cells so the answer is the surface that actually got rasterized
// the vertex shaders call this on its own, they move geometry onto the ground and have no use for
// the normal that the pixel path needs
float terrain_blend_ground_height(float2 world_xz, out float valid)
{
    valid = 0.0f;

    if (buffer_frame.terrain_height_enabled < 0.5f)
    {
        return 0.0f;
    }

    float2 origin     = buffer_frame.terrain_height_mapping.xy;
    float2 inv_size   = buffer_frame.terrain_height_mapping.zw;
    float2 normalized = (world_xz - origin) * inv_size;
    if (any(normalized < 0.0f) || any(normalized > 1.0f))
    {
        return 0.0f;
    }

    float detail = 0.0f;
    if (sample_terrain_detail(world_xz, detail))
    {
        valid = 1.0f;
        return detail;
    }

    float2 size;
    tex_terrain_height.GetDimensions(size.x, size.y);
    float2 texels = max(size - 1.0f, 1.0f);

    // the mesh cuts every cell into two triangles across the corner pair the index buffer pairs up, a
    // bilinear tap reads the twist of the cell instead of the triangle plane and on a twenty five metre
    // cell that misses the rendered surface by more than the whole blend band, which is the seam
    float2 grid = normalized * texels;
    float2 base = min(floor(grid), texels - 1.0f);
    float2 f    = saturate(grid - base);

    float h00 = terrain_blend_fetch_vertex(base + float2(0.0f, 0.0f), size);
    float h10 = terrain_blend_fetch_vertex(base + float2(1.0f, 0.0f), size);
    float h01 = terrain_blend_fetch_vertex(base + float2(0.0f, 1.0f), size);
    float h11 = terrain_blend_fetch_vertex(base + float2(1.0f, 1.0f), size);

    float height = (f.x + f.y <= 1.0f)
        ? h00 + f.x * (h10 - h00) + f.y * (h01 - h00)
        : h11 + (1.0f - f.x) * (h01 - h11) + (1.0f - f.y) * (h10 - h11);

    valid = 1.0f;
    return height + buffer_frame.terrain_height_y;
}

// world y of the heightfield under an xz plus the surface normal of that heightfield, the blended
// normal has to come from the ground rather than the prop or the contact band still shades as the prop
float terrain_blend_ground(float2 world_xz, out float3 normal_out, out float valid)
{
    normal_out = float3(0.0f, 1.0f, 0.0f);

    float height = terrain_blend_ground_height(world_xz, valid);
    if (valid < 0.5f)
    {
        return 0.0f;
    }

    // on a page the slope comes from the page, the coarse field under it is sunk and knows nothing of the pad
    float detail_r = 0.0f;
    float detail_f = 0.0f;
    if (sample_terrain_detail(world_xz + float2(1.0f, 0.0f), detail_r) && sample_terrain_detail(world_xz + float2(0.0f, 1.0f), detail_f))
    {
        normal_out = normalize(float3(height - detail_r, 1.0f, height - detail_f));
        return height;
    }

    float2 origin     = buffer_frame.terrain_height_mapping.xy;
    float2 inv_size   = buffer_frame.terrain_height_mapping.zw;
    float2 normalized = (world_xz - origin) * inv_size;

    float2 size;
    tex_terrain_height.GetDimensions(size.x, size.y);
    float2 texels = max(size - 1.0f, 1.0f);

    // one texel of the heightfield, a shorter step lands inside the same bilinear cell twice and
    // comes back flat
    float2 step_normalized = 1.0f / texels;

    // the normal stays on the filtered field, the terrain mesh carries smooth vertex normals so a per
    // triangle gradient here would facet the fillet at every cell border
    float h_left  = terrain_blend_fetch(normalized - float2(step_normalized.x, 0.0f), size);
    float h_right = terrain_blend_fetch(normalized + float2(step_normalized.x, 0.0f), size);
    float h_back  = terrain_blend_fetch(normalized - float2(0.0f, step_normalized.y), size);
    float h_front = terrain_blend_fetch(normalized + float2(0.0f, step_normalized.y), size);

    // Clamp reduces the baseline at the map edge. Match the CPU normal sampler instead of
    // halving the slope there, which would flatten the last row of contact shading.
    float2 span = (min(normalized + step_normalized, 1.0f) - max(normalized - step_normalized, 0.0f))
        / max(inv_size, 1e-6f);
    float slope_x = (h_right - h_left) / max(span.x, 1e-6f);
    float slope_z = (h_front - h_back) / max(span.y, 1e-6f);

    normal_out = normalize(float3(-slope_x, 1.0f, -slope_z));
    return height;
}

// how much ground shows on this pixel, one below the surface and fading out over the band above it
// sharpness squeezes that fade around its midpoint, a pebble wants a tight waterline where a boulder
// wants the ground to wash a long way up it
void terrain_blend_weights(
    float3 position_world,
    float3 normal_world,
    float  ground_y,
    float  band,
    float  sharpness,
    out float weight_material,
    out float weight_normal
)
{
    float depth = ground_y - position_world.y;

    // the band used to shrink on faces pointing away from the sky, on the reasoning that soil settles on
    // what faces up, but a low poly prop is flat shaded and hands every triangle one constant normal, so
    // the band stepped at every shared edge and the stone came out cracked into wedges
    // depth alone is continuous everywhere by construction, which is worth more than the overhang nicety
    float band_face = band;

    // the wobble scales with the band so a wide blend wanders more than a tight one, and a sharp edge
    // needs the breakup more than a soft one does because there is no gradient left to hide it
    float depth_noisy = depth +
        terrain_blend_noise(position_world) * band_face * lerp(0.35f, 0.8f, saturate(sharpness));

    weight_material = saturate(1.0f + depth_noisy / band_face);
    float contrast  = 1.0f / max(1.0f - saturate(sharpness), 0.02f);
    weight_material = saturate((weight_material - 0.5f) * contrast + 0.5f);
    weight_material = smoothstep(0.0f, 1.0f, weight_material);

    // the fillet runs off the clean depth, noise here would ripple the bend instead of curving it, and
    // the power roughly traces a quarter round so most of the rotation sits near the ground
    float fillet  = saturate(1.0f + depth / (band_face * terrain_blend_fillet_reach));
    fillet        = fillet * sqrt(fillet);
    weight_normal = max(fillet, weight_material) * terrain_blend_fillet_arc;
}

// dpdx and dpdy come from the caller because the evaluation sits behind a branch and a screen space
// derivative taken there is undefined
TerrainBlend terrain_blend_evaluate(
    float3 position_world,
    float3 normal_world,
    float3 dpdx,
    float3 dpdy,
    float  distance_to_camera,
    float  band,
    float  sharpness,
    float  surface_cover = -1.0f
)
{
    TerrainBlend output = terrain_blend_none();

    if (band <= 0.0f)
    {
        return output;
    }

    float  valid = 0.0f;
    float3 ground_normal;
    float  ground_y = terrain_blend_ground(position_world.xz, ground_normal, valid);
    if (valid < 0.5f)
    {
        return output;
    }

    float weight_material;
    float weight_normal;
    terrain_blend_weights(
        position_world, normal_world, ground_y, band, sharpness, weight_material, weight_normal
    );
    // A gravel shelf can sit well above the original heightfield on fill.
    // Its outer margin carries the adjacent soil even on a deep embankment.
    if (surface_cover >= 0.0f)
    {
        weight_material = surface_cover;
        weight_normal = surface_cover * 0.76f;
    }

    if (weight_normal < 0.004f)
    {
        return output;
    }

    // the fillet only needs the heightfield normal, so the far cheaper half of the effect runs over the
    // whole reach while the layer resolve stays inside the dirt line
    output.weight_normal = weight_normal;
    output.normal        = ground_normal;

    if (weight_material < 0.004f)
    {
        return output;
    }

    MaterialParameters ground = material_parameters[NonUniformResourceIndex(buffer_frame.terrain_blend_material)];
    if (ground.terrain_layer_count == 0)
    {
        return output;
    }

    float3 ground_position = float3(position_world.x, ground_y, position_world.z);
    float2 tiling          = float2(buffer_frame.terrain_blend_tiling, buffer_frame.terrain_blend_tiling);

    // the terrain projects its material straight down, which is right on ground that is mostly flat and
    // smears into vertical stripes the moment the same material lands on the side of a rock, because x
    // and z stop moving as the surface climbs and the same texels repeat all the way up
    // switching the projection plane per face cures the smear and cracks a flat shaded prop into wedges
    // instead, every triangle carrying one constant normal and so picking its own axis
    // sliding the top down projection along the face keeps a single continuous plane, the offset grows
    // with height above the contact so the texture advances up a wall at roughly the right rate, and it
    // falls to nothing at the contact itself where this has to line up with the real ground exactly
    float  climb = max(position_world.y - ground_y, 0.0f);
    float2 uv    = (position_world.xz + normal_world.xz * climb) * tiling;

    // the slide term is left out of the derivatives on purpose, it only picks the mip and carrying a
    // per facet normal into a screen space derivative would put the seams straight back in
    float2 duvdx = dpdx.xz * tiling;
    float2 duvdy = dpdy.xz * tiling;

    TerrainSurface ground_surface = terrain_shade(
        ground,
        ground_position,
        ground_normal,
        uv,
        duvdx,
        duvdy,
        dpdx,
        dpdy,
        distance_to_camera,
        0.0f
    );

    output.weight    = weight_material;
    output.albedo    = ground_surface.albedo;
    output.roughness = ground_surface.roughness;
    output.metalness = ground_surface.metalness;
    output.occlusion = ground_surface.occlusion;

    // layer normal detail belongs to the pixels where the ground actually shows, ramping it in on the
    // material weight keeps the fillet clear of a step where the layer resolve starts running
    output.normal = terrain_blend_normal_arc(
        ground_normal, ground_surface.normal, smoothstep(0.0f, 0.2f, weight_material)
    );

    return output;
}

// Cover is selected from the local biome, then deposited on the prop's own upward-facing ledges.
// This is independent of the contact band and never bends a rock top toward the hillside normal.
TerrainBlend terrain_coating_evaluate(
    float3 position_world, float3 geometric_normal, float3 detail_normal,
    float3 dpdx, float3 dpdy, float distance_to_camera, float amount, float patch_size)
{
    TerrainBlend output = terrain_blend_none();
    float up = smoothstep(0.35f, 0.9f, geometric_normal.y);
    if (amount <= 0.0f || up <= 0.0f || buffer_frame.terrain_height_enabled < 0.5f)
        return output;

    float valid;
    float3 ground_normal;
    float ground_y = terrain_blend_ground(position_world.xz, ground_normal, valid);
    if (valid < 0.5f || position_world.y < ground_y - 0.1f)
        return output;
    MaterialParameters ground = material_parameters[NonUniformResourceIndex(buffer_frame.terrain_blend_material)];
    if (ground.terrain_layer_count == 0 || ground_y <= ground.terrain_sea_level)
        return output;

    float3 ground_position = float3(position_world.x, ground_y, position_world.z);
    TerrainAnalysis analysis = terrain_sample_analysis(ground, ground_position, 0.0f);
    float jitter = terrain_jitter(position_world, 0.0f);
    TerrainLayerPick pick;
    pick.count = 0;
    [unroll] for (uint clear = 0; clear < terrain_layer_pick_max; ++clear)
    {
        pick.index[clear] = 0;
        pick.weight[clear] = 0.0f;
    }
    float rejected = 0.0f;
    float woodland = -1.0f;
    // Use the ledge slope for accumulation, but local altitude, moisture, shade and erosion for
    // biome choice. Exposed bedrock/gravel cannot become a grass substitute when cover is absent.
    [loop] for (uint i = 0; i < min(ground.terrain_layer_count, terrain_layer_max_shader); ++i)
    {
        uint index = ground.terrain_layer_base + i * ground.terrain_layer_stride;
        MaterialParameters layer = material_parameters[NonUniformResourceIndex(index)];
        if (!layer.terrain_layer_cover() || layer.terrain_weight_bias <= 0.0f)
            continue;
        float score = terrain_layer_weight(layer, ground, analysis, ground_position,
            geometric_normal, acos(saturate(geometric_normal.y)), jitter, woodland);
        if (score <= 0.0f)
            continue;
        score *= lerp(0.75f, 1.25f, saturate(terrain_jitter(position_world, 3.1f + i * 2.3f) * 0.5f + 0.5f));
        if (score > pick.weight[0])
        {
            rejected = max(rejected, pick.weight[1]);
            pick.index[1] = pick.index[0];
            pick.weight[1] = pick.weight[0];
            pick.index[0] = index;
            pick.weight[0] = score;
        }
        else if (score > pick.weight[1])
        {
            rejected = max(rejected, pick.weight[1]);
            pick.index[1] = index;
            pick.weight[1] = score;
        }
        else rejected = max(rejected, score);
    }
    if (pick.weight[0] <= 0.0f)
        return output;
    pick.count = pick.weight[1] > 0.0f ? 2 : 1;
    pick.weight[0] = max(pick.weight[0] - rejected, 1e-6f);
    pick.weight[1] = max(pick.weight[1] - rejected, 0.0f);
    float total = pick.weight[0] + pick.weight[1];
    pick.weight[0] /= total;
    pick.weight[1] /= total;

    float2 p = position_world.xz * terrain_noise_rcp_scale / max(patch_size, 0.1f);
    float noise = noise_perlin(p) * 0.65f + noise_perlin(p * 3.7f + 11.3f) * 0.35f;
    float shelter = saturate(0.8f + analysis.deposition * 0.2f - analysis.wear * 0.2f);
    float coverage = saturate(amount) * up * shelter;
    float mask = smoothstep(0.26f, 0.62f, coverage + noise * 0.45f + (detail_normal.y - geometric_normal.y) * 0.2f);
    // Keep the patch pattern at distance; reduce texture work through terrain_evaluate's existing LODs.
    if (mask < 0.004f)
        return output;
    float2 tiling = buffer_frame.terrain_blend_tiling;
    TerrainSurface cover = terrain_evaluate(ground, pick, analysis, position_world, geometric_normal,
        position_world.xz * tiling, dpdx.xz * tiling, dpdy.xz * tiling, dpdx, dpdy, distance_to_camera);
    output.weight = mask;
    output.weight_normal = mask;
    output.albedo = cover.albedo;
    output.normal = cover.normal;
    output.roughness = cover.roughness;
    output.metalness = cover.metalness;
    output.occlusion = cover.occlusion;
    return output;
}

//= tessellation =================================================================================

// a layer's height is the metres of relief its height map spans, the same number the parallax march carves,
// so tessellated geometry and the march agree, the tessellated grid is far coarser than the texel grid and
// anything much larger than this pops between lod rings
static const float terrain_displacement_scale = 1.0f;

// range of the hull tessellation ramp, the displacement fade shares it so the amplitude tracks how much
// geometry is actually there to carry it, the shadow vertex shader uses the same fade to stay in step
static const float terrain_tessellation_distance = 32.0f;

float terrain_displacement_fade(float distance_to_camera)
{
    float t = saturate(1.0f - distance_to_camera / terrain_tessellation_distance);
    return t * t;
}

// vertex displacement for tessellated terrain, driven by the dominant layer's own height map so
// the silhouette agrees with what the pixel shader ends up drawing on it
float terrain_displacement(MaterialParameters surface, float3 position_world, float3 normal_world, float2 uv)
{
    if (surface.terrain_layer_count == 0)
    {
        return 0.0f;
    }

    TerrainAnalysis analysis = terrain_sample_analysis(surface, position_world, 0.0f);
    float slope_radians      = acos(saturate(dot(normal_world, float3(0.0f, 1.0f, 0.0f))));
    TerrainLayerPick pick    = terrain_pick_layers(surface, analysis, position_world, normal_world, slope_radians);

    if (pick.count == 0)
    {
        return 0.0f;
    }

    // blend the top picks so a flipping winner cannot pop the silhouette
    float displacement = 0.0f;
    uint disp_count    = min(pick.count, 2u);
    [loop]
    for (uint d = 0; d < disp_count; d++)
    {
        MaterialParameters layer = material_parameters[NonUniformResourceIndex(pick.index[d])];
        if (!layer.has_texture_height())
        {
            continue;
        }

        float height = material_textures[NonUniformResourceIndex(get_material_texture_index(pick.index[d], material_texture_index_packed))]
            .SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), uv * layer.terrain_tiling_scale, 0.0f).a;
        displacement += (height - 0.5f) * layer.height * pick.weight[d];
    }

    return displacement * terrain_displacement_scale;
}

#endif
