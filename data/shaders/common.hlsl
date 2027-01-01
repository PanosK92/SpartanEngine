/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON
#define SPARTAN_COMMON

//= INCLUDES ====================
#include "common_resources.hlsl"
#include "common_colorspace.hlsl"
#include "common_hash.hlsl"
#include "shared_lighting.h"
//===============================

/*-----------------------------------------------------------------------------
    CONSTANTS
------------------------------------------------------------------------------*/
static const float PI                   = 3.14159265f;
static const float PI2                  = 6.28318530f;
static const float PI4                  = 12.5663706f;
static const float INV_PI               = 0.31830988f;
static const float PI_HALF              = PI * 0.5f;
static const float FLT_MIN              = 0.00000001f;
static const float FLT_MAX_16           = 32767.0f;
static const float FLT_MAX_16U          = 65504.0f;
static const float RPC_9                = 0.11111111111f;
static const float RPC_16               = 0.0625f;
static const float RPC_32               = 0.03125f;
static const float DEG_TO_RAD           = PI / 180.0f;
static const float LUMINOUS_EFFICACY_MAX = lighting_luminous_efficacy;

// Fifth power in the Schlick Fresnel approximation.
float pow5(float x)
{
    float x2 = x * x;
    return x2 * x2 * x;
}

float radiometric_to_photometric(float value)
{
    return value * LUMINOUS_EFFICACY_MAX;
}

float3 radiometric_to_photometric(float3 value)
{
    return value * LUMINOUS_EFFICACY_MAX;
}

float photometric_to_radiometric(float value)
{
    return value / LUMINOUS_EFFICACY_MAX;
}

float3 photometric_to_radiometric(float3 value)
{
    return value / LUMINOUS_EFFICACY_MAX;
}

float get_effective_exposure()
{
    if (buffer_frame.camera_exposure_mode < 0.5f)
    {
        return buffer_frame.camera_exposure;
    }

    float exposure = tex_effective_exposure.Load(int3(0, 0, 0)).r;
    if (!isfinite(exposure) || exposure <= 0.0f)
    {
        return buffer_frame.camera_exposure;
    }

    return exposure;
}

/*------------------------------------------------------------------------------
    SUN RADIANCE
------------------------------------------------------------------------------*/
// the atmosphere is the single ground truth for sun color, the cpu writes the atmospheric
// transmittance toward the sun into the directional light color every frame so light.color
// is the ground level sun tint (white at noon, deep red at sunset, black below the horizon),
// light.intensity holds the authored top of atmosphere lux converted to radiometric via /683
float3 get_sun_color()
{
    return light_parameters[0].color.rgb;
}

float get_sun_intensity()
{
    return light_parameters[0].intensity;
}

// sun radiance before entering the atmosphere, neutral white, the sky and clouds apply their
// own per path transmittance so feeding them a pre tinted color would extinct the light twice
float3 get_sun_radiance_toa()
{
    return float3(1.0f, 1.0f, 1.0f) * get_sun_intensity();
}

// sun radiance after atmospheric extinction, what surfaces at the camera receive
float3 get_sun_radiance()
{
    return get_sun_color() * get_sun_intensity();
}

// skylight fill for participating media, light.color is only what survived extinction along the sun
// ray, the energy the beam lost is exactly what the sky scattered and now pours into the medium from
// every other direction, and it is blue by the same rayleigh curve that reddened the beam, this is
// why real smoke and cloud read white under a low sun instead of taking its full orange, feeding the
// extincted sun color back in as ambient tints the medium twice and turns white smoke brown
float3 get_sky_fill_radiance()
{
    float3 transmittance = get_sun_color();
    float  peak          = max(max(transmittance.r, transmittance.g), transmittance.b);
    float3 sky_fill      = float3(0.0f, 0.0f, 0.0f);

    if (peak > 0.0f)
    {
        // the spectral complement on its own is far too saturated, real skylight is a soft blue grey
        // because most of what reaches a surface has scattered many times and washed out, and a plume in
        // shadow has nothing but this fill left so an aggressive tint here turns the whole thing cyan
        float3 scattered = saturate(1.0f - transmittance / peak);
        sky_fill = get_sun_intensity() * peak * (0.85f + scattered * 0.30f);
    }

    // twilight sky fill: when the sun sits near or just below the horizon, direct ground transmittance
    // drops to zero while the upper atmosphere still scatters bright sunset/twilight across the sky dome;
    // without this floor, lit particles and volumetric smoke/steam turn pitch black against a glowing dusk sky
    if (buffer_frame.cluster_light_count > 0u)
    {
        float sun_y    = normalize(-light_parameters[0].direction).y;
        float twilight = smoothstep(-0.18f, 0.04f, sun_y) * (1.0f - smoothstep(0.02f, 0.16f, sun_y));
        float warm     = smoothstep(-0.10f, 0.03f, sun_y);
        float3 tint    = lerp(float3(0.45f, 0.52f, 0.85f), float3(1.05f, 0.76f, 0.66f), warm);
        sky_fill      += get_sun_intensity() * 0.032f * twilight * tint;
    }

    return sky_fill;
}

// shared night radiometric levels, skysphere ambient and cloud night lighting both use these
// so the panorama stays one coherent night exposure instead of detached layers
static const float3 night_sky_zenith_rad  = float3(0.00009, 0.00015, 0.00030);
static const float3 night_sky_horizon_rad = float3(0.00022, 0.00030, 0.00048);
static const float3 night_airglow_rad     = float3(0.00010, 0.00014, 0.00007);
// moon/sun irradiance ratio applied on top of get_sun_radiance_toa(), keep near physical ~4e-6
static const float  night_moon_to_sun     = 2.0e-6;

float3 night_sky_radiance(float up_y)
{
    float h = saturate(up_y * 0.5 + 0.5);
    return lerp(night_sky_horizon_rad, night_sky_zenith_rad, h);
}

// Water material coefficients shared by the volume and incident sunlight.
// Absorption and scattering coefficients in inverse metres. Suspended coastal material
// scatters across the visible spectrum and absorbs more blue light than clear seawater.
float3 get_ocean_scattering()
{
    float suspended = max(buffer_frame.ocean_turbidity, 0.0f);
    return float3(0.002f, 0.004f, 0.008f) + suspended * float3(0.012f, 0.016f, 0.015f);
}

float3 get_ocean_extinction()
{
    float3 absorption = float3(0.18f, 0.045f, 0.016f)
        + max(buffer_frame.ocean_turbidity, 0.0f) * float3(0.012f, 0.046f, 0.140f);
    return absorption + get_ocean_scattering();
}

// caustics as refracted ray density from the two finest slope cascades, the slope gradient is the jacobian of the sun ray footprint after travelling through the water, rays converge into bright ribbons where it shrinks and spread into soft dimming where it grows, the mean stays near one at any sea state so the pattern never washes to flat or clamps to black
float get_ocean_caustic(float2 world_xz, float travel)
{
    uint count = buffer_frame.ocean_cascade_count;
    uint start = count > 2u ? count - 2u : 0u;

    // the suns angular size smears the pattern with distance, cap the sharpening travel
    travel = min(travel, 8.0f);

    // finite difference spacing, about one texel of the finest cascade
    const float eps = 0.05f;
    float2 slope_c  = 0.0f;
    float2 slope_x  = 0.0f;
    float2 slope_z  = 0.0f;
    [loop] for (uint c = start; c < count; ++c)
    {
        float inv_length = 1.0f / buffer_frame.ocean_cascade_length[c];
        slope_c         += tex_ocean_normal.SampleLevel(samplers[sampler_bilinear_wrap], float3(world_xz * inv_length, (float)c), 0.0f).xy;
        slope_x         += tex_ocean_normal.SampleLevel(samplers[sampler_bilinear_wrap], float3((world_xz + float2(eps, 0.0f)) * inv_length, (float)c), 0.0f).xy;
        slope_z         += tex_ocean_normal.SampleLevel(samplers[sampler_bilinear_wrap], float3((world_xz + float2(0.0f, eps)) * inv_length, (float)c), 0.0f).xy;
    }

    // snell bends the refracted ray by roughly a quarter of the surface slope, air to water
    const float bend = 0.25f;
    float jacobian_x = 1.0f + bend * travel * (slope_x.x - slope_c.x) / eps;
    float jacobian_z = 1.0f + bend * travel * (slope_z.y - slope_c.y) / eps;

    float cross_xz = bend * travel * (slope_z.x - slope_c.x) / eps;
    float cross_zx = bend * travel * (slope_x.y - slope_c.y) / eps;
    float determinant = jacobian_x * jacobian_z - cross_xz * cross_zx;
    // Finite beam width softens a focus continuously through the fold.
    // Normalize at unit determinant so flat water transmits unit irradiance.
    const float blur_squared = 0.12f;
    float focus = sqrt((1.0f + blur_squared) / (determinant * determinant + blur_squared));
    // rays that left a spread out cell land in its neighbours, so the floor between the ribbons never goes dark
    return 0.68f + 0.34f * focus * sqrt(focus);
}

// world y of the terrain under this xz, valid is 0 off the heightfield
float2 ocean_terrain_uv(float2 world_xz, out float valid)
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

    valid = 1.0f;
    return normalized;
}

static const uint terrain_detail_chunk_cells     = 8;  // terrain_detail.cpp detail_chunk_cells
static const uint terrain_detail_blocks_per_row = 16; // Terrain::UploadDetailTextures

// world y of the detail page under this xz, the surface a pad or road graded into the coarse cell,
// false where the cell has no page and the coarse triangles are the surface
bool sample_terrain_detail(float2 world_xz, out float height_out)
{
    height_out = 0.0f;

    uint n = (uint)buffer_frame.terrain_detail_subdivisions;
    if (n == 0u || buffer_frame.terrain_height_enabled < 0.5f)
    {
        return false;
    }

    float2 normalized = (world_xz - buffer_frame.terrain_height_mapping.xy) * buffer_frame.terrain_height_mapping.zw;
    if (any(normalized < 0.0f) || any(normalized > 1.0f))
    {
        return false;
    }

    uint width, height;
    tex_terrain_height.GetDimensions(width, height);
    float2 grid = normalized * float2(width - 1u, height - 1u);
    uint2 cell  = min(uint2(grid), uint2(width, height) - 2u);
    uint2 chunk = cell / terrain_detail_chunk_cells;
    uint slot   = (uint)tex_terrain_detail_table.Load(int3(chunk, 0));
    if (slot == 0u)
    {
        return false;
    }
    slot -= 1u;

    uint stride = n + 1u;
    uint2 base  = uint2(slot % terrain_detail_blocks_per_row, slot / terrain_detail_blocks_per_row) * (terrain_detail_chunk_cells * stride);
    base       += (cell - chunk * terrain_detail_chunk_cells) * stride;

    float2 f = clamp((grid - float2(cell)) * n, 0.0f, (float)n);
    uint2 i  = min(uint2(f), uint2(n - 1u, n - 1u));
    f       -= float2(i);
    base    += i;

    float h00 = tex_terrain_detail_atlas.Load(int3(base, 0));
    if (h00 < -1e30f)
    {
        return false;
    }
    float h10 = tex_terrain_detail_atlas.Load(int3(base + uint2(1, 0), 0));
    float h01 = tex_terrain_detail_atlas.Load(int3(base + uint2(0, 1), 0));
    float h11 = tex_terrain_detail_atlas.Load(int3(base + uint2(1, 1), 0));
    float local = f.x + f.y <= 1.0f
        ? h00 + f.x * (h10 - h00) + f.y * (h01 - h00)
        : h11 + (1.0f - f.x) * (h01 - h11) + (1.0f - f.y) * (h10 - h11);

    height_out = local + buffer_frame.terrain_height_y;
    return true;
}

