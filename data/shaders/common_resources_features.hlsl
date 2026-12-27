/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_RESOURCES_FEATURES
#define SPARTAN_COMMON_RESOURCES_FEATURES

#include "shared_buffers.h"

// resources that belong to a single feature, no shader declares its own
// features never run in the same shader, so they reuse each other's registers, and vulkan keeps the bindings a shader
// doesn't use, so a feature only gets its block by defining RESOURCES_* before its first include

// photo mode, bodies of four rows each, then the body slot of every motion id, four to a row, see Renderer::UpdatePhotoMotion
#if defined(RESOURCES_PHOTO_MOTION)
RWStructuredBuffer<uint4> photo_motion : register(u57);
#endif

//= VEGETATION =========================================================================================================

#if defined(RESOURCES_VEGETATION_INTERACTION)
struct VegetationInteractor
{
    float4 center_radius; // xyz = centre, w = rounding radius
    float4 right;         // xyz = horizontal unit axis, w = half extent
    float4 forward;       // xyz = horizontal unit axis, w = half extent
    float4 velocity;      // xyz = world velocity
};
RWStructuredBuffer<VegetationInteractor> vegetation_interactors : register(u57);
#endif

#if defined(RESOURCES_GRASS_INTERACTION)
struct GrassWheelContact
{
    float4 start_width;        // xyz = previous contact (or foot position), w = half width
    float4 end_length;         // xyz = current contact, w = longitudinal influence radius
    float4 direction_pressure; // xy = world xz bend direction, z = normalized load, w = foot side (+1 right, -1 left, 0 = tire)
    float4 normal;             // xyz = ground normal, w = foot push (0 walk, 1 run)
};
RWStructuredBuffer<GrassWheelContact> grass_wheel_contacts : register(u61);
#endif

#if defined(RESOURCES_GRASS_PLACEMENT)
// Per-slot: solid detail flag, sink per unit scale, habitat and sea level.
// The vehicle entry and the per-ring dispatch windows follow the slots.
StructuredBuffer<float4> grass_lod_parameters : register(t62);
// Exact projected road triangles, indexed by a world-space grid. The coarse
// biome mask stays intact outside roads, even when a road is narrower than one texel.
StructuredBuffer<uint2> terrain_road_exclusions : register(t63);
#endif

#if defined(RESOURCES_GRASS_MESH)
// Each density ring stores the selected geometry page and its vertex and index range.
StructuredBuffer<uint4> grass_mesh_geometry : register(t64);
// grass_mesh_args:    per section, the mesh draw's group counts and, in w, the blades it builds
// grass_prepare_args: per section, the blade state dispatch, one thread per blade and frame, and in w where its blades start in grass_blade_state
// grass_blade_state:  two uint4s per blade and frame for its bend, root pressure and interaction
#if defined(SP_SHADER_STAGE_COMPUTE)
RWStructuredBuffer<uint4> grass_mesh_args    : register(u58);
RWStructuredBuffer<uint4> grass_prepare_args : register(u16);
RWStructuredBuffer<uint4> grass_blade_state  : register(u15);
#else
StructuredBuffer<uint4> grass_mesh_args      : register(t67);
StructuredBuffer<uint4> grass_prepare_args   : register(t55);
StructuredBuffer<uint4> grass_blade_state    : register(t18);
#endif
#endif

//= CULLING AND VISIBILITY =============================================================================================

#if defined(RESOURCES_INSTANCE_CULL)
// one bit per task lane, the early cull writes whether it drew the instance and the late cull reads it back
// a stored bit, not a replayed test, because the early cull rewrites the lod bounds the test would read
RWStructuredBuffer<uint> instance_visibility : register(u89);
// direct phase-a impostor survivors bypass phase-b meshlet expansion and batch 16 quads per mesh shader group
RWStructuredBuffer<SurvivingInstance> impostor_instances : register(u95);
#elif defined(RESOURCES_IMPOSTOR_MESH) || defined(VISIBILITY_RESOLVE)
StructuredBuffer<SurvivingInstance> impostor_instances : register(t98);
#endif

#if defined(RESOURCES_WATER_VISIBILITY)
RWStructuredBuffer<uint> water_visibility         : register(u89);
StructuredBuffer<float4> water_visibility_boxes   : register(t99);
#endif

#if defined(RESOURCES_TESSELLATED_CULL)
StructuredBuffer<TessellatedDraw>    tessellated_draws : register(t80);
RWStructuredBuffer<IndirectDrawArgs> tessellated_args  : register(u82);
#endif

