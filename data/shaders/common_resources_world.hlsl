/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_RESOURCES_WORLD
#define SPARTAN_COMMON_RESOURCES_WORLD

#include "shared_buffers.h"

// noise
Texture2D tex_perlin     : register(t14);
Texture2D tex_blue_noise : register(t19);

// terrain heightfield analysis, baked once per terrain generate, sampled in normalized terrain xz
// map a: r = curvature (0.5 is flat), g = flow accumulation, b = sky occlusion, a = sediment deposition
// map b: r = wear (bedrock exposure), g = insolation, b = river sediment, a = talus (scree)
// space 0, next to perlin, bindless arrays live in other spaces so these registers are free here
Texture2D<float4> tex_terrain_map_a : register(t15);
Texture2D<float4> tex_terrain_map_b : register(t16);
Texture2D<float>  tex_terrain_height : register(t17);
// detail pages, the coarse cells a pad or road reshapes, see sample_terrain_detail
// table: one texel per chunk of 8x8 coarse cells, 0 = no pages, otherwise the atlas block index + 1
// atlas: one block of (8 * (n + 1))^2 terrain space heights per chunk, a cell without a page holds -FLT_MAX
Texture2D<float>  tex_terrain_detail_table : register(t41);
Texture2D<float>  tex_terrain_detail_atlas : register(t42);
// biome prop mask, rgb = grass, tree and rock suitability, a = dominant surface layer index
// the terrain reads it to carry the grass carpet past the last blade ring
Texture2D<float4> tex_terrain_prop_mask : register(t21);

// Four 16-byte textures per ReSTIR reservoir; primary history is stored separately.
Texture2D<float4> tex_reservoir_prev0 : register(t22);
Texture2D<float4> tex_reservoir_prev1 : register(t23);
Texture2D<float4> tex_reservoir_prev2 : register(t24);
Texture2D<float4> tex_reservoir_prev3 : register(t25);

// fft ocean displacement history
Texture2DArray<float4> tex_ocean_displacement_previous : register(t27);

// previous exposure during lighting, current exposure after metering for bloom/output
Texture2D<float> tex_effective_exposure : register(t28);

// wind field, baked once per frame, sampled by all wind-driven geometry
// rg = flow vector (signed, [-1,1]), b = gust pressure (0..1), a = micro turbulence (0..1)
Texture2D<float4> tex_wind_field : register(t29);

// vegetation interaction field and its previous frame, rg = deflection (world xz, metres), ba = its velocity
Texture2D<float4> tex_vegetation_interaction          : register(t79);
Texture2D<float4> tex_vegetation_interaction_previous : register(t83);

// tire ruts, signed metres of ground offset, toroidal so it is sampled with wrap, see terrain_deformation_offset
Texture2D<float> tex_terrain_deformation : register(t84);

// fft ocean cascades, one array slice per cascade
// displacement.xyz = world-space offset, normal.xy = surface slope, normal.z = foam, normal.w = mean squared wave height
Texture2DArray<float4> tex_ocean_displacement : register(t30);
Texture2DArray<float4> tex_ocean_normal       : register(t31);

// shoreline field for the breaking surf, r = signed distance to the coast (m, positive offshore), gb = shoreward direction, a = beach slope
Texture2D<float4> tex_ocean_shore : register(t78);

// interactive ocean wake and its previous frame, r = metres above the fft surface, g = surface foam, b = subsurface bubbles, a = turbulence, toroidal so it is sampled with wrap, see sample_ocean_wake
Texture2D<float4> tex_ocean_wake          : register(t73);
Texture2D<float4> tex_ocean_wake_previous : register(t74);
Texture2D<float4> tex_pool_wake           : register(t47); // slope xz, curvature, foam

// Unified air/water transport, shared by scene composition and transparency.
Texture3D<float4> tex_fog_extinction    : register(t35); // r = air extinction, g = water fraction of the cell
Texture3D<float4> tex_fog_scattering    : register(t36);
Texture3D<float4> tex_fog_transmittance : register(t37);
Texture3D<float4> tex_fog_water_source  : register(t38);
Texture3D<float4> tex_fog_air_source    : register(t39);
Texture3D<float>  tex_fog_sky_visibility : register(t40); // coarse grid, r = sky visibility
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fog_water_source_uav : register(u27);
[[vk::image_format("unknown")]] RWTexture3D<float> tex_fog_sky_visibility_uav : register(u64);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fog_scattering_uav : register(u28);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fog_extinction_uav    : register(u62);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fog_transmittance_uav : register(u63);

// nrd sigma local lights, one array slice per light, r = visibility
Texture2DArray<float4> tex_rt_shadows_local : register(t32);
[[vk::image_format("unknown")]] RWTexture2DArray<float4> tex_uav_rt_shadows_local : register(u26);

// radiance_cache is a spatial hash grid, see common_radiance_cache.hlsl
// capacity * stride has to fit the buffer renderer_resources.cpp creates, 2^19 * 6 uints (~12 mb)
RWStructuredBuffer<uint> radiance_cache : register(u70);

StructuredBuffer<DecalParameters> decals : register(t66);

// chassis planes that press the grass down, see grass_body.hlsl
// Float4 elements keep the SRV stride within both APIs' structured-buffer limits.
StructuredBuffer<float4> grass_bodies : register(t61);

// rain, a height grid of the topmost static surface around the camera, see common_rain.hlsl
StructuredBuffer<float> rain_occlusion : register(t68);

// the occupied car's water, produced by car_rain.hlsl
struct CarRainDrop
{
    float2 uv;     // atlas texel coordinates of the centre
    float  radius; // metres, 0 for a free slot
    float  seed;
    float3 lean;   // car local, the force along the paint over the pinning force
    float  speed;  // m/s
};
StructuredBuffer<CarRainDrop> car_rain_drops : register(t69);
Texture2D<float> tex_car_rain_surface        : register(t70);
Texture2D<float2> tex_car_rain_micro         : register(t71);
Texture2D<uint> tex_car_rain_ids             : register(t72);

// dirt on the car, see common_car_dirt.hlsl
StructuredBuffer<float4> car_dirt_entries      : register(t80);
Texture2D<uint> tex_car_dirt_color             : register(t90); // rgb sqrt encoded albedo and coverage, 8 bits each
Texture2D<uint> tex_car_dirt_state             : register(t91); // drying deadline:24 | material:2 | coarseness:6
Texture2D<uint> tex_car_dirt_wear              : register(t93); // paint cut depth | groove direction << 8 | strands << 16 | rust << 24
Texture2DArray<float4> tex_car_dirt_albedo     : register(t94); // sRGB pigment, AO
Texture2DArray<float4> tex_car_dirt_detail     : register(t95); // normal XY, roughness, height

// ies profiles, square candela / peak tiles stacked vertically, see ies_profile.h
Texture2D<float> tex_ies : register(t77);

// geometry info buffer for ray tracing (per-blas-instance offsets)
StructuredBuffer<GeometryInfo> geometry_infos : register(t20);

// restir reservoir uav bindings
RWTexture2D<float4> tex_reservoir0 : register(u21);
RWTexture2D<float4> tex_reservoir1 : register(u22);
RWTexture2D<float4> tex_reservoir2 : register(u23);
RWTexture2D<float4> tex_reservoir3 : register(u24);

#endif