float sample_ocean_terrain_height(float2 world_xz, out float valid)
{
    float2 normalized = ocean_terrain_uv(world_xz, valid);
    if (valid < 0.5f)
    {
        return 0.0f;
    }

    float detail = 0.0f;
    if (sample_terrain_detail(world_xz, detail))
    {
        return detail;
    }

    // Match TerrainPlacement::triangle_height and the rendered cell diagonal.
    // Bilinear interpolation invents a curved bed between the triangles; on a
    // 25 m cell its waterline can be metres away from the visible beach.
    uint width, height;
    tex_terrain_height.GetDimensions(width, height);
    float2 p = normalized * float2(width - 1u, height - 1u);
    int2 cell = min(int2(p), int2(width, height) - 2);
    float2 f = p - cell;
    float h00 = tex_terrain_height.Load(int3(cell, 0)).r;
    float h10 = tex_terrain_height.Load(int3(cell + int2(1, 0), 0)).r;
    float h01 = tex_terrain_height.Load(int3(cell + int2(0, 1), 0)).r;
    float h11 = tex_terrain_height.Load(int3(cell + int2(1, 1), 0)).r;
    float bed = f.x + f.y <= 1.0f
        ? h00 + f.x * (h10 - h00) + f.y * (h01 - h00)
        : h11 + (1.0f - f.x) * (h01 - h11) + (1.0f - f.y) * (h10 - h11);
    return bed + buffer_frame.terrain_height_y;
}

// metres of water above the bed, large when there is no terrain
float get_ocean_water_depth(float2 world_xz)
{
    float valid = 0.0f;
    float terrain_y = sample_ocean_terrain_height(world_xz, valid);
    if (valid < 0.5f)
    {
        return 1000.0f;
    }

    return buffer_frame.ocean_sea_level - terrain_y;
}

// long waves ease off in the shallows, a floor keeps the waterline moving
float ocean_cascade_depth_scale(float depth, float wavelength)
{
    float deep = max(wavelength * 0.12f, 8.0f);
    float dry  = 0.25f;
    float s    = smoothstep(dry, deep, max(depth, 0.0f));
    return lerp(0.4f, 1.0f, s);
}

#include "common_ocean_shore.hlsl"

// the interactive fluid dynamics field on top of the fft ocean, see ocean_wake.h
// r = height (m), g = surface whitewater foam, b = subsurface aerated bubbles, a = wake turbulence
// fast 1-tap bilinear lookup with immediate AABB early-out (0 taps outside the 128 m active wake window)
// enclosed asks for the waves of a pool, the field is in one water at a time and the other one reads calm
float4 sample_ocean_wake_fast(float2 world_xz, bool previous = false, bool enclosed = false)
{
    float4 mapping = previous ? buffer_frame.ocean_wake_previous : buffer_frame.ocean_wake;
    if (mapping.w < 0.5f || (buffer_frame.water_body.x > 0.5f) != enclosed)
    {
        return 0.0f;
    }

    float2 local = (world_xz - mapping.xy) * mapping.z;
    float2 edge  = min(local, 1.0f - local);
    float fade   = saturate(min(edge.x, edge.y) * 10.0f);
    if (fade <= 0.0f)
    {
        return 0.0f;
    }

    float2 uv = world_xz * mapping.z;
    float4 wake = previous
        ? tex_ocean_wake_previous.SampleLevel(samplers[sampler_bilinear_wrap], uv, 0.0f)
        : tex_ocean_wake.SampleLevel(samplers[sampler_bilinear_wrap], uv, 0.0f);
    return wake * fade;
}

// combined 4-tap surface query returning (height, foam, bubbles, turbulence) AND C0-continuous central-difference slope;
// using e >= 1 texel with hardware bilinear equals bilinear interpolation of the cell-centered normal map (zero grid facets,
// 4 taps inside the wake window vs 25-30 taps previously, and 0 taps outside the 128 m wake window)
float4 sample_ocean_wake_surface(float2 world_xz, float pixel_footprint, out float2 wake_slope, bool enclosed = false)
{
    wake_slope = 0.0f;
    float4 mapping = buffer_frame.ocean_wake;
    if (mapping.w < 0.5f || (buffer_frame.water_body.x > 0.5f) != enclosed)
    {
        return 0.0f;
    }

    float2 local = (world_xz - mapping.xy) * mapping.z;
    float2 edge  = min(local, 1.0f - local);
    float fade   = saturate(min(edge.x, edge.y) * 10.0f);
    if (fade <= 0.0f)
    {
        return 0.0f;
    }

    float cell  = 1.0f / (mapping.z * 512.0f);
    float e     = max(cell, pixel_footprint * 0.45f);
    float duv   = e * mapping.z;
    float2 uv   = world_xz * mapping.z;

    float4 sx0 = tex_ocean_wake.SampleLevel(samplers[sampler_bilinear_wrap], uv - float2(duv, 0.0f), 0.0f);
    float4 sx1 = tex_ocean_wake.SampleLevel(samplers[sampler_bilinear_wrap], uv + float2(duv, 0.0f), 0.0f);
    float4 sz0 = tex_ocean_wake.SampleLevel(samplers[sampler_bilinear_wrap], uv - float2(0.0f, duv), 0.0f);
    float4 sz1 = tex_ocean_wake.SampleLevel(samplers[sampler_bilinear_wrap], uv + float2(0.0f, duv), 0.0f);

    float2 s  = float2(sx1.x - sx0.x, sz1.x - sz0.x) * (fade / (2.0f * e));
    float sl2 = dot(s, s);
    const float max_slope = 0.85f;
    wake_slope = sl2 > 1e-10f ? s * (max_slope * rsqrt(sl2 + max_slope * max_slope)) : 0.0f;

    float4 avg = (sx0 + sx1 + sz0 + sz1) * (0.25f * fade);
    avg.yzw    = max(avg.yzw, 0.0f);
    return avg;
}

float4 sample_ocean_wake(float2 world_xz, bool previous = false)
{
    return sample_ocean_wake_fast(world_xz, previous);
}

// summed cascade displacement in the undisplaced grid the fft writes into, plus the shore surf
float3 get_ocean_displacement(float2 grid_xz, float depth, out float floor_y)
{
    float3 displacement = 0.0f;
    uint cascades       = buffer_frame.ocean_cascade_count;
    [loop] for (uint c = 0; c < cascades; ++c)
    {
        float L     = buffer_frame.ocean_cascade_length[c];
        float scale = ocean_cascade_depth_scale(depth, L);
        if (scale <= 1e-4f)
        {
            continue;
        }
        float2 uv = grid_xz / L;
        displacement += tex_ocean_displacement.SampleLevel(
            samplers[sampler_bilinear_wrap],
            float3(uv, (float)c),
            0.0f
        ).xyz * scale;
    }
    OceanShore shore = ocean_shore_evaluate(grid_xz, ocean_shore_time(0.0f));
    floor_y          = shore.floor_y;
    return displacement + shore.displacement;
}

// recover the fft grid xz from a displaced world point, g = p - displacement(g)
// 2 fixed-point iterations converge to < 1 cm on ocean cascades while cutting displacement & terrain lookups by 33-67%
float2 get_ocean_grid_xz(float2 world_xz)
{
    float depth    = get_ocean_water_depth(world_xz);
    float2 grid_xz = world_xz;
    float floor_y;
    [loop] for (uint i = 0; i < 2; ++i)
    {
        grid_xz = world_xz - get_ocean_displacement(grid_xz, depth, floor_y).xz;
    }
    return grid_xz;
}

float get_ocean_height(float2 world_xz)
{
    // the same iterations as get_ocean_grid_xz, the last one reads the height where they landed
    float depth    = get_ocean_water_depth(world_xz);
    float2 grid_xz = world_xz;
    float3 displacement;
    float floor_y;
    [loop] for (uint i = 0; i < 3; ++i)
    {
        grid_xz      = i == 0 ? world_xz : world_xz - displacement.xz;
        depth        = i == 2 ? get_ocean_water_depth(grid_xz) : depth;
        displacement = get_ocean_displacement(grid_xz, depth, floor_y);
    }
    return max(buffer_frame.ocean_sea_level + displacement.y, floor_y);
}

// One sunlight path for surface caustics and the participating water medium.
// Air-to-water unpolarized Fresnel transmission. The refracted cosine also
// determines the length of the submerged path through a vertical column.
float ocean_entry_transmission(float incident, out float underwater)
{
    const float n = 1.333f;
    float c = saturate(incident);
    underwater = sqrt(1.0f - (1.0f - c * c) / (n * n));
    float rs = (c - n * underwater) / (c + n * underwater);
    float rp = (n * c - underwater) / (n * c + underwater);
    return 1.0f - 0.5f * (rs * rs + rp * rp);
}

// The wave slope Jacobian focuses the refracted beam; absorption removes light
// along that same path. Apply this to incident light before the surface BRDF.
float3 get_ocean_sun_transmission(float3 position, float3 to_sun, float footprint, bool integrate_disk = true)
{
    if (buffer_frame.ocean_enabled <= 0.5f)
        return 1.0f;
    // Skip expensive FFT displacement + shore lookups on dry surfaces above max wave crest
    // and on deeply submerged surfaces where wave height perturbation is negligible.
    float water_y = buffer_frame.ocean_sea_level;
    float height_delta = position.y - water_y;
    const float max_wave_margin = 6.0f;
    if (height_delta > max_wave_margin)
        return 1.0f;
    float wave_detail = 1.0f - smoothstep(0.5f, 2.0f, footprint);
    if (wave_detail > 0.0f && abs(height_delta) < max_wave_margin)
        water_y = lerp(water_y, get_ocean_height(position.xz), wave_detail);
    float depth = water_y - position.y;
    if (depth <= 0.0f)
        return 1.0f;
    if (to_sun.y <= 0.0f)
        return 0.0f;
    float underwater;
    float transmission = ocean_entry_transmission(to_sun.y, underwater);
    float travel = depth / underwater;
    float2 entry = position.xz + to_sun.xz * (travel / 1.333f);
    // Unresolved wave focus averages to one. Sampling centimetre caustics in
    // kilometre-away fog cells creates flickering dots instead of light shafts.
    float focus = 1.0f;
    float beam_width = max(footprint, travel * 0.0093f);
    float caustic_detail = 1.0f - smoothstep(0.035f, 0.22f, beam_width);
    if (caustic_detail * wave_detail > 0.0f)
    {
        float resolved_focus = 0.0f;
        if (!integrate_disk)
        {
            resolved_focus = get_ocean_caustic(entry, travel);
        }
        else
        {
            // Average irradiance, not wave slopes or the Jacobian: inversion is
            // nonlinear and smoothing slopes alone destroys bright convergences.
            // Integrate a stable disk over the voxel and the sun's angular size.
            float radius = 0.5f * max(footprint, min(travel, 8.0f) * 0.0093f);
            [unroll] for (uint tap = 0u; tap < 8u; ++tap)
            {
                float angle = float(tap) * 2.39996323f;
                float2 offset = float2(cos(angle), sin(angle)) * sqrt((float(tap) + 0.5f) / 8.0f) * radius;
                resolved_focus += get_ocean_caustic(entry + offset, travel) * 0.125f;
            }
        }
        // the ribbons are centimetres wide, eight taps cannot average them over a decimetre cell and every cell lands on a random
        // brightness that flickers with the waves, cells wider than the pattern take its mean of one
        focus = lerp(1.0f, resolved_focus, saturate(buffer_frame.ocean_caustics_intensity) * wave_detail * caustic_detail);
    }
    return lerp(1.0f.xxx, transmission * exp(-get_ocean_extinction() * travel) * focus, saturate(depth / 0.08f));
}

// fast 1d hash
float hash(float p)
{
    // scale input, convert to uint for bit manipulation
    uint u = asuint(p * 3141592653.0f);

    // mix with multiply and xor, normalize to [0,1)
    return float(u * u * 3141592653u) / 4294967295.0f;
}

// Multipliers preserve each species' authored reflectance and leaf detail.
// Adding a constant colour lifts dark foliage and washes out the texture.
// Photographed crowns sit at 1.1 to 1.25 times as much green as red, leaf atlases are usually painted greener,
// so the spread leans olive and yellow instead of adding more green.
static const float3 vegetation_cool     = float3(0.76f, 0.94f, 0.96f);
static const float3 vegetation_greener  = float3(0.92f, 1.02f, 0.84f);
static const float3 vegetation_yellower = float3(1.22f, 1.06f, 0.66f);
static const float3 vegetation_browner  = float3(1.14f, 0.86f, 0.56f);
float3 vegetation_instance_tint(uint instance)
{
    float variation  = hash(instance);
    float brightness = lerp(0.74f, 1.18f, hash(instance * 2654435761u + 17u));
    float3 tint = lerp(vegetation_cool, vegetation_greener, smoothstep(0.0f, 0.36f, variation));
    tint        = lerp(tint, vegetation_yellower, smoothstep(0.36f, 0.78f, variation));
    tint        = lerp(tint, vegetation_browner, smoothstep(0.78f, 1.0f, variation));
    return tint * brightness;
}