// the visible list is written by shadow_cull.hlsl, firstInstance of every indirect draw in depth_light.hlsl points at its range
#if defined(RESOURCES_SHADOW_CULL)
StructuredBuffer<ShadowCaster>       shadow_casters : register(t80);
StructuredBuffer<uint2>              shadow_tasks   : register(t81); // caster index, first instance
StructuredBuffer<uint4>              shadow_slices  : register(t82); // light index, array index, is directional, unused
RWStructuredBuffer<uint>             shadow_counts  : register(u83);
RWStructuredBuffer<IndirectDrawArgs> shadow_args    : register(u84);
RWStructuredBuffer<uint2>            shadow_visible : register(u85); // draw data index, global instance
#elif defined(SHADOW_GPU_DRIVEN)
StructuredBuffer<uint2>              shadow_visible : register(t85);
#endif

// visibility buffer, the classify pass lists the tiles of each category and the resolve passes shade them into the g-buffer
#if defined(RESOURCES_VISIBILITY_CLASSIFY) || defined(VISIBILITY_RESOLVE)
[[vk::image_format("unknown")]] RWTexture2D<float4> rw_gbuffer_albedo   : register(u80);
[[vk::image_format("rg32ui")]]  RWTexture2D<uint2>  rw_gbuffer_normal   : register(u81);
[[vk::image_format("r32ui")]]   RWTexture2D<uint>   rw_gbuffer_material : register(u82);
[[vk::image_format("unknown")]] RWTexture2D<float4> rw_gbuffer_velocity : register(u83);
[[vk::image_format("unknown")]] RWTexture2D<float4> rw_gbuffer_emissive : register(u84);
#endif
#if defined(RESOURCES_VISIBILITY_CLASSIFY)
[[vk::image_format("r32ui")]] RWTexture2D<uint> rw_visibility        : register(u85);
RWStructuredBuffer<IndirectDispatchArgs>        visibility_tile_args : register(u86);
RWStructuredBuffer<uint>                        visibility_tiles     : register(u87);
#elif defined(VISIBILITY_RESOLVE)
StructuredBuffer<uint> visibility_tiles : register(t96);
Texture2D<uint>        tex_visibility   : register(t97);
#endif

//= LIGHTING ===========================================================================================================

// screen tiles split by the lights and materials they need, written by the classify permutation of light.hlsl
#if defined(RESOURCES_LIGHT_TILES)
#if defined(LIGHT_CLASSIFY)
RWStructuredBuffer<IndirectDispatchArgs> light_tile_args : register(u86);
RWStructuredBuffer<uint>                 light_tiles     : register(u87);
#else
StructuredBuffer<uint>                   light_tiles     : register(t96);
#endif
#endif

// the lantern of every street lamp in the world
#if defined(RESOURCES_DISTANT_LAMPS)
StructuredBuffer<float4> distant_lamps : register(t96);
#endif

// the traffic that has its lights on, Renderer::DistantCar
#if defined(RESOURCES_DISTANT_CARS)
struct DistantCar
{
    float3 position; // between its lamps
    float strength;
    float3 forward;
    float look; // a random number that picks its colours, plus one while it brakes
};
StructuredBuffer<DistantCar> distant_cars : register(t96);
#endif

// sky irradiance, both passes read the same texture
#if defined(RESOURCES_TRANSPARENT)
Texture2D tex_transparent_sky_sh : register(t87);
#endif
#if defined(RESOURCES_REFLECTIONS_APPLY)
Texture2D tex_water_sky_sh : register(t87);
Texture2D tex_rt_gi        : register(t89);
#endif

// A static set of alpha-tested shadow casters outside the moving, detailed scene.
#if defined(RT_DISTANT_SHADOWS)
RaytracingAccelerationStructure distant_shadow_tlas     : register(t26);
StructuredBuffer<GeometryInfo>  distant_shadow_geometry : register(t96);
#endif

#if defined(RESOURCES_RT_GI)
// 32 bytes (8 uints/floats), matches EnsureBufferCapacity stride in renderer_resources.cpp
struct RtGiProbe
{
    float3 position;
    float  depth;
    float3 normal;
    uint   screen_packed; // low 16 bits = pixel x, high 16 bits = pixel y, rt_gi_probe_invalid if empty
};
RWStructuredBuffer<RtGiProbe> rt_gi_probes        : register(u71);
RWStructuredBuffer<uint>      rt_gi_adaptive_grid : register(u72);
RWStructuredBuffer<RtGiProbe> rt_gi_probes_prev   : register(u73);
#endif

#if defined(RESOURCES_SPLIT_RC)
struct Receiver
{
    float3 position;
    uint normal;
};