// fast 2d hash
float hash(float2 p)
{
    // scale each component, convert to uint2
    uint2 u = asuint(p * float2(141421356.0f, 2718281828.0f));

    // combine with xor, mix, normalize to [0,1)
    return float((u.x ^ u.y) * 3141592653u) / 4294967295.0f;
}

float ocean_foam_noise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    f        = f * f * (3.0f - 2.0f * f);
    float a  = hash(i);
    float b  = hash(i + float2(1.0f, 0.0f));
    float c  = hash(i + float2(0.0f, 1.0f));
    float d  = hash(i + float2(1.0f, 1.0f));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// Signed clearance in the shell's local box. A broad transom tapers to
// the stem along +Z. Keep the cut inside the gunwale even at full roll.
float ocean_hull_clearance(float3 p)
{
    float bow = saturate(p.z);
    float beam = 1.0f - 0.08f * p.z * p.z - 0.89f * bow * bow * bow;
    return max(abs(p.x) - 0.94f * beam, (abs(p.z) - 0.985f) * 2.5f);
}

// the open sea draws its foam out along the wind
float2 ocean_foam_axis()
{
    float2 wind = buffer_frame.wind.xz;
    float speed = length(wind);
    return speed > 1e-3f ? wind / speed : float2(1.0f, 0.0f);
}

// carve the coverage into the same bubble raft the surf wears, a dense core that thins into lace and strands
float shape_ocean_foam(float coverage, float2 grid_xz, float footprint)
{
    return ocean_foam_raft(saturate(coverage), grid_xz, ocean_foam_axis(), footprint);
}

// the fft keeps how recently the water broke, a fresh break is a thick cap, the film it leaves behind has
// thinned to nothing long before the last of that memory has decayed
float ocean_whitecap_coverage(float foam, float2 world_xz)
{
    if (foam <= 1e-4f)
    {
        return 0.0f;
    }
    float coastal_fade = smoothstep(0.15f, 1.5f, max(get_ocean_water_depth(world_xz), 0.0f));
    foam               = saturate(foam);
    return smoothstep(0.025f, 0.85f, foam) * coastal_fade;
}

float ocean_foam_footprint(float view_distance)
{
    return 2.0f * view_distance / max(abs(buffer_frame.projection[1][1]) * floor(buffer_frame.resolution_render.y * buffer_frame.resolution_scale), 1.0f);
}

// a pixel seen across the water covers its footprint over the cosine of the view in depth, foam detail
// sized for the short axis alone aliases into streaks that point at the camera, the geometric mean of
// the two axes keeps the streaks away without blurring the foam close to the camera
float ocean_foam_footprint(float view_distance, float3 water_position)
{
    float3 to_water = water_position - buffer_frame.camera_position;
    float cosine    = abs(to_water.y) / max(length(to_water), 1e-3f);
    return ocean_foam_footprint(view_distance) * rsqrt(max(cosine, 0.03f));
}

// The two travelling shoulders carry foam away from the hull. The lower
// propeller wash holds mostly submerged bubbles, with islands of surface film.
float ocean_wake_foam(float4 wake, float2 grid_xz, float footprint)
{
    float crest = smoothstep(0.18f, 0.66f, wake.x);
    float film = saturate(1.8f * wake.y + 0.18f * wake.z);
    float density = max(0.84f * crest, 0.68f * film);
    if (density < 0.005f)
        return 0.0f;

    // Warp metre-scale eddies in the moving wave grid. Resolve their broken
    // rims separately from the finer bubbles so gaps survive at boat scale.
    float2 p = grid_xz;
    p += 0.75f * ocean_foam_warp(p, 0.76f, footprint, 151, 157);
    p += 0.19f * ocean_foam_warp(p, 0.21f, footprint, 163, 167);
    float field = ocean_foam_band(p, 0.60f, footprint, 173)
                + 0.60f * ocean_foam_band(p, 0.22f, footprint, 179)
                + 0.48f * ocean_foam_band(p, 0.077f, footprint, 181);
    float edge = field + 0.52f * density - 0.45f;
    float patches = smoothstep(-0.10f, 0.12f, edge);
    float lace = 1.0f - smoothstep(0.0f, 0.056f + footprint, abs(edge + 0.12f));
    float coverage = max(patches, 0.46f * lace);
    return density * lerp(coverage, 0.55f * density, smoothstep(0.07f, 0.48f, footprint));
}

// Residual whitewater survives in troughs; only production depends on compression.
// The beach whitewater comes from the breaking surf and its swash, not from a band around the waterline.
// churn is the unshaped coverage, where the water was broken up whether or not the lace left foam on this pixel
float get_ocean_foam(float2 grid_xz, float3 water_position, float view_distance, out float wave_activity, out float churn, out float wake)
{
    float foam   = 0.0f;
    float depth = get_ocean_water_depth(grid_xz);
    wave_activity = 0.0f;
    uint cascades = buffer_frame.ocean_cascade_count;
    [loop] for (uint c = 0; c < cascades; ++c)
    {
        float2 uv = grid_xz / buffer_frame.ocean_cascade_length[c];
        float4 sample_ocean = tex_ocean_normal.SampleLevel(samplers[sampler_bilinear_wrap], float3(uv, (float)c), 0.0f);
        foam = max(foam, sample_ocean.z);
        float scale = ocean_cascade_depth_scale(depth, buffer_frame.ocean_cascade_length[c]);
        wave_activity += max(sample_ocean.w, 0.0f) * scale * scale;
    }
    wave_activity = sqrt(wave_activity);
    float footprint = ocean_foam_footprint(view_distance, water_position);
    // Offshore crest foam hands over to the wash as waves run onto the beach.
    // Keeping both masks here produces a second white band behind the lip.
    float whitecap = ocean_whitecap_coverage(foam, water_position.xz);
    float shaped = shape_ocean_foam(whitecap, grid_xz, footprint);
    // whitewater a hull churns up trails behind it: fresh frothy surface foam + lingering subsurface bubble cloud
    float4 wake_sample  = sample_ocean_wake(water_position.xz);
    float wake_coverage = saturate(wake_sample.y);
    float wake_bubbles  = saturate(wake_sample.z);
    wake                = ocean_wake_foam(wake_sample, grid_xz, footprint);
    churn = saturate(max(whitecap, max(wake_coverage, wake_bubbles)));
    return saturate(shaped);
}

// Analytic FFT slopes, filtered by projected pixel size across the water.
// resolved is the share of the slope variance still carried by the normal, the rest belongs in roughness
void sample_ocean_surface(float2 grid_xz, float3 water_position, float view_distance, out float3 normal, out float foam, out float resolved, out float wake_turbulence, out float3 surf)
{
    uint cascades     = buffer_frame.ocean_cascade_count;
    float2 slope      = 0.0f;
    float depth       = get_ocean_water_depth(grid_xz);
    foam              = 0.0f;
    resolved          = 0.0f;
    float weight_sum  = 0.0f;
    float footprint = ocean_foam_footprint(view_distance, water_position);
    // A grazing pixel is long in depth but still resolves waves across the
    // view. Bias the area width toward the short axis for directional slopes.
    // Keep the full area width for foam, shore geometry and the wake.
    float slope_width = sqrt(footprint * ocean_foam_footprint(view_distance));

    [loop] for (uint c = 0; c < cascades; ++c)
    {
        float L    = buffer_frame.ocean_cascade_length[c];
        // The k^-4 tail contributes equal slope variance per octave.
        // Integrate up to the pixel Nyquist frequency, then transfer the
        // missing variance to the BRDF. Amplitudes scale as sqrt(variance).
        float low = c == 0u ? 1.0f : 3.5f;
        float high = c + 1u == cascades ? 192.0f : 14.0f;
        float weight = log2(high / low);
        float limit = L / max(2.0f * slope_width, 1e-5f);
        float fraction = saturate(log2(max(limit / low, 1.0f)) / weight);
        float fade = sqrt(fraction) * smoothstep(0.0f, 0.25f, fraction);
        resolved += fade * fade * weight;
        weight_sum += weight;

        if (fade <= 1e-4f && c >= 2u)
        {
            continue;
        }

        float2 uv = grid_xz / L;
        float4 slope_foam = tex_ocean_normal.SampleLevel(
            samplers[sampler_bilinear_wrap],
            float3(uv, (float)c),
            0.0f
        );
        slope  += slope_foam.xy * fade * ocean_cascade_depth_scale(depth, L);
        foam    = max(foam, slope_foam.z);
    }
    resolved = weight_sum > 0.0f ? resolved / weight_sum : 1.0f;

    float str       = buffer_frame.ocean_normal_strength;
    slope          *= str;

    // the surf is analytic, differentiate its displaced surface in the fft grid like the vertices do
    float time       = ocean_shore_time(0.0f);
    OceanShore shore = ocean_shore_evaluate(grid_xz, time, footprint);
    if (shore.height > 0.0f || shore.floor_y > -1000.0f)
    {
        float eps  = clamp(footprint, 0.1f, 2.0f);
        float3 p0  = ocean_shore_surface(shore, grid_xz);
        float3 edges[2];
        [loop] for (uint axis = 0; axis < 2; ++axis)
        {
            float2 tap  = grid_xz + (axis == 0 ? float2(eps, 0.0f) : float2(0.0f, eps));
            edges[axis] = ocean_shore_surface(ocean_shore_evaluate(tap, time, footprint), tap) - p0;
        }
        float3 n   = cross(edges[1], edges[0]);
        slope     += -n.xz / max(n.y, 1e-4f);
    }

    // interactive wake slopes stay crisp close up and anti-alias smoothly into the distance (4 bilinear taps, 0 outside window)
    float2 wake_slope;
    float4 wake_sample = sample_ocean_wake_surface(water_position.xz, footprint, wake_slope);
    wake_turbulence    = wake_sample.w;
    slope             += wake_slope * (1.0f - smoothstep(2.0f, 7.0f, footprint));
    normal             = normalize(float3(-slope.x, 1.0f, -slope.y));

    foam = shape_ocean_foam(ocean_whitecap_coverage(foam, water_position.xz), grid_xz, footprint);
    foam = max(foam, ocean_wake_foam(wake_sample, grid_xz, footprint));
    // the surf travels to the composition pass in the g-buffer, a near vertical face has no unique grid point to
    // recover from its position, foam looked up that way steps along the mesh rows
    surf = float3(ocean_shore_foam_shape(shore, water_position.xz, footprint), shore.crest * smoothstep(0.35f, 1.1f, shore.height), shore.steepness);
    foam = saturate(max(foam, surf.x));
}

// walls stop the waves that are longer than the water is wide, the same spectrum as the sea in a smaller box.
// The shortest cascade shrinks with the box instead, a fountain then has the steepness of a pool with waves of its own size.
// length is what the cascade spans there, x scales its height and y its slope, the same as GetWaterHeight in ocean.cpp
float2 water_body_cascade(uint cascade, float fetch, out float length)
{
    length  = buffer_frame.ocean_cascade_length[cascade];
    float s = saturate(2.0f * fetch / length);
    if (cascade + 1u == buffer_frame.ocean_cascade_count)
    {
        length *= max(s, 0.02f);
        return float2(s, 1.0f);
    }
    return s * s;
}

bool water_body_has_wake(float level)
{
    return buffer_frame.water_body.x > 0.5f && abs(level - buffer_frame.water_body.y) < 0.06f;
}

// metres the fft and everything that moves in the water lift a pool, its walls keep it from moving sideways
float water_body_height(float2 world_xz, float level, MaterialParameters material, bool previous)
{
    float height = 0.0f;
    if (buffer_frame.water_body.z > 0.5f)
    {
        [loop] for (uint c = 0; c < buffer_frame.ocean_cascade_count; ++c)
        {
            float L;
            float scale = water_body_cascade(c, material.height, L).x;
            if (scale <= 0.01f)
            {
                continue;
            }
            float3 uv = float3(world_xz / L, (float)c);
            height   += scale * (previous
                ? tex_ocean_displacement_previous.SampleLevel(samplers[sampler_bilinear_wrap], uv, 0.0f).y
                : tex_ocean_displacement.SampleLevel(samplers[sampler_bilinear_wrap], uv, 0.0f).y);
        }
        float limit = min(material.thickness * 0.09f, 0.25f);
        height      = limit * tanh(height * material.normal / max(limit, 1e-4f));
    }
    if (water_body_has_wake(level))
    {
        height += sample_ocean_wake_fast(world_xz, previous, true).x;
    }
    return height;
}

float2 water_body_wave_slope(float2 world_xz, float slope_width, float fetch)
{
    float2 slope  = 0.0f;
    uint cascades = buffer_frame.ocean_cascade_count;
    [loop] for (uint c = 0; c < cascades; ++c)
    {
        float L;
        float scale = water_body_cascade(c, fetch, L).y;
        // the same hand over to the pixel footprint as sample_ocean_surface
        float low      = c == 0u ? 1.0f : 3.5f;
        float high     = c + 1u == cascades ? 192.0f : 14.0f;
        float limit    = L / max(2.0f * slope_width, 1e-5f);
        float fraction = saturate(log2(max(limit / low, 1.0f)) / log2(high / low));
        float fade     = sqrt(fraction) * smoothstep(0.0f, 0.25f, fraction) * scale;
        if (fade <= 0.01f)
        {
            continue;
        }
        slope += tex_ocean_normal.SampleLevel(samplers[sampler_bilinear_wrap], float3(world_xz / L, (float)c), 0.0f).xy * fade;
    }
    return slope;
}

// slope and minus the laplacian of a pool surface, the curvature is what focuses sunlight on its floor
void sample_water_body(float3 water_position, float level, float view_distance, MaterialParameters material, out float2 slope, out float curvature, out float foam)
{
    slope     = 0.0f;
    curvature = 0.0f;
    foam      = 0.0f;
    float2 p          = water_position.xz;
    float footprint   = ocean_foam_footprint(view_distance, water_position);
    float slope_width = sqrt(footprint * ocean_foam_footprint(view_distance));
    if (buffer_frame.water_body.z > 0.5f && material.normal > 0.0f)
    {
        float e   = max(0.04f, footprint);
        float2 s0 = water_body_wave_slope(p, slope_width, material.height);
        float2 sx = water_body_wave_slope(p + float2(e, 0.0f), slope_width, material.height);
        float2 sz = water_body_wave_slope(p + float2(0.0f, e), slope_width, material.height);
        slope     = s0 * material.normal;
        curvature = -((sx.x - s0.x) + (sz.y - s0.y)) * material.normal / e;
    }
    if (water_body_has_wake(level))
    {
        float2 wake_slope;
        float4 wake = sample_ocean_wake_surface(p, footprint, wake_slope, true);
        float cell  = 1.0f / (buffer_frame.ocean_wake.z * 512.0f);
        float e     = max(1.5f * cell, footprint);
        float h     = sample_ocean_wake_fast(p, false, true).x;
        float sum   = sample_ocean_wake_fast(p + float2(e, 0.0f), false, true).x + sample_ocean_wake_fast(p - float2(e, 0.0f), false, true).x
                    + sample_ocean_wake_fast(p + float2(0.0f, e), false, true).x + sample_ocean_wake_fast(p - float2(0.0f, e), false, true).x;
        float fade  = 1.0f - smoothstep(4.0f * cell, 16.0f * cell, footprint);
        slope      += wake_slope * fade;
        curvature  += (4.0f * h - sum) / (e * e) * fade;
        // the froth a boat leaves at sea, its rafts shrink with the cells of the field so a jet gets palm wide ones
        float size  = 4.0f * cell;
        foam        = ocean_wake_foam(float4(wake.x / size, wake.yzw), p / size, footprint / size);
    }
}

// chromaticity preserving hdr clamp, the engine sky panorama is clamped to keep huge sun
// radiance values inside the 16 bit storage range, a channel wise min(color, cap) would
// saturate every channel to the cap whenever any single channel exceeded it which is the
// case for the sun disc at every preset (a warm tinted (146, 136, 127) at the day preset
// for example clips to a flat (100, 100, 100) and looks like a laboratory grade flat white
// even though the source color carries the directional light's temperature), this helper
// scales the whole color by a single factor when its peak channel exceeds the cap so the
// warm or cool tint from the directional light survives the hdr to ldr range reduction
float3 hdr_clamp_chroma(float3 color, float max_value)
{
    float peak = max(color.r, max(color.g, color.b));
    return (peak > max_value) ? color * (max_value / peak) : color;
}

/*------------------------------------------------------------------------------
    SATURATE
------------------------------------------------------------------------------*/
float  saturate_16(float x)  { return clamp(x, 0.0f, FLT_MAX_16U); }
float2 saturate_16(float2 x) { return clamp(x, 0.0f, FLT_MAX_16U); }
float3 saturate_16(float3 x) { return clamp(x, 0.0f, FLT_MAX_16U); }
float4 saturate_16(float4 x) { return clamp(x, 0.0f, FLT_MAX_16U); }

/*------------------------------------------------------------------------------
    VALIDATE (used because AMD SSSR is full of issues)
------------------------------------------------------------------------------*/
// nan propagates through addition so a single any check on the combined value catches the bad
// case in one shot instead of running isnan and a select per component
float validate_output(float value)
{
    value = saturate_16(value);
    return isnan(value) ? 1.0f : value;
}

float2 validate_output(float2 value)
{
    value = saturate_16(value);
    return any(isnan(value)) ? float2(1.0f, 1.0f) : value;
}

float3 validate_output(float3 value)
{
    value = saturate_16(value);
    return any(isnan(value)) ? float3(1.0f, 1.0f, 1.0f) : value;
}

float4 validate_output(float4 value)
{
    value = saturate_16(value);
    return any(isnan(value)) ? float4(1.0f, 1.0f, 1.0f, 1.0f) : value;
}

/*------------------------------------------------------------------------------
    PACK/UNPACK
------------------------------------------------------------------------------*/
float3 unpack(float3 value) { return value * 2.0f - 1.0f; }
float3 pack(float3 value)   { return value * 0.5f + 0.5f; }
float2 unpack(float2 value) { return value * 2.0f - 1.0f; }
float2 pack(float2 value)   { return value * 0.5f + 0.5f; }
float  unpack(float value)  { return value * 2.0f - 1.0f; }
float  pack(float value)    { return value * 0.5f + 0.5f; }

/*------------------------------------------------------------------------------
    FAST MATH APPROXIMATIONS
------------------------------------------------------------------------------*/
float fast_sqrt(float x)
{
    return (float)(asfloat(0x1fbd1df5 + (asint(x) >> 1)));
}

float fast_length(float3 v)
{
    float length_squared = dot(v, v);
    return fast_sqrt(length_squared);
}

float fast_sin(float x)
{
    const float B = 4 / PI;
    const float C = -4 / PI2;
    const float P = 0.225;

    float y = B * x + C * x * abs(x);
    y = P * (y * abs(y) - y) + y;
    
    return y;
}

float fast_cos(float x)
{
   return abs(abs(x) / PI2 % 4 - 2) - 1;
}

float fast_acos(float in_x)
{
    float x   = abs(in_x);
    float res = -0.156583f * x + PI_HALF;
    res      *= fast_sqrt(1.0f - x);
    return (in_x >= 0) ? res : PI - res;
}

/*------------------------------------------------------------------------------
    TRANSFORMATIONS
------------------------------------------------------------------------------*/
float3 world_to_view(float3 x, bool is_position = true)
{
    return mul(float4(x, (float)is_position), get_view()).xyz;
}

float3 world_to_ndc(float3 x, bool is_position = true)
{
    float4 ndc = mul(float4(x, (float)is_position), get_view_projection());
    return ndc.xyz / ndc.w;
}

float3 world_to_ndc(float3 x, float4x4 transform) // shadow mapping
{
    float4 ndc = mul(float4(x, 1.0f), transform);
    return ndc.xyz / ndc.w;
}

float3 view_to_ndc(float3 x, bool is_position = true)
{
    float4 ndc = mul(float4(x, (float)is_position), get_projection());
    return ndc.xyz / ndc.w;
}

float2 world_to_uv(float3 x, bool is_position = true)
{
    float4 uv = mul(float4(x, (float)is_position), get_view_projection());
    return (uv.xy / uv.w) * float2(0.5f, -0.5f) + 0.5f;
}

float3 view_to_world(float3 x, bool is_position = true)
{
     return mul(float4(x, (float)is_position), get_view_inverted()).xyz;
}

float2 view_to_uv(float3 x, bool is_position = true)
{
    float4 uv = mul(float4(x, (float)is_position), get_projection());
    return (uv.xy / uv.w) * float2(0.5f, -0.5f) + 0.5f;
}

float2 ndc_to_uv(float2 x)
{
    return x * float2(0.5f, -0.5f) + 0.5f;
}

float2 ndc_to_uv(float3 x)
{
    return x.xy * float2(0.5f, -0.5f) + 0.5f;
}

float2 uv_to_ndc(float2 uv)
{
    return float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f); // flip y for dx style
}

float2 get_render_resolution_active()
{
    return max(floor(buffer_frame.resolution_render * buffer_frame.resolution_scale), float2(1.0f, 1.0f));
}

// true when the ndc bounds of a triangle hold no pixel center, such a triangle draws nothing
// size alone cannot tell, a triangle far smaller than a pixel still owns the pixel whose center it covers,
// rejecting those by size opens holes in meshes that are denser than the pixel grid
bool triangle_misses_pixel_centers(float2 ndc_min, float2 ndc_max)
{
    // the rasterizer snaps vertices to 1/256 of a pixel, the guard keeps a triangle that only reaches a center after the snap
    const float guard = 1.0f / 128.0f;
    float2 resolution = get_render_resolution_active();
    float2 px_min     = (ndc_min * 0.5f + 0.5f) * resolution - guard;
    float2 px_max     = (ndc_max * 0.5f + 0.5f) * resolution + guard;
    return any(round(px_min) == round(px_max));
}

float2 get_render_uv_scale()
{
    return get_render_resolution_active() / max(buffer_frame.resolution_render, float2(1.0f, 1.0f));
}

float2 get_render_uv_scale_previous()
{
    float2 active = max(floor(buffer_frame.resolution_render * buffer_frame.resolution_scale_previous), float2(1.0f, 1.0f));
    return active / max(buffer_frame.resolution_render, float2(1.0f, 1.0f));
}

// Map sample centers without a normalized-UV round trip. FP32 division followed
// by multiplication can fall below an integer boundary and select another surface.
uint2 restir_guide_pixel(uint2 pixel, uint2 sample_size, uint2 guide_size)
{
    return min(((2u * pixel + 1u) * guide_size) / (2u * sample_size), guide_size - 1u);
}

// Reconstruction also needs centers just outside the image to bracket edge
// pixels. Signed integer division truncates; correct it to floor for negatives.
float2 restir_guide_center(int2 pixel, uint2 sample_size, uint2 guide_size)
{
    int2 numerator = (2 * pixel + 1) * int2(guide_size);
    int2 denominator = 2 * int2(sample_size);
    int2 mapped = numerator / denominator;
    mapped -= int2(numerator.x < 0 && numerator.x % denominator.x != 0 ? 1 : 0,
                   numerator.y < 0 && numerator.y % denominator.y != 0 ? 1 : 0);
    return float2(mapped) + 0.5f;
}

float2 render_uv_to_screen_uv(float2 uv)
{
    return uv / get_render_uv_scale();
}

float2 screen_uv_to_render_uv(float2 uv)
{
    return uv * get_render_uv_scale();
}

// render targets keep their full size, resolution scale only fills the top left get_render_uv_scale() of them
bool is_valid_render_uv(float2 uv)
{
    float2 uv_max = get_render_uv_scale();
    return uv.x >= 0.0f && uv.y >= 0.0f && uv.x <= uv_max.x && uv.y <= uv_max.y;
}