struct SavedHit
{
    uint instance;
    uint primitive;
    float2 bary;
    uint vertex_offset;
    uint index_offset;
    uint material;
    uint back_face;
};

// The RHI looks up structured buffers by slot. Keep these clear of the
// decals, rain and dirt SRVs used when evaluating ray hits.
RWStructuredBuffer<uint>     rc_keys      : register(u96);
RWStructuredBuffer<uint>     rc_indices   : register(u67);
RWStructuredBuffer<uint>     rc_probes    : register(u97);
RWStructuredBuffer<uint>     rc_life      : register(u98);
RWStructuredBuffer<uint>     rc_free_list : register(u71);
RWStructuredBuffer<uint>     rc_rays      : register(u72);
RWStructuredBuffer<uint>     rc_totals    : register(u73);
#if defined(RC_TRACE) || defined(RC_TRACE_SECONDARY)
RWStructuredBuffer<uint4>    rc_fluence   : register(u74);
RWStructuredBuffer<uint>     rc_counts    : register(u75);
#else
RWStructuredBuffer<float4>   rc_fluence   : register(u74);
RWStructuredBuffer<float>    rc_counts    : register(u75);
#endif
RWStructuredBuffer<float>    rc_quality   : register(u76);
RWStructuredBuffer<uint>     rc_votes     : register(u77);
RWStructuredBuffer<uint2>    rc_merged    : register(u78);
RWStructuredBuffer<Receiver> rc_receivers : register(u79);
RWStructuredBuffer<float>    rc_depths    : register(u99);
RWStructuredBuffer<SavedHit> rc_hits      : register(u81);
RWStructuredBuffer<uint>     rc_edges     : register(u85);
RWStructuredBuffer<uint2>    rc_grid      : register(u86);
RWStructuredBuffer<uint>     rc_args      : register(u87);
#endif

//= RESTIR AND PATH TRACING ============================================================================================

#if defined(RESOURCES_RESTIR)
struct RestirLightTileEntry
{
    // Exactly one light kind per entry. x valid: analytic; z valid: emissive;
    // both invalid: environment. y stores the full discrete selection PMF.
    uint4 lights;
    uint analytic_position;
    float3 environment_direction;
    float environment_pdf;
};
[[vk::image_format("unknown")]] RWTexture2D<float4> restir_specular_output : register(u68);
RWStructuredBuffer<RestirLightTileEntry>            restir_light_tiles     : register(u69);
// Cells: (mass, inclusive row CDF). Tail: (row mass, inclusive marginal CDF).
RWStructuredBuffer<float2>                          restir_environment_cdf : register(u75);
#endif

#if defined(RESOURCES_RESTIR_PRIMARY)
[[vk::image_format("rgba32f")]] RWTexture2D<float4> restir_primary_hit_output     : register(u71);
[[vk::image_format("rgba32f")]] RWTexture2D<float4> restir_primary_surface_output : register(u72);
#endif

#if defined(RESOURCES_RESTIR_TEMPORAL)
Texture2D<float4> restir_primary_hit_previous     : register(t94);
Texture2D<float4> restir_primary_surface_previous : register(t95);
// current tlas slot of every instance the history was written against, see UpdateAccelerationStructures
StructuredBuffer<uint> restir_instance_remap : register(t96);
// current emissive pool index of every pool triangle the history was written against, see BuildEmissiveTriangleNeePool
StructuredBuffer<uint> restir_pool_remap : register(t97);
#endif

#if defined(RESOURCES_RESTIR_NRD_PACK)
[[vk::image_format("unknown")]] RWTexture2D<float4> restir_specular_input : register(u68);
#endif

#if defined(RESOURCES_PATH_TRACING)
// This pass always binds an RGBA32F history, including for typed UAV loads.
[[vk::image_format("rgba32f")]] RWTexture2D<float4> pt_history          : register(u0);
#if defined(PATH_TRACING_GUIDES)
[[vk::image_format("rgba32f")]] RWTexture2D<float4> pt_diffuse_history  : register(u68);
[[vk::image_format("rgba32f")]] RWTexture2D<float4> pt_specular_history : register(u71);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> pt_diffuse_factor   : register(u72);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> pt_specular_factor  : register(u73);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> pt_emission_history : register(u74);
#endif
#endif

#if defined(RESOURCES_PATH_TRACING_RESOLVE)
Texture2D<float4> pt_emission_srv : register(t76);
#endif

//= PARTICLES ==========================================================================================================