// rotate uv in 90 degree increments: 0 = 0, 1 = 90, 2 = 180, 3 = 270
float2 rotate_uv_90(float2 uv, float rotation_index)
{
    uint r = uint(rotation_index) & 3;
    float2 centered = uv - 0.5f;
    float2 rotated  = centered;
    if (r == 1)      rotated = float2(-centered.y,  centered.x); // 90 ccw
    else if (r == 2) rotated = float2(-centered.x, -centered.y); // 180
    else if (r == 3) rotated = float2( centered.y, -centered.x); // 270 ccw
    return rotated + 0.5f;
}

float2 compute_world_space_uv(float3 position_world, float3 normal_world)
{
    float3 normal = normalize(normal_world);
    float3 axis_v = float3(0.0f, 1.0f, 0.0f) - normal * dot(float3(0.0f, 1.0f, 0.0f), normal);

    // horizontal surfaces need a second reference axis because world up collapses onto the normal.
    if (dot(axis_v, axis_v) < 1e-4f)
        axis_v = float3(0.0f, 0.0f, -1.0f) - normal * dot(float3(0.0f, 0.0f, -1.0f), normal);

    axis_v = normalize(axis_v);

    // keep v aligned with world up on walls and slopes, while u follows the surface plane.
    float3 axis_u = normalize(cross(axis_v, normal));

    return float2(dot(position_world, axis_u), dot(position_world, axis_v));
}

/*------------------------------------------------------------------------------
    NORMAL
------------------------------------------------------------------------------*/
// reconstruct normal z, x and y components have to be in a -1 to 1 range.
float3 reconstruct_normal_z(float2 normal)
{
    float z = sqrt(saturate(1.0f - dot(normal, normal)));
    return float3(normal, z);
}

/*------------------------------------------------------------------------------
    G-BUFFER NORMAL AND MATERIAL
------------------------------------------------------------------------------*/
// both targets are r32_uint, half the bandwidth of the rgba16f normal they replace
// normal:   octahedral x 12 | octahedral y 12 | material index bits 0-7
// material: roughness 8 | decal coverage or flake code 8 | occlusion 6 | metalness 4 | material index bits 8-13
// a zero normal word is a cleared texel, the encoder never produces one
float2 gbuffer_octahedral_encode(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 e = n.xy;
    if (n.z < 0.0f)
    {
        float2 sign_not_zero = float2(e.x >= 0.0f ? 1.0f : -1.0f, e.y >= 0.0f ? 1.0f : -1.0f);
        e = (1.0f - abs(n.yx)) * sign_not_zero;
    }
    return e;
}

float3 gbuffer_octahedral_decode(float2 e)
{
    float3 n = float3(e, 1.0f - abs(e.x) - abs(e.y));
    float  t = saturate(-n.z);
    n.xy    += float2(n.x >= 0.0f ? -t : t, n.y >= 0.0f ? -t : t);
    return normalize(n);
}

uint gbuffer_pack_normal(float3 normal, uint material_index)
{
    uint2 q    = (uint2)round(saturate(gbuffer_octahedral_encode(normal) * 0.5f + 0.5f) * 4095.0f);
    uint  word = q.x | (q.y << 12u);
    // every corner of the folded square is -z, so the corner at zero moves to the opposite one
    word = word == 0u ? 0xFFFFFFu : word;
    return word | ((material_index & 0xFFu) << 24u);
}

float3 gbuffer_unpack_normal(uint packed)
{
    if ((packed & 0xFFFFFFu) == 0u)
    {
        return 0.0f;
    }

    float2 q = float2(packed & 0xFFFu, (packed >> 12u) & 0xFFFu);
    return gbuffer_octahedral_decode(q * (2.0f / 4095.0f) - 1.0f);
}

float3 gbuffer_unpack_normal(uint2 packed)
{
    return gbuffer_unpack_normal(packed.x);
}

float3 gbuffer_unpack_geometric_normal(uint2 packed)
{
    return gbuffer_unpack_normal(packed.y);
}

// Reserve the polygon normal for ray offsets. On rounded skin, a separate
// bit selects the continuous shading normal for spatial and temporal filters.
static const uint gbuffer_smooth_skin = 2u;
static const uint gbuffer_terrain     = 4u;

float3 gbuffer_filter_normal(uint2 packed)
{
    bool smooth_surface = (packed.y & (gbuffer_smooth_skin << 24u)) != 0u;
    return gbuffer_unpack_normal(smooth_surface || (packed.y & 0xffffffu) == 0u ? packed.x : packed.y);
}

// occlusion and metalness are dithered into their narrow fields, the temporal resolve averages the steps away
uint gbuffer_pack_material(float roughness, float metalness, float paint, float occlusion, uint material_index, float dither)
{
    uint r = (uint)round(saturate(roughness) * 255.0f);
    uint p = (uint)round(saturate(paint) * 255.0f);
    uint o = min((uint)(saturate(occlusion) * 63.0f + dither), 63u);
    uint m = min((uint)(saturate(metalness) * 15.0f + dither), 15u);
    return r | (p << 8u) | (o << 16u) | (m << 22u) | (((material_index >> 8u) & 0x3Fu) << 26u);
}

// same channel order as the former rgba8 target, r roughness, g metalness, b decal or flake code, a occlusion
float4 gbuffer_unpack_material(uint packed)
{
    return float4(
        float(packed & 0xFFu) / 255.0f,
        float((packed >> 22u) & 0xFu) / 15.0f,
        float((packed >> 8u) & 0xFFu) / 255.0f,
        float((packed >> 16u) & 0x3Fu) / 63.0f
    );
}

// orthonormal tangent basis around a unit normal (Duff et al. 2017) for packing a tangent direction into 8 bits
void gbuffer_tangent_basis(float3 n, out float3 b1, out float3 b2)
{
    float s = n.z >= 0.0f ? 1.0f : -1.0f;
    float a = -1.0f / (s + n.z);
    float b = n.x * n.y * a;
    b1      = float3(1.0f + s * n.x * n.x * a, s * b, -s * n.x);
    b2      = float3(b, s + n.y * n.y * a, -n.y);
}

// packs a world-space strand or iris direction into [1/255..1], reserving 0 for surfaces without a direction
float gbuffer_pack_tangent(float3 n, float3 t)
{
    float3 proj = t - n * dot(t, n);
    float len2  = dot(proj, proj);
    if (len2 < 1e-6f)
    {
        return 0.0f;
    }
    proj *= rsqrt(len2);
    float3 b1, b2;
    gbuffer_tangent_basis(n, b1, b2);
    float angle = atan2(dot(proj, b2), dot(proj, b1));
    float u     = frac(angle * (0.5f / PI) + 1.0f);
    return (1.0f + floor(u * 254.0f + 0.5f)) / 255.0f;
}

float3 gbuffer_unpack_tangent(float3 n, float packed_b, out bool has_tangent)
{
    if (packed_b <= (0.5f / 255.0f))
    {
        has_tangent = false;
        return float3(0.0f, -1.0f, 0.0f);
    }
    has_tangent = true;
    float u     = saturate((packed_b * 255.0f - 1.0f) / 254.0f);
    float angle = u * PI2;
    float3 b1, b2;
    gbuffer_tangent_basis(n, b1, b2);
    return normalize(b1 * cos(angle) + b2 * sin(angle));
}

// The reflected environment is broad across the fiber and attenuated
// along its axis. Use the same visibility for probe and traced reflections.
float hair_environment_weight(float3 n, float3 v, float packed_tangent, float ao)
{
    bool strand;
    float3 t = gbuffer_unpack_tangent(n, packed_tangent, strand);
    if (!strand)
        return 0.03f;

    float axial = dot(t, v);
    float transverse = saturate(1.0f - axial * axial);
    float exposure = smoothstep(0.48f, 1.0f, ao);
    return lerp(0.05f, 0.38f, transverse * transverse) * exposure;
}

uint gbuffer_unpack_material_index(uint normal_packed, uint material_packed)
{
    return (normal_packed >> 24u) | ((material_packed >> 26u) << 8u);
}

uint gbuffer_unpack_material_index(uint2 normal_packed, uint material_packed)
{
    return gbuffer_unpack_material_index(normal_packed.x, material_packed);
}

// integer targets cannot be sampled, this is the texel a point clamp sampler would pick
uint2 gbuffer_texel(float2 uv)
{
    uint2 size;
    tex_normal.GetDimensions(size.x, size.y);
    return (uint2)clamp(uv * float2(size), 0.0f, float2(size) - 1.0f);
}

uint2 gbuffer_texel(uint2 pos)
{
    uint2 size;
    tex_normal.GetDimensions(size.x, size.y);
    return min(pos, size - 1u);
}

float3 get_normal(uint2 pos)
{
    return gbuffer_unpack_normal(tex_normal[gbuffer_texel(pos)]);
}

float3 get_normal(float2 uv)
{
    return gbuffer_unpack_normal(tex_normal[gbuffer_texel(uv)]);
}

float3 get_geometric_normal(float2 uv)
{
    return gbuffer_unpack_geometric_normal(tex_normal[gbuffer_texel(uv)]);
}

float4 get_material(float2 uv)
{
    return gbuffer_unpack_material(tex_material[gbuffer_texel(uv)]);
}

uint get_material_index(float2 uv)
{
    uint2 texel = gbuffer_texel(uv);
    return gbuffer_unpack_material_index(tex_normal[texel], tex_material[texel]);
}

float3 get_normal_view_space(uint2 pos)
{
    return normalize(mul(float4(get_normal(pos), 0.0f), get_view()).xyz);
}

float3 get_normal_view_space(float2 uv)
{
    return normalize(mul(float4(get_normal(uv), 0.0f), get_view()).xyz);
}

float3x3 make_tangent_to_world_matrix(float3 n, float3 t)
{
    // re-orthogonalize T with respect to N
    t = normalize(t - dot(t, n) * n);
    // compute bitangent
    float3 b = cross(n, t);
    // create matrix
    return float3x3(t, b, n); 
}

// the vertex tangent carries no handedness, +1 where cross(n, t) runs along +v, -1 where the uv layout is mirrored,
// dp and duv are any two position and uv deltas on the surface (screen derivatives or triangle edges)
float uv_handedness(float3 n, float3 t, float3 dp1, float3 dp2, float2 duv1, float2 duv2)
{
    float det     = duv1.x * duv2.y - duv2.x * duv1.y;
    float3 dp_dv  = duv1.x * dp2 - duv2.x * dp1; // scaled by det
    return dot(cross(n, t), dp_dv) * det < 0.0f ? -1.0f : 1.0f;
}

float3x3 make_world_to_tangent_matrix(float3 n, float3 t)
{
    return transpose(make_tangent_to_world_matrix(n, t));
}

/*------------------------------------------------------------------------------
    DEPTH - REVERSE-Z
------------------------------------------------------------------------------*/
float get_depth(const uint2 position)
{
    return tex_depth[position].r;
}

float get_depth(const float2 uv)
{
#if defined(API_WEBGPU)
    // webgpu can't filter depth textures
    return tex_depth.SampleLevel(samplers[sampler_point_clamp], uv, 0).r;
#else
    return tex_depth.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0).r;
#endif
}

float linearize_depth(const float z)
{
    float near = buffer_frame.camera_near;
    float far  = buffer_frame.camera_far;
    float z_b  = z;
    float z_n  = 2.0f * z_b - 1.0f;
    return 2.0f * far * near / (near + far - z_n * (near - far));
}

float get_linear_depth(const uint2 pos)
{
    return linearize_depth(get_depth(pos));
}

float get_linear_depth(const float2 uv)
{
    return linearize_depth(get_depth(uv));
}

// unjittered overlays vs jittered depth, sample the depth texel the geometry actually wrote
bool is_occluded_by_scene(float4 position_ss)
{
    float2 uv = position_ss.xy / buffer_frame.resolution_output;
    uv       += buffer_frame.taa_jitter_current * float2(0.5f, -0.5f);
    float scene_depth = tex_depth.SampleLevel(samplers[sampler_point_clamp], uv, 0).r;
    return position_ss.z < scene_depth;
}