#if defined(RESOURCES_PARTICLE_FLUID)
Texture3D<float4> tex_fluid_velocity : register(t51); // xyz = metres per second, w = one inside a solid
Texture3D<float4> tex_fluid_scalar   : register(t52); // r = total density, g = heat, b = density weighted age, a = density still on a tread
Texture3D<float4> tex_fluid_color    : register(t55); // rgb = smoke and dust albedo, a = occupied
// Rigid bodies are also rain occluders while the air grid is idle.
#if defined(SIMULATE) || defined(FLUID_ADVECT) || defined(VOLUME_COMPOSITE)
RWStructuredBuffer<ParticleFluidRecord> particle_fluid_scene : register(u81);
#endif
#endif

#if defined(RESOURCES_PARTICLE_FLUID_SOLVER)
Texture3D<float4> tex_fluid_aux      : register(t53); // vorticity kernels: xyz = curl, w = its length, pressure kernels: r = divergence, g = wall mask
Texture3D<float>  tex_fluid_pressure : register(t54);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fluid_velocity_uav : register(u77);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fluid_scalar_uav   : register(u78);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fluid_aux_uav      : register(u79);
[[vk::image_format("unknown")]] RWTexture3D<float>  tex_fluid_pressure_uav : register(u80);
[[vk::image_format("unknown")]] RWTexture3D<float4> tex_fluid_color_uav    : register(u82);
#endif

#if defined(RESOURCES_PARTICLE_VOLUME)
Texture3D<float>  tex_volume_age   : register(t56);
Texture3D<float4> tex_volume_noise : register(t86); // tiled Perlin-Worley field shared with clouds
[[vk::image_format("unknown")]] RWTexture3D<float> tex_volume_age_uav : register(u83);
#endif

//= WATER AND DIRT ON THE CAR AND THE LENS =============================================================================

#if defined(RESOURCES_LENS_DROPS)
RWStructuredBuffer<LensDrop> lens_drops : register(u93);
RWStructuredBuffer<uint>     lens_state : register(u94);
#endif

#if defined(RESOURCES_CAR_RAIN)
// Rain and wheel impacts share a single free list. Allocation and release
// are separated by dispatch boundaries so an incoming splash never reuses
// a particle whose sediment or spatial links are still being read.
struct RainParticle
{
    float3 position;
    float mass;
    float3 velocity;
    float seed;
    float steer;
    float course;
    float remaining;
    uint face;
    float3 lean;
    float radius;
};

struct RainLoad
{
    float3 color;
    float mass;
    float coarse;
};

// four words rather than a uint4, wgsl has no atomics on the component of a vector
struct RainLink
{
    uint x;
    uint y;
    uint z;
    uint w;
};

// The outermost layer of each projection is baked once when a body is installed.
// Entries pack height, signed normal, map ownership, shelter and convexity.
StructuredBuffer<uint2> rain_geometry : register(t75);
StructuredBuffer<uint>  rain_paint    : register(t76);
[[vk::image_format("r32ui")]] RWTexture2D<uint>   tex_car_dirt_color_uav : register(u90);
[[vk::image_format("r32ui")]] RWTexture2D<uint>   tex_car_dirt_state_uav : register(u91);
[[vk::image_format("r32ui")]] RWTexture2D<uint>   tex_car_dirt_wear_uav  : register(u92);
#if defined(API_WEBGPU)
[[vk::image_format("rgba32f")]] RWTexture2D<float2> tex_car_rain_micro_uav : register(u73); // webgpu can not read and write rg32f in place
#else
[[vk::image_format("rg32f")]] RWTexture2D<float2> tex_car_rain_micro_uav : register(u73);
#endif
[[vk::image_format("r32ui")]] RWTexture2D<uint>   tex_car_rain_ids_uav   : register(u74);
RWStructuredBuffer<RainParticle> rain_particles : register(u77);
RWStructuredBuffer<uint>         rain_pool      : register(u78);
RWStructuredBuffer<RainLoad>     rain_loads     : register(u80);
RWStructuredBuffer<uint>         rain_film      : register(u82); // Linear scratch permits atomic accumulation on backends without texture atomics.
RWStructuredBuffer<CarRainDrop>  rain_draw      : register(u76); // read back as car_rain_drops
RWStructuredBuffer<RainLink>     rain_links     : register(u79);

#if defined(CAR_DEPOSIT)
// One group per vehicle-local command. See SurfaceDirtCommand in surface_water.h.
struct DirtCommand
{
    float4 position;
    float4 normal;
    float4 velocity;
    float4 color;
};
StructuredBuffer<DirtCommand> car_dirt_commands : register(t92);
#endif
#endif

#endif