/*------------------------------------------------------------------------------
    POSITION
------------------------------------------------------------------------------*/
float3 get_position(float z, float2 uv)
{
    float x          = uv.x * 2.0f - 1.0f;
    float y          = (1.0f - uv.y) * 2.0f - 1.0f;
    float4 pos_clip  = float4(x, y, z, 1.0f);
    float4 pos_world = mul(pos_clip, get_view_projection_inverted());
    return pos_world.xyz / pos_world.w;
}

// explicit-view overload: used by raster pixel shaders in multiview passes where the per-fragment
// eye must be selected via SV_ViewID rather than the (static) buffer_pass.eye_index push constant.
float3 get_position_for_view(float z, float2 uv, uint view_id)
{
    float x          = uv.x * 2.0f - 1.0f;
    float y          = (1.0f - uv.y) * 2.0f - 1.0f;
    float4 pos_clip  = float4(x, y, z, 1.0f);
    float4 pos_world = mul(pos_clip, get_view_projection_inverted_for_view(view_id));
    return pos_world.xyz / pos_world.w;
}

float3 get_position(float2 uv)
{
    return get_position(get_depth(uv), render_uv_to_screen_uv(uv));
}

float3 get_position(uint2 pos)
{
    const float2 uv = (pos + 0.5f) / get_render_resolution_active();
    return get_position(get_depth(pos), uv);
}

float3 get_position_view_space(uint2 pos)
{
    return mul(float4(get_position(pos), 1.0f), get_view()).xyz;
}

float3 get_position_view_space(float2 uv)
{
    return mul(float4(get_position(get_depth(uv), render_uv_to_screen_uv(uv)), 1.0f), get_view()).xyz;
}

/*------------------------------------------------------------------------------
    VELOCITY
------------------------------------------------------------------------------*/
float2 get_velocity_uv(uint2 pos)
{
    return tex_velocity[pos].xy;
}

float2 get_velocity_uv(float2 uv)
{
    return tex_velocity.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0).xy;
}

/*------------------------------------------------------------------------------
    VIEW DIRECTION
------------------------------------------------------------------------------*/
float3 get_view_direction(float3 position_world)
{
    return normalize(position_world - get_camera_position());
}

float3 get_view_direction(float depth, float2 uv)
{
    return get_view_direction(get_position(depth, uv));
}

float3 get_view_direction(float2 uv)
{
    return get_view_direction(get_position(get_depth(uv), render_uv_to_screen_uv(uv)));
}

float3 get_view_direction(uint2 pos, float2 resolution)
{
    const float2 uv = (pos + 0.5f) / resolution;
    return get_view_direction(uv);
}

float3 get_view_direction_view_space(float2 uv)
{
    return mul(float4(get_view_direction(get_position(get_depth(uv), render_uv_to_screen_uv(uv))), 0.0f), get_view()).xyz;
}

float3 get_view_direction_view_space(uint2 pos, float2 resolution)
{
    const float2 uv = (pos + 0.5f) / resolution;
    return get_view_direction_view_space(uv);
}

float3 get_view_direction_view_space(float3 position_world)
{
    return mul(float4(get_view_direction(position_world), 0.0f), get_view()).xyz;
}

/*------------------------------------------------------------------------------
    DIRECTION UV
------------------------------------------------------------------------------*/
float2 direction_sphere_uv(float3 direction)
{
    float u = 0.5f + atan2(direction.z, direction.x) / PI2;
    float v = 0.5f - asin(direction.y) / PI;

    return float2(u, v);
}

// The analytic sun already supplies the beam at surface hits. Exclude its
// disc and the mip-2 filter halo from bounced light only (cos(0.05)).
float3 sample_indirect_sky(float3 dir, uint light_count)
{
    if (light_count > 0u)
    {
        LightParameters sun = light_parameters[0];
        if ((sun.flags & 1u) != 0u && sun.intensity > 0.0f && dot(dir, -sun.direction) >= 0.99875f)
            return 0.0f;
    }
    return tex3.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(dir), 2.0f).rgb;
}

/*------------------------------------------------------------------------------
    LUMINANCE
------------------------------------------------------------------------------*/
// rec.709 luminance weights, correct for the engine's linear srgb working space
static const float3 srgb_color_space_coefficient = float3(0.2126f, 0.7152f, 0.0722f);

float luminance(float3 color)
{
    return max(dot(color, srgb_color_space_coefficient), FLT_MIN);
}

float luminance(float4 color)
{
    return max(dot(color.rgb, srgb_color_space_coefficient), FLT_MIN);
}

/*------------------------------------------------------------------------------
    RAY TRACED SHADOW MASKS
------------------------------------------------------------------------------*/
// the sun mask and every local light slice share one layout
// r = visibility luminance, g = blocker distance, b = red visibility, a = blue visibility
// green follows from the luminance, every channel stays linear so the masks can be filtered, blurred and
// averaged like a plain visibility, readers that only want a grey shadow keep reading .r
float4 shadow_mask_pack(float3 visibility, float blocker_distance)
{
    visibility = saturate(visibility);
    return float4(dot(visibility, srgb_color_space_coefficient), blocker_distance, visibility.r, visibility.b);
}

float3 shadow_mask_unpack(float4 mask)
{
    float green = (mask.r - srgb_color_space_coefficient.r * mask.b - srgb_color_space_coefficient.b * mask.a) / srgb_color_space_coefficient.g;
    return saturate(float3(mask.b, green, mask.a));
}

/*------------------------------------------------------------------------------
    RESTIR GI DEMODULATION
------------------------------------------------------------------------------*/
// The composition buffer carries the sum of the separately denoised lobes.
float3 restir_gi_demodulator(float3 albedo)
{
    // Unified transport contains diffuse and glossy radiance. Each lobe is
    // demodulated separately at the NRD boundary, then recombined for display.
    return 1.0f;
}

/*------------------------------------------------------------------------------
    HASHES & NOISE
------------------------------------------------------------------------------*/
float noise_perlin(float x)
{
    float scale = 0.1f;
    return tex_perlin.SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), float2(x * scale, 0.5f), 0).r * 2.0f - 1.0f;
}

float noise_perlin(float2 x)
{
    float scale = 0.1f;
    return tex_perlin.SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), x * scale, 0).r * 2.0f - 1.0f;
}

// 128x128 tileable RG blue noise (two independent channels), animated temporally with
// low-discrepancy sequences (golden ratio for 1D, R2 for 2D) so the isotropic spatial
// blue-noise spectrum is preserved every frame and converges at O(1/N) under temporal filters
float2 noise_blue2(float2 screen_pos, bool temporal = true)
{
    uint2  coord = uint2(int2(floor(screen_pos)) & 127);
    float2 bn    = tex_blue_noise.Load(int3(coord, 0)).rg;
    if (temporal && is_taa_enabled())
    {
        float frame_id = float(buffer_frame.frame & 1023u);
        bn             = frac(bn + frame_id * float2(0.75487766625f, 0.56984029100f));
    }
    return bn;
}

float noise_blue(float2 screen_pos, bool temporal = true)
{
    uint2 coord = uint2(int2(floor(screen_pos)) & 127);
    float bn    = tex_blue_noise.Load(int3(coord, 0)).r;
    if (temporal && is_taa_enabled())
    {
        float frame_id = float(buffer_frame.frame & 1023u);
        bn             = frac(bn + frame_id * 0.61803398875f);
    }
    return bn;
}

// remaps perceptual roughness to a ggx alpha, matches D_GGX_Alpha in brdf.hlsl (call of duty
// wwii remap) so the reflection ray cone tracks the exact same specular lobe the surface shading
// uses, a plain roughness*roughness mapping is several times wider here and washes glossy
// reflections into a matte sheen
float ggx_alpha_from_roughness(float roughness)
{
    float gloss = 1.0f - roughness;
    return sqrt(2.0f / (1.0f + pow(2.0f, 18.0f * gloss)));
}

// ray traced reflections carry one lobe per pixel, over a dielectric the 4% coat outshines the base
// so the coat is traced, a metal's tinted base outshines the coat so the base is traced instead,
// returns how much of the traced lobe is the coat, trace, denoise and apply must agree
float get_rt_reflection_coat(float clearcoat, float metallic)
{
    return saturate(clearcoat) * (1.0f - smoothstep(0.4f, 0.6f, metallic));
}

/*------------------------------------------------------------------------------
    CAR PAINT FLAKES
------------------------------------------------------------------------------*/
// paint with flakes repurposes the g-buffer material blue channel (decal coverage elsewhere),
// 0 is the unresolved flake aggregate, 1 to 220 a flake id at one of four footprint levels,
// 224 to 255 a decal in 32 steps, a decal hides both the flakes and the coat under it
static const uint  paint_flake_levels        = 4;
static const uint  paint_flake_ids_per_level = 55;
static const uint  paint_flake_decal_base    = 224;
static const float paint_flake_platelet_alpha = 0.05f; // a single aluminium platelet is close to a mirror
static const float paint_flake_tilt          = 0.26f;  // rms slope of the platelet orientations, ~15 degrees
static const float paint_coat_ior            = 1.5f;

bool material_has_flakes(MaterialParameters mat)
{
    return mat.flake_strength > 0.0f;
}

// the visibility resolve bins opaque pixels by material, each bin runs a shader without the paths it can't take
// height parallax is skipped on terrain, so a terrain material with a height map still fits the terrain bin
uint material_resolve_bin(MaterialParameters mat)
{
    bool is_terrain = (mat.flags & VIS_MATERIAL_FLAG_TERRAIN) != 0u;
    bool has_height = (mat.flags & VIS_MATERIAL_FLAG_HEIGHT) != 0u;
    if ((mat.flags & VIS_MATERIAL_FULL_FLAGS) != 0u || material_has_flakes(mat))
    {
        return VIS_CATEGORY_OPAQUE;
    }

    if (is_terrain)
    {
        // Layerless terrain needs the ordinary texture fallback. Keep it out of the layered kernel.
        return mat.terrain_layer_count > 0u ? VIS_CATEGORY_OPAQUE_TERRAIN : VIS_CATEGORY_OPAQUE;
    }

    if (has_height || mat.terrain_coating > 0.0f)
    {
        return VIS_CATEGORY_OPAQUE;
    }

    return VIS_CATEGORY_OPAQUE_STANDARD;
}

float gbuffer_pack_paint(uint flake_code, float decal_coverage)
{
    uint code = decal_coverage > 0.0f ? paint_flake_decal_base + (uint)round(saturate(decal_coverage) * 31.0f) : flake_code;
    return (float)code / 255.0f;
}

bool is_cornea(float coat, float slope, float scattering)
{
    return coat >= 0.95f && slope <= 0.03f && scattering > 0.20f;
}

bool material_is_eye(MaterialParameters mat)
{
    return !mat.is_hair() && !mat.is_foliage() && is_cornea(mat.clearcoat, mat.clearcoat_roughness, mat.subsurface_scattering);
}

// These materials retain the authored microstructure when wet. Raster and
// secondary hits share the response, only primary hits resolve skin beads.
bool material_apply_moisture(MaterialParameters mat, float wet, inout float3 albedo, inout float roughness)
{
    if (mat.has_skin_layers())
    {
        albedo *= 1.0f - 0.07f * wet;
        roughness = lerp(roughness, max(0.40f, roughness), wet);
    }
    else if (mat.is_hair())
    {
        // Fewer internal bounces escape a wet bundle.
        albedo *= 1.0f - 0.32f * wet;
    }
    else if (mat.sheen > 0.15f && mat.clearcoat == 0.0f && mat.has_texture_normal() &&
             !mat.is_foliage() && !mat.has_subsurface_profile() && (mat.flags & (1u << 25)) == 0u)
    {
        // Absorption between yarns leaves the weave visible.
        albedo *= 1.0f - 0.14f * wet;
        roughness *= 1.0f - 0.09f * wet;
    }
    else
    {
        // The cornea and inner corner already have their own tear film.
        // Alpha-blended lashes and tear lines cannot support a sheet of water.
        bool tear_film = mat.has_subsurface_profile() && mat.clearcoat >= 0.8f && mat.clearcoat_roughness <= 0.06f;
        return tear_film || mat.alpha_blend > 0.0f;
    }
    return true;
}

float material_reflection_alpha(MaterialParameters mat, float roughness)
{
    // Match the longitudinal fiber width and the broad epidermal lobe.
    if (mat.is_hair())
        return max(0.105f, roughness * roughness);
    if (mat.has_skin_layers())
        return max(0.09f, roughness * roughness);
    return ggx_alpha_from_roughness(roughness);
}

float gbuffer_decal_coverage(float material_b, MaterialParameters mat)
{
    // This byte stores the fiber direction on both hair and irises.
    if (mat.is_hair() || material_is_eye(mat))
        return 0.0f;

    if (!material_has_flakes(mat))
        return material_b;

    uint code = (uint)round(material_b * 255.0f);
    return code >= paint_flake_decal_base ? (float)(code - paint_flake_decal_base) / 31.0f : 0.0f;
}

uint gbuffer_flake_code(float material_b, MaterialParameters mat)
{
    uint code = (uint)round(material_b * 255.0f);
    return (material_has_flakes(mat) && code < paint_flake_decal_base) ? code : 0u;
}

// the platelet population as one lobe, a footprint level k averages 4^k platelets, so the mean tilt
// shrinks by 2^k while the scatter it no longer carries widens the lobe, the aggregate (code 0) is
// the limit where the lobe holds the whole distribution around the coat normal
void paint_flake_lobe(uint code, float3 n, out float3 flake_normal, out float flake_alpha)
{
    float platelet2 = paint_flake_platelet_alpha * paint_flake_platelet_alpha;
    float tilt2     = paint_flake_tilt * paint_flake_tilt;
    if (code == 0u)
    {
        flake_normal = n;
        flake_alpha  = sqrt(platelet2 + tilt2);
        return;
    }

    uint  level       = min((code - 1u) / paint_flake_ids_per_level, paint_flake_levels - 1u);
    uint  id          = (code - 1u) % paint_flake_ids_per_level;
    float aggregation = exp2(-(float)level);
    flake_alpha       = sqrt(platelet2 + tilt2 * (1.0f - aggregation * aggregation));

    // r2 low discrepancy over the ids covers the orientations evenly, the radius is gaussian in slope space
    float2 xi    = frac(0.5f + (float)id * float2(0.7548776662f, 0.5698402910f));
    float  slope = paint_flake_tilt * aggregation * sqrt(-2.0f * log(1.0f - xi.x * 0.97f));
    float  s, c;
    sincos(xi.y * PI2, s, c);

    // duff et al. 2017 orthonormal basis
    float  sign_z = n.z >= 0.0f ? 1.0f : -1.0f;
    float  a      = -1.0f / (sign_z + n.z);
    float  d      = n.x * n.y * a;
    float3 t      = float3(1.0f + sign_z * n.x * n.x * a, sign_z * d, -sign_z * n.x);
    float3 b      = float3(d, sign_z + n.y * n.y * a, -n.y);
    flake_normal  = normalize(n + (t * c + b * s) * slope);
}

// pigment hue at full brightness, light reaching a platelet crosses the pigment twice so the hue
// is squared, the platelets nearest the coat keep a little of the bare aluminium
float3 paint_flake_color(float3 pigment)
{
    float peak = max(max(pigment.r, pigment.g), pigment.b);
    float3 hue = peak > 1e-4f ? pigment / peak : float3(1.0f, 1.0f, 1.0f);
    return lerp(hue * hue, float3(1.0f, 1.0f, 1.0f), 0.05f) * 0.9f;
}

/*------------------------------------------------------------------------------
    CAR PAINT IRIDESCENCE
------------------------------------------------------------------------------*/
// thin film interference, belcour and barla 2017 as in gltf KHR_materials_iridescence: the airy sum of
// the film's internal reflections, integrated against the cie matching functions in closed form (gaussian
// fits), the film is a titanium dioxide like layer so a dielectric base still shifts visibly
static const float paint_film_ior = 2.0f;

float3 thin_film_schlick(float3 f0, float cos_theta)
{
    float x  = 1.0f - saturate(cos_theta);
    float x2 = x * x;
    return f0 + (1.0f - f0) * (x2 * x2 * x);
}

float3 thin_film_sensitivity(float opd_nm, float3 shift)
{
    float  phase = PI2 * opd_nm * 1.0e-9f;
    float3 val   = float3(5.4856e-13f, 4.4201e-13f, 5.2481e-13f);
    float3 pos   = float3(1.6810e+06f, 1.7953e+06f, 2.2084e+06f);
    float3 var   = float3(4.3278e+09f, 9.3046e+09f, 6.6121e+09f);
    float3 xyz   = val * sqrt(PI2 * var) * cos(pos * phase + shift) * exp(-phase * phase * var);
    xyz.x       += 9.7470e-14f * sqrt(PI2 * 4.5282e+09f) * cos(2.2399e+06f * phase + shift.x) * exp(-4.5282e+09f * phase * phase);
    xyz         /= 1.0685e-7f;

    return float3(
        dot(float3( 3.2404542f, -1.5371385f, -0.4985314f), xyz),
        dot(float3(-0.9692660f,  1.8760108f,  0.0415560f), xyz),
        dot(float3( 0.0556434f, -0.2040259f,  1.0572252f), xyz)
    );
}

// reflectance of a film of thickness_nm over a base of reflectance base_f0, seen from a medium of outside_ior
float3 thin_film_reflectance(float outside_ior, float cos_theta1, float thickness_nm, float3 base_f0)
{
    // a vanishing film fades into the outside medium instead of popping
    float film_ior = lerp(outside_ior, paint_film_ior, smoothstep(0.0f, 30.0f, thickness_nm));

    float sin_theta2_sq = (outside_ior / film_ior) * (outside_ior / film_ior) * (1.0f - cos_theta1 * cos_theta1);
    float cos_theta2_sq = 1.0f - sin_theta2_sq;
    if (cos_theta2_sq <= 0.0f)
        return 1.0f;
    float cos_theta2 = sqrt(cos_theta2_sq);

    // outside to film
    float r0    = (film_ior - outside_ior) / (film_ior + outside_ior);
    float R12   = thin_film_schlick(r0 * r0, cos_theta1).x;
    float T121  = 1.0f - R12;
    float phi12 = film_ior < outside_ior ? PI : 0.0f;
    float phi21 = PI - phi12;

    // film to base
    float3 sqrt_f0  = sqrt(clamp(base_f0, 0.0f, 0.9999f));
    float3 base_ior = (1.0f + sqrt_f0) / (1.0f - sqrt_f0);
    float3 r1       = (base_ior - film_ior) / (base_ior + film_ior);
    float3 R23      = thin_film_schlick(r1 * r1, cos_theta2);
    float3 phi23    = float3(base_ior.x < film_ior ? PI : 0.0f, base_ior.y < film_ior ? PI : 0.0f, base_ior.z < film_ior ? PI : 0.0f);

    float  opd  = 2.0f * film_ior * thickness_nm * cos_theta2;
    float3 phi  = phi21 + phi23;
    float3 R123 = clamp(R12 * R23, 1e-5f, 0.9999f);
    float3 r123 = sqrt(R123);
    float3 Rs   = T121 * T121 * R23 / (1.0f - R123);

    float3 I  = R12 + Rs;
    float3 Cm = Rs - T121;
    [unroll]
    for (int m = 1; m <= 2; m++)
    {
        Cm *= r123;
        I  += Cm * 2.0f * thin_film_sensitivity((float)m * opd, (float)m * phi);
    }

    return max(I, 0.0f);
}

// the film sits under the clear coat, it shifts the base specular and the flake colour with the view
void paint_iridescence(float weight, float thickness_nm, float clearcoat, float n_dot_v, inout float3 F0, inout float3 flake_color)
{
    if (weight <= 0.0f)
        return;

    float outside_ior = lerp(1.0f, paint_coat_ior, saturate(clearcoat));
    [loop]
    for (uint base = 0; base < 2; ++base)
    {
        // the two colours trade places every turn and end up back where they started
        float3 filmed = lerp(F0, thin_film_reflectance(outside_ior, n_dot_v, thickness_nm, F0), weight);
        F0            = flake_color;
        flake_color   = filmed;
    }
}

// screen pixel of a packed checkerboard column, the pixel where (x ^ y ^ frame) is even, nrd's black cell
// nrd's frameIndex is the engine frame, so the cell alternates in step with its reconstruction
uint2 reflections_checkerboard_pixel(uint2 packed)
{
    return uint2(packed.x * 2u + ((packed.y + buffer_frame.frame) & 1u), packed.y);
}

// roughness of the traced lobe at a g-buffer pixel, a decal (material.b) strips the coat it covers
float get_rt_reflection_roughness(float2 uv, out float coat, out float alpha, out float metallic, out bool is_foliage)
{
    uint2  texel            = gbuffer_texel(uv);
    uint   material_packed  = tex_material[texel];
    float4 sample_material  = gbuffer_unpack_material(material_packed);
    uint   material_index   = gbuffer_unpack_material_index(tex_normal[texel], material_packed);
    MaterialParameters mat  = material_parameters[material_index];
    metallic                = sample_material.g;
    is_foliage              = (mat.flags & ((1u << 11) | (1u << 12) | (1u << 21))) != 0u;
    coat                    = get_rt_reflection_coat(mat.clearcoat * (1.0f - gbuffer_decal_coverage(sample_material.b, mat)), metallic);
    // Base roughness has an engine-specific remap. Clearcoat is already a GGX
    // slope width, so remapping it again turns a gloss finish into a mirror.
    float coat_alpha = clamp(mat.clearcoat_roughness, 0.001f, 1.0f);
    alpha = lerp(material_reflection_alpha(mat, sample_material.r), coat_alpha, coat);
    // the remap never reaches zero, and what is left still blurs a car mirror, an uncoated metal without
    // roughness is a perfect mirror and says so with an alpha of zero
    if (sample_material.r <= 0.0f && metallic > 0.9f && coat <= 0.0f)
        alpha = 0.0f;
    return lerp(sample_material.r, sqrt(coat_alpha), coat);
}

float get_rt_reflection_roughness(float2 uv, out float coat, out float alpha)
{
    float metallic;
    bool  is_foliage;
    return get_rt_reflection_roughness(uv, coat, alpha, metallic, is_foliage);
}

// a rough dielectric lobe returns a few percent of its surroundings spread over a wide cone, by day the sky ambient every
// surface receives buries that, so past the cut such a pixel fires no ray, skips the denoiser and takes the light from the
// radiance cache cell it stands in, the band below the cut still traces and fades from one to the other so no seam shows,
// by night that same lobe is the only light a dark surface gets from the lit things around it, the glow of a sign on
// asphalt, so the cut follows the sun and is gone once it sets, a metal is all reflection and keeps its ray at any
// roughness, so does anything seen through, returns how much of the reflection the cell provides, 1 is not traced,
// trace, shade, denoise and apply must agree
static const float rt_reflection_cut_start = 0.62f;
static const float rt_reflection_cut_band  = 0.16f;
float get_rt_reflection_cached(float2 uv)
{
#ifndef RAY_TRACING_ENABLED
    return 0.0f; // nothing fills the cache without rays, every lobe is answered on screen
#endif
    // the directional light colour is the sun as the atmosphere lets it through, black below the horizon
    LightParameters sun = light_parameters[0];
    float3 sun_color    = (sun.flags & 1u) != 0u ? sun.color.rgb : 0.0f;
    float daylight      = saturate(max(max(sun_color.r, sun_color.g), sun_color.b) * saturate(-sun.direction.y) * 4.0f);
    if (daylight <= 0.0f)
        return 0.0f;

    float coat;
    float metallic;
    bool  is_foliage;
    float alpha;
    float roughness = get_rt_reflection_roughness(uv, coat, alpha, metallic, is_foliage);
    if (tex_albedo.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).a < 1.0f)
        return 0.0f;

    // dry grass blades, flowers, and tree canopies are sub-pixel dielectric foliage whose wide specular lobe is
    // visually indistinguishable from the radiance cache while burning milliseconds of RT + NRD denoising
    if (is_foliage && roughness > 0.35f && metallic < 0.1f)
        return 1.0f;

    // at grazing angles schlick fresnel makes even rougher concrete/asphalt strongly and directionally reflective,
    // so only fade dielectrics to the omnidirectional cache when facing more toward the camera
    float n_dot_v    = saturate(dot(get_normal(uv), -get_view_direction(uv)));
    float facing     = smoothstep(0.15f, 0.55f, n_dot_v);
    float cut_start  = lerp(1.0f, rt_reflection_cut_start, daylight);
    float dielec_cut = smoothstep(cut_start, cut_start + rt_reflection_cut_band, roughness) * (1.0f - smoothstep(0.1f, 0.5f, metallic)) * facing;
    // very rough oxidized/matte metals (>0.65) also blend smoothly to the filtered radiance cache so wide-cone 0.5-spp rays do not boil
    float metal_cut  = smoothstep(0.65f, 0.85f, roughness) * smoothstep(0.1f, 0.5f, metallic);
    return saturate(dielec_cut + metal_cut);
}

// ggx visible normal distribution sampler, heitz 2018, ve is the view direction expressed in
// the local frame where z is the surface normal, returns a microfacet normal in that same frame,
// at alpha 0 it collapses to the surface normal so mirror surfaces stay perfectly sharp
float3 ggx_vndf_sample(float3 ve, float2 xi, float alpha)
{
    float a = max(alpha, 1e-3f);

    float3 vh = normalize(float3(a * ve.x, a * ve.y, ve.z));

    float  lensq = vh.x * vh.x + vh.y * vh.y;
    float3 t1    = (lensq > 0.0f) ? (float3(-vh.y, vh.x, 0.0f) * rsqrt(lensq)) : float3(1.0f, 0.0f, 0.0f);
    float3 t2    = cross(vh, t1);

    float r        = sqrt(xi.x);
    float phi      = 2.0f * PI * xi.y;
    float t1_coeff = r * cos(phi);
    float t2_coeff = r * sin(phi);
    float s        = 0.5f * (1.0f + vh.z);
    t2_coeff       = (1.0f - s) * sqrt(1.0f - t1_coeff * t1_coeff) + s * t2_coeff;

    float3 nh = t1_coeff * t1 + t2_coeff * t2 + sqrt(max(0.0f, 1.0f - t1_coeff * t1_coeff - t2_coeff * t2_coeff)) * vh;

    return normalize(float3(a * nh.x, a * nh.y, max(0.0f, nh.z)));
}

// karis 2014 analytic split sum environment brdf, avoids binding the brdf lut in ray passes
float2 ray_env_brdf(float roughness, float n_dot_v)
{
    const float4 c0 = float4(-1.0f, -0.0275f, -0.572f, 0.022f);
    const float4 c1 = float4(1.0f, 0.0425f, 1.04f, -0.04f);
    float4 r        = roughness * c0 + c1;
    float  a004     = min(r.x * r.x, exp2(-9.28f * n_dot_v)) * r.x + r.y;
    return float2(-1.04f, 1.04f) * a004 + r.zw;
}

/*------------------------------------------------------------------------------
    OCCLUSION/SHADOWING
------------------------------------------------------------------------------*/
// The Technical Art of Uncharted 4 - http://advances.realtimerendering.com/other/2016/naughty_dog/index.html
float microw_shadowing_nt(float n_dot_l, float ao)
{
    float aperture = 2.0f * ao * ao;
    return saturate(abs(n_dot_l) + aperture - 1.0f);
}

// chan 2018, material advances in call of duty wwii
// canonical paper form, the prior rsqrt(1 - visibility) aperture exploded for visibility close
// to one and the n_dot_l multiplication then crushed grazing angles to near zero with even a
// tiny amount of ssao occlusion, which is what made flat ground at sunset go almost black the
// moment gtao bent normals were enabled, the canonical form below stays at one for visibility
// equal to one, only bites near the terminator, and collapses to zero only when visibility and
// n_dot_l vanish together, matching the curves in the cod wwii slides
float microw_shadowing_cod(float n_dot_l, float visibility)
{
    float aperture    = 2.0f * visibility;
    float microShadow = saturate(n_dot_l + aperture - 1.0f);
    return microShadow * microShadow;
}

/*------------------------------------------------------------------------------
    MISC
------------------------------------------------------------------------------*/
bool is_valid_uv(float2 value) { return (value.x >= 0.0f && value.x <= 1.0f) && (value.y >= 0.0f && value.y <= 1.0f); }

float cascade_edge_fade(float2 ndc_xy)
{
    float2 a = abs(ndc_xy);
    float m = max(a.x, a.y);
    return 1.0f - smoothstep(0.82f, 0.98f, m);
}

float cascade_edge_fade(float3 ndc)
{
    float xy = cascade_edge_fade(ndc.xy);
    float z  = saturate(ndc.z * 20.0f) * saturate((1.0f - ndc.z) * 20.0f);
    return xy * z;
}

bool cascade_contains(float3 ndc)
{
    float2 a = abs(ndc.xy);
    return max(a.x, a.y) <= 1.0f && ndc.z >= 0.0f && ndc.z <= 1.0f;
}

float screen_fade(float2 uv)
{
    float2 fade = max(0.0f, 12.0f * abs(uv - 0.5f) - 5.0f);
    return saturate(1.0f - dot(fade, fade));
}

// find good arbitrary axis vectors to represent U and V axes of a plane, given just the normal. ported from UnMath.h
void find_best_axis_vectors(float3 In, out float3 Axis1, out float3 Axis2)
{
    const float3 N = abs(In);

    // find best basis vector
    if (N.z > N.x && N.z > N.y)
    {
        Axis1 = float3(1, 0, 0);
    }
    else
    {
        Axis1 = float3(0, 0, 1);
    }

    Axis1 = normalize(Axis1 - In * dot(Axis1, In));
    Axis2 = cross(Axis1, In);
}

static const float3 hemisphere_samples[64] =
{
    float3(0.04977, -0.04471, 0.04996),
    float3(0.01457, 0.01653, 0.00224),
    float3(-0.04065, -0.01937, 0.03193),
    float3(0.01378, -0.09158, 0.04092),
    float3(0.05599, 0.05979, 0.05766),
    float3(0.09227, 0.04428, 0.01545),
    float3(-0.00204, -0.0544, 0.06674),
    float3(-0.00033, -0.00019, 0.00037),
    float3(0.05004, -0.04665, 0.02538),
    float3(0.03813, 0.0314, 0.03287),
    float3(-0.03188, 0.02046, 0.02251),
    float3(0.0557, -0.03697, 0.05449),
    float3(0.05737, -0.02254, 0.07554),
    float3(-0.01609, -0.00377, 0.05547),
    float3(-0.02503, -0.02483, 0.02495),
    float3(-0.03369, 0.02139, 0.0254),
    float3(-0.01753, 0.01439, 0.00535),
    float3(0.07336, 0.11205, 0.01101),
    float3(-0.04406, -0.09028, 0.08368),
    float3(-0.08328, -0.00168, 0.08499),
    float3(-0.01041, -0.03287, 0.01927),
    float3(0.00321, -0.00488, 0.00416),
    float3(-0.00738, -0.06583, 0.0674),
    float3(0.09414, -0.008, 0.14335),
    float3(0.07683, 0.12697, 0.107),
    float3(0.00039, 0.00045, 0.0003),
    float3(-0.10479, 0.06544, 0.10174),
    float3(-0.00445, -0.11964, 0.1619),
    float3(-0.07455, 0.03445, 0.22414),
    float3(-0.00276, 0.00308, 0.00292),
    float3(-0.10851, 0.14234, 0.16644),
    float3(0.04688, 0.10364, 0.05958),
    float3(0.13457, -0.02251, 0.13051),
    float3(-0.16449, -0.15564, 0.12454),
    float3(-0.18767, -0.20883, 0.05777),
    float3(-0.04372, 0.08693, 0.0748),
    float3(-0.00256, -0.002, 0.00407),
    float3(-0.0967, -0.18226, 0.29949),
    float3(-0.22577, 0.31606, 0.08916),
    float3(-0.02751, 0.28719, 0.31718),
    float3(0.20722, -0.27084, 0.11013),
    float3(0.0549, 0.10434, 0.32311),
    float3(-0.13086, 0.11929, 0.28022),
    float3(0.15404, -0.06537, 0.22984),
    float3(0.05294, -0.22787, 0.14848),
    float3(-0.18731, -0.04022, 0.01593),
    float3(0.14184, 0.04716, 0.13485),
    float3(-0.04427, 0.05562, 0.05586),
    float3(-0.02358, -0.08097, 0.21913),
    float3(-0.14215, 0.19807, 0.00519),
    float3(0.15865, 0.23046, 0.04372),
    float3(0.03004, 0.38183, 0.16383),
    float3(0.08301, -0.30966, 0.06741),
    float3(0.22695, -0.23535, 0.19367),
    float3(0.38129, 0.33204, 0.52949),
    float3(-0.55627, 0.29472, 0.3011),
    float3(0.42449, 0.00565, 0.11758),
    float3(0.3665, 0.00359, 0.0857),
    float3(0.32902, 0.0309, 0.1785),
    float3(-0.08294, 0.51285, 0.05656),
    float3(0.86736, -0.00273, 0.10014),
    float3(0.45574, -0.77201, 0.00384),
    float3(0.41729, -0.15485, 0.46251),
    float3(-0.44272, -0.67928, 0.1865)
};

float get_alpha_threshold(float3 position_world, float cutoff)
{
    static const float ALPHA_MAX_DISTANCE      = 4000.0f;
    static const float ALPHA_MAX_DISTANCE_SQ = ALPHA_MAX_DISTANCE * ALPHA_MAX_DISTANCE;

    // beyond max distance, no alpha testing (threshold = 0)
    float3 offset           = position_world - get_camera_position();
    float pixel_distance_sq = dot(offset, offset);
    float distance_factor   = step(ALPHA_MAX_DISTANCE_SQ, pixel_distance_sq);
    
    return saturate(lerp(cutoff, 0.0f, distance_factor));
}

float get_alpha_threshold(float3 position_world)
{
    return get_alpha_threshold(position_world, 0.6f);
}

// stochastic alpha-to-coverage for hair, eyebrows, eyelashes and beard strands:
// solid strand cores (>= 0.72) stay 100% opaque every frame (no patchy holes), while fine tips feather smoothly
float get_hair_alpha_threshold(float2 screen_pos, float cutoff, bool temporal)
{
    float dither = noise_blue(screen_pos, temporal);
    float lo     = max(cutoff * 0.20f, 0.018f);
    return lerp(lo, 0.72f, dither);
}

#include "common_structs.hlsl"

matrix light_get_transform(Light light, uint array_index)
{
    return light_parameters[light.index].transform[array_index];
}

float2 light_get_atlas_scale(Light light, uint array_index)
{
    return light_parameters[light.index].atlas_scales[array_index];
}

float2 light_get_atlas_texel_size(Light light, uint array_index)
{
    return light_parameters[light.index].atlas_texel_sizes[array_index];
}

uint light_get_screen_space_shadow_slice(Light light)
{
    return light_parameters[light.index].screen_space_shadow_slice_index;
}

float2 light_shadow_atlas_uv(Light light, float3 uv)
{
    uint slice    = (uint)uv.z;
    float2 offset = light_parameters[light.index].atlas_offsets[slice];
    float2 scale  = light_get_atlas_scale(light, slice);
    return clamp(offset + uv.xy * scale, offset, offset + scale);
}

float light_compare_depth(Light light, float3 uv, float compare)
{
    return tex2.SampleCmpLevelZero(samplers_comparison[sampler_compare_depth], light_shadow_atlas_uv(light, uv), compare).r;
}

float light_sample_depth(Light light, float3 uv)
{
    float2 atlas_uv = light_shadow_atlas_uv(light, uv);
#if defined(API_WEBGPU)
    // webgpu can't filter depth textures
    return tex2.SampleLevel(
        samplers[sampler_point_clamp_border],
        atlas_uv,
        0
    ).r;
#else
    return tex2.SampleLevel(
        samplers[sampler_bilinear_clamp_border],
        atlas_uv,
        0
    ).r;
#endif
}

#endif // SPARTAN_COMMON
