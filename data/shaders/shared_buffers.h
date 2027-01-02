/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_SHARED_BUFFERS
#define SPARTAN_SHARED_BUFFERS

// sigma local lights, 1 jittered ray each, bits 8-10 of light flags store slot+1
#define nrd_local_shadow_max 4

// reblur diffuse hit distance normalization for restir gi, norm = saturate(hit_dist / f) with
// f = (a + viewZ * b) * lerp(c, 1, smc), the gi lobe is packed at roughness 1 so smc is 1 and c
// drops out, a and b therefore set the distance at which the normalized hit distance saturates
// these must match nrd::ReblurHitDistanceParameters on the cpu side or reblur sizes its kernels
// against a different curve than the one the pack shader encoded
#define restir_hit_distance_a 32.0f
#define restir_hit_distance_b 0.5f
#define restir_hit_distance_c 20.0f

// shared type abstraction - resolves to native types on each side
#ifdef __cplusplus
    #include <bit>

    #define SHARED_FLOAT    float
#if defined(API_GRAPHICS_WEBGPU)
    // wgsl can't express hlsl's packed buffer layouts, so webgpu shaders use std140/std430 and vectors align naturally here too
    #define SHARED_FLOAT2   alignas(8) spartan::math::Vector2
    #define SHARED_FLOAT3   alignas(16) spartan::math::Vector3
    #define SHARED_FLOAT4   alignas(16) spartan::math::Vector4
    #define SHARED_COLOR    alignas(16) spartan::Color
    #define SHARED_MATRIX   alignas(16) spartan::math::Matrix
#else
    #define SHARED_FLOAT2   spartan::math::Vector2
    #define SHARED_FLOAT3   spartan::math::Vector3
    #define SHARED_FLOAT4   spartan::math::Vector4
    #define SHARED_COLOR    spartan::Color
    #define SHARED_MATRIX   spartan::math::Matrix
#endif
    #define SHARED_UINT     uint32_t
    #define SHARED_INT      int32_t
    #define SHARED_DOUBLE   double
    #define SHARED_BOOL     bool
    #define SHARED_DEFAULT(x) = x
#else
    #define SHARED_FLOAT    float
    #define SHARED_FLOAT2   float2
    #define SHARED_FLOAT3   float3
    #define SHARED_FLOAT4   float4
    #define SHARED_COLOR    float4
    #define SHARED_MATRIX   matrix
    #define SHARED_UINT     uint
    #define SHARED_INT      int
    #define SHARED_DOUBLE   double
    #define SHARED_BOOL     bool
    #define SHARED_DEFAULT(x)
#endif

// constant buffer - updates once per frame
// rain occlusion grid cells per side, the cpu fills it with downward physics rays around the camera
#define RAIN_OCCLUSION_RESOLUTION 128
// drops on the camera lens (car_lens.h, lens_drops.hlsl), simulated on the gpu
// lens_drops holds two halves, the live drops the frame shows and the work half a step writes into
// lens_state holds the counters, the merge grid's list heads, the list links, the merge targets and the lights
#define LENS_DROPS_MAX          2048
#define LENS_GRID_WIDTH         48   // cells of 0.1 lens units over x -2.4 to 2.4
#define LENS_GRID_HEIGHT        24   // and y -1.2 to 1.2
#define LENS_GRID_CELL          0.1f
#define LENS_DOME_RADIUS        0.04f // metres, the front element bulges out as a dome of this radius, the drops ride on it and it turns from the camera towards the frame's edges
#define LENS_LIGHTS_X           8    // the frame is cut into regions, each holds the light brighter than the scene around it
#define LENS_LIGHTS_Y           4
#define LENS_LIGHT_STRIDE       8    // uints per light: position xy in lens units, energy rgb, float bits
#define LENS_STATE_COUNT        0    // live drops
#define LENS_STATE_COUNT_WORK   1    // drops in the work half
#define LENS_STATE_RADIUS_MAX   2    // largest contact radius in the work half, float bits
#define LENS_STATE_HEADS        4
#define LENS_STATE_NEXT         (LENS_STATE_HEADS + LENS_GRID_WIDTH * LENS_GRID_HEIGHT)
#define LENS_STATE_TARGET       (LENS_STATE_NEXT + LENS_DROPS_MAX)
#define LENS_STATE_LIGHTS       (LENS_STATE_TARGET + LENS_DROPS_MAX)
#define LENS_STATE_SIZE         (LENS_STATE_LIGHTS + LENS_LIGHTS_X * LENS_LIGHTS_Y * LENS_LIGHT_STRIDE)

// one drop on the lens, metres on the glass in the camera's frame, x right, y up
struct LensDrop
{
    SHARED_FLOAT2 position;
    SHARED_FLOAT2 velocity;
    SHARED_FLOAT2 lean; // force along the glass over the pinning force
    SHARED_FLOAT  mass; // kg
    SHARED_FLOAT  seed;
    SHARED_FLOAT  age;  // seconds
    SHARED_FLOAT  padding0;
    SHARED_FLOAT  padding1;
    SHARED_FLOAT  padding2;
};

// Static tree contacts are independent of the moving, ground-level spring field.
#define VEGETATION_BLOCKER_COUNT 8
struct VegetationBlocker
{
    SHARED_FLOAT4 center;  // xyz world centre, w distance fade
    SHARED_FLOAT4 right;   // unit axes, w half extent in metres
    SHARED_FLOAT4 up;
    SHARED_FLOAT4 forward;
};

// Shared by draw collection, the light upload and every pass using the frame constants.
namespace frame_option
{
    static const SHARED_UINT rt_sun_shadows   = 1u << 2;
    static const SHARED_UINT rt_local_shadows = 1u << 8;
    static const SHARED_UINT rt_shadows       = rt_sun_shadows | rt_local_shadows;
    // The path tracers own visibility and never select a deferred shadow pass.
    static const SHARED_UINT path_local_shadows = 1u << 9;
}

#define OCEAN_HULL_COUNT 4
struct FrameBufferData
{
    SHARED_MATRIX view;
    SHARED_MATRIX view_inverted;
    SHARED_MATRIX view_previous;
    SHARED_MATRIX projection;
    SHARED_MATRIX projection_inverted;
    SHARED_MATRIX projection_previous;
    SHARED_MATRIX view_projection;
    SHARED_MATRIX view_projection_inverted;
    SHARED_MATRIX view_projection_orthographic;
    SHARED_MATRIX view_projection_unjittered;
    SHARED_MATRIX view_projection_previous;
    SHARED_MATRIX view_projection_previous_unjittered;

    SHARED_FLOAT2 resolution_render;
    SHARED_FLOAT2 resolution_output;

    SHARED_FLOAT2 taa_jitter_current;
    SHARED_FLOAT2 taa_jitter_previous;

    SHARED_FLOAT camera_aperture;
    SHARED_FLOAT delta_time;
    SHARED_UINT  frame;
    SHARED_UINT  options;

    SHARED_FLOAT3 camera_position;
    SHARED_FLOAT  camera_near;

    SHARED_FLOAT3 camera_forward;
    SHARED_FLOAT  camera_far;

    SHARED_FLOAT camera_last_movement_time;
    SHARED_FLOAT hdr_enabled;
    SHARED_FLOAT hdr_max_nits;
    SHARED_FLOAT delta_time_real; // unscaled by the simulation time scale, for temporal filters and adaptation

    SHARED_FLOAT3 camera_position_previous;
    SHARED_FLOAT  resolution_scale;

#if defined(API_GRAPHICS_METAL) || defined(API_METAL) || defined(API_GRAPHICS_WEBGPU) || defined(API_WEBGPU)
    // metal gpus and wgsl have no fp64, the padding keeps the double's 8 bytes so the layout matches the other apis
    SHARED_FLOAT  time;
    SHARED_FLOAT  time_padding;
#else
    SHARED_DOUBLE time;
#endif
    SHARED_FLOAT  camera_fov;
    SHARED_FLOAT  restir_pt_scale;

    SHARED_FLOAT3 wind;
    SHARED_FLOAT  gamma;

    SHARED_FLOAT3 camera_right;
    SHARED_FLOAT  camera_exposure;

    SHARED_FLOAT restir_pt_light_count;
    // emissive triangle nee pool count, set by Renderer::UpdateAccelerationStructures, when
    // zero the restir initial ris pass falls back to the brdf + analytical light strategies
    // only, when non zero a third strategy area samples a random emissive triangle and the
    // balance heuristic mis denominator includes its solid angle pdf, see restir_pt.hlsl
    SHARED_FLOAT restir_pt_emissive_tri_count;
    // cumulus horizontal coverage, 0 = clear sky, 1 = overcast, authored on the directional light
    SHARED_FLOAT cloud_coverage;
    SHARED_FLOAT hdr_sdr_white_nits;

    // vr stereo - right eye matrices (left eye uses the primary matrices above)
    SHARED_MATRIX view_right;
    SHARED_MATRIX view_inverted_right;
    SHARED_MATRIX projection_right;
    SHARED_MATRIX projection_inverted_right;
    SHARED_MATRIX view_projection_right;
    SHARED_MATRIX view_projection_inverted_right;
    SHARED_MATRIX view_projection_previous_right;
    SHARED_MATRIX view_projection_unjittered_right;
    SHARED_MATRIX view_projection_previous_unjittered_right;
    SHARED_FLOAT3 camera_position_right;
    SHARED_FLOAT  camera_exposure_mode;
    SHARED_UINT   is_multiview;
    // horizontal meters added to every cloud noise lookup, rerolled per world load so each level shows a different cloudscape
    SHARED_FLOAT2 cloud_seed_offset;
    SHARED_FLOAT  resolution_scale_previous;

    // clustered lighting, populated each frame from camera near/far and the grid constants
    // exponential z slicing, slice = floor(log(view_z) * z_scale + z_bias)
    SHARED_UINT   cluster_count_x;
    SHARED_UINT   cluster_count_y;
    SHARED_UINT   cluster_count_z;
    SHARED_UINT   cluster_light_count;

    SHARED_FLOAT  cluster_z_scale;
    SHARED_FLOAT  cluster_z_bias;
    SHARED_UINT   volumetric_light_count;
    SHARED_FLOAT  geometry_error_pixels; // r.geometry_error_pixels, the most a drawn lod may differ from the finest geometry

    // fft ocean, filled each frame from the active Water component while it is enabled
    SHARED_FLOAT4 ocean_cascade_length;       // patch length (meters) per cascade
    SHARED_FLOAT  ocean_sea_level;
    SHARED_FLOAT  ocean_choppiness;
    SHARED_FLOAT  ocean_displacement_scale;
    SHARED_FLOAT  ocean_normal_strength;
    SHARED_UINT   ocean_cascade_count;
    SHARED_FLOAT  ocean_enabled;
    SHARED_FLOAT  ocean_turbidity;
    SHARED_FLOAT  ocean_caustics_intensity;

    // terrain heightfield in world xz, sampled by the ocean for shallow water
    SHARED_FLOAT4 terrain_height_mapping; // xy = world min xz, zw = 1 / world size
    SHARED_FLOAT  terrain_height_y;
    SHARED_FLOAT  terrain_height_enabled;
    SHARED_FLOAT  terrain_maps_enabled;
    // metres of ground that creep up anything intersecting the heightfield, 0 disables the blend
    SHARED_FLOAT  terrain_blend_height;

    SHARED_UINT   terrain_blend_material;  // bindless index of the terrain surface material
    SHARED_FLOAT  terrain_blend_tiling;    // terrain uv repeats per metre, matches the surface material
    SHARED_FLOAT  puddliness;              // 0 dry, 1 standing water in every low spot of terrain and roads
    SHARED_FLOAT  terrain_detail_subdivisions; // samples per coarse cell side of a detail page, 0 when no page is uploaded

    // breaking surf on the terrain shoreline, see common_ocean_shore.hlsl
    SHARED_FLOAT4 ocean_shore_mapping; // xy = world xz of the field origin, zw = 1 / world size
    SHARED_FLOAT4 ocean_shore_wave;    // x = offshore swell height (m), y = period (s), z = wrapped time (s), w = enabled
    SHARED_FLOAT4 ocean_shore_swell;   // xy = direction the swell travels, z = reach offshore (m), w = unused

    // World-space rigid rotation records, shared by both eyes. IDs match velocity.z.
    SHARED_FLOAT4 radial_blur_hubs[64];          // xyz = current pivot, w = unwrapped radians/frame
    SHARED_FLOAT4 radial_blur_axes[64];          // xyz = world rotation axis, w = object mask ID
    SHARED_FLOAT4 radial_blur_extents[64];       // x = outer radius (negative for a tire), y = half width, zw = screen uv travel of the pivot, previous minus current
    SHARED_FLOAT4 radial_blur_details[64];       // x = inner rim radius, yz = screen bounds center, w = uv half extent
    SHARED_FLOAT4 radial_blur_bounds;            // uv rectangle around every wheel on screen, xy = min, zw = max, empty when none spin
    SHARED_FLOAT  radial_blur_hub_count;
    // UTC fraction of the calendar day; the star catalogue uses the ephemeris transform below.
    SHARED_FLOAT  time_of_day;
    SHARED_FLOAT  grass_dryness; // 0..1 seasonal drying, shared by blades and terrain
    SHARED_UINT   radiance_cache_reset_frame; // first frame under the current lighting, shared by GI and reflections
    SHARED_FLOAT4 celestial_moon; // xyz observer direction, w illuminated fraction
    SHARED_FLOAT4 celestial_sun; // xyz observer direction, w lunar angular radius
    SHARED_FLOAT4 equatorial_x;
    SHARED_FLOAT4 equatorial_y;
    SHARED_FLOAT4 equatorial_z;

    // weather, x = rain intensity 0-1, y = how soaked exposed surfaces are 0-1, z = authored puddliness, w = puddliness the rain has filled
    SHARED_FLOAT4 weather;
    // rain occlusion grid, xy = world xz of the grid's min corner, z = cell size in metres, w = element offset of this frame's slice
    SHARED_FLOAT4 rain_occlusion;
    // the occupied car (draws flagged with bit 7), x = how soaked it is, it carries its water under a roof
    SHARED_FLOAT4 rain_vehicle;
    // its x, y and z axes in world space, the frame its water is simulated in
    SHARED_FLOAT4 rain_vehicle_axis[3];
    // the GPU simulates water on the baked body and glass (car_rain.hlsl)
    // origin xyz = world position of the car's frame, w = the evaporation clock
    // box xyz = car local min corner of the atlas, w = texel size in metres
    // atlas xy = dimensions in texels, z reserved, w = 1 after initialization
    // micro x = how long micro water lasts on the clock, y = milligrams of residue a sliding drop leaves per texel
    // faces[f] xy = origin of map f in the atlas, zw = its size, texels, the maps are +x -x +y -y +z -z
    SHARED_FLOAT4 rain_car_origin;
    SHARED_FLOAT4 rain_car_box;
    SHARED_FLOAT4 rain_car_atlas;
    SHARED_FLOAT4 rain_car_micro;
    SHARED_FLOAT4 rain_car_faces[6];
    // the dirt on the same car, in the same atlas (car_dirt.h), x = the dirt clock in seconds, y = 1 while it is shown
    SHARED_FLOAT4 car_dirt;

    // clip transforms for positions relative to camera_position (current) and camera_position_previous (previous)
    // world space float math loses ~0.5 mm a few km from the origin and the jitter reshuffles that rounding every frame
    SHARED_MATRIX view_projection_relative;
    SHARED_MATRIX view_projection_previous_relative;
    SHARED_MATRIX view_projection_relative_right;
    SHARED_MATRIX view_projection_previous_relative_right;

    // grass seen from further than its blades reach, the terrain takes on the carpet colour wherever
    // the grass slot would have grown, see grass_far_cover in g_buffer.hlsl
    SHARED_FLOAT4 grass_far_tint;  // xyz = grass material colour, w = 1 when active
    SHARED_FLOAT4 grass_far_fade;  // x = undercoat start, y = last ring fade start, z = last ring end, w = signed patch size
    SHARED_FLOAT4 grass_far_gate;  // x = biome min (negative ignores), y = max slope cos, z = ground mask bits, w = mask channel
    SHARED_FLOAT4 grass_far_patch; // x = patch coverage, y = patch edge, zw = unused

    // vegetation interaction field, xy = world xz of the field origin, z = 1 / world size, w = 1 when valid
    SHARED_FLOAT4 vegetation_field;
    SHARED_FLOAT4 vegetation_field_previous;

    // tire ruts, a toroidal field around the camera, see terrain_deformation.h
    // field xy = world xz of the window min, z = 1 / window size, w = 1 when anything is pressed in
    // bounds xy = min xz, zw = max xz of the pressed cells
    SHARED_FLOAT4 terrain_deformation;
    SHARED_FLOAT4 terrain_deformation_bounds;

    // interactive ocean wake, a toroidal field around the camera, see ocean_wake.h
    // xy = world xz of the window min, z = 1 / window size, w = 1 while waves are running
    SHARED_FLOAT4 ocean_wake;
    SHARED_FLOAT4 ocean_wake_previous;
    SHARED_FLOAT4 water_body; // x = 1 while the wake field is inside bounded water instead of the sea, y = the level of that water, z = 1 once the fft waves are ready
    SHARED_MATRIX ocean_hull[OCEAN_HULL_COUNT];
    SHARED_MATRIX ocean_hull_previous[OCEAN_HULL_COUNT];
    SHARED_UINT ocean_hull_count;
    SHARED_UINT ocean_hull_pad0;
    SHARED_UINT ocean_hull_pad1;
    SHARED_UINT ocean_hull_pad2;

    // the water on the front element of the camera that follows the car, simulated drop by drop on the gpu (lens_drops.hlsl)
    // what the glass feels comes from the cpu (car_lens.h), all in the camera's frame, x right, y up, z where it looks
    // lens units put the frame's height at -1 to 1 and its width at -aspect to aspect
    // lens_rain x = 0 off, 1 running, 2 wipe the glass first, y = circle of confusion in lens units, z = metres of glass the half height spans, w = aspect
    // lens_air xyz = the air over the glass, wind minus the camera's velocity, m/s, w = seconds this step
    // lens_force xyz = gravity minus the camera's acceleration, m/s^2, w = the evaporation clock
    // lens_spawn x = rain impacts this step, y = tyre mist impacts, z = mean diameter of the rain in metres, w = dryness of the air
    SHARED_FLOAT4 lens_rain;
    SHARED_FLOAT4 lens_air;
    SHARED_FLOAT4 lens_force;
    SHARED_FLOAT4 lens_spawn;

    // quantized camera anchor for proximity-weighted emissive triangle importance sampling (xyz = anchor, w = inv_radius_sq)
    SHARED_FLOAT4 restir_emissive_anchor;

    SHARED_FLOAT3 vegetation_blocker_min;
    SHARED_UINT   vegetation_blocker_count;
    SHARED_FLOAT3 vegetation_blocker_max;
    SHARED_UINT   vegetation_blocker_pad;
    VegetationBlocker vegetation_blockers[VEGETATION_BLOCKER_COUNT];
    VegetationBlocker car_cabin; // the seats and the air around them in the car being watched, center.w = 0 without one

#ifdef __cplusplus
    void set_bit(const bool set, const uint32_t bit)
    {
        options = set ? (options |= bit) : (options & ~bit);
    }
#endif
};

// push constant buffer - carries per-draw and per-pass data
// draw_index indexes into the bindless draw data buffer for transforms and material info
// material_index and is_transparent are pass-level state for compute shaders
// the 20 parameter slots are addressed by the pass_* tables below, set(slot, value) on the cpu,
// pass_float/pass_uint/pass_bool(slot) in hlsl, a vector takes consecutive slots, uints and
// bools are stored bit exact
struct PassBufferData
{
    SHARED_UINT draw_index     SHARED_DEFAULT(0);
    SHARED_UINT material_index SHARED_DEFAULT(0);
    SHARED_UINT is_transparent SHARED_DEFAULT(0);
    SHARED_UINT eye_index      SHARED_DEFAULT(0); // 0 = left / monoscopic, 1 = right

#ifdef __cplusplus
    float v[20] = {};

    void set(const uint32_t slot, const float value)                   { v[slot] = value; }
    void set(const uint32_t slot, const uint32_t value)                { v[slot] = std::bit_cast<float>(value); }
    void set(const uint32_t slot, const bool value)                    { set(slot, value ? 1u : 0u); }
    void set(const uint32_t slot, const spartan::math::Vector2& value) { v[slot] = value.x; v[slot + 1] = value.y; }
    void set(const uint32_t slot, const spartan::math::Vector3& value) { v[slot] = value.x; v[slot + 1] = value.y; v[slot + 2] = value.z; }
    void set(const uint32_t slot, const spartan::math::Vector4& value) { v[slot] = value.x; v[slot + 1] = value.y; v[slot + 2] = value.z; v[slot + 3] = value.w; }
    void set(const uint32_t slot, const spartan::Color& value)         { v[slot] = value.r; v[slot + 1] = value.g; v[slot + 2] = value.b; v[slot + 3] = value.a; }
#else
    float4 values[5];
#endif
};

// pass parameter slots, one table per shader, a slot number is followed by the type it holds
// two names may share a slot when they belong to different kernels of the same shader

// common_vertex_processing.hlsl, visible triangle draws (depth prepass, g-buffer, meshlet visualize)
namespace pass_visible_triangles
{
    static const SHARED_UINT region_base = 0; // uint, 0 for the opaque half, the half capacity for the alpha half
    static const SHARED_UINT late        = 2; // bool, draw only what the late cull appended
    static const SHARED_UINT meshlet_base = 3; // uint, offset within the current mesh dispatch range
}

namespace pass_meshlet_visualize
{
    static const SHARED_UINT color_by_draw_id = 1; // bool
}

namespace pass_depth_light
{
    static const SHARED_UINT light_index   = 0; // uint
    static const SHARED_UINT array_index   = 1; // uint
    static const SHARED_UINT instance_base = 2; // first global instance of a direct draw, zero for identity
}

// g_buffer.hlsl and common_vertex_processing.hlsl, grass scatter draws
namespace pass_grass_draw
{
    static const SHARED_UINT uv_patch        = 0;  // float
    static const SHARED_UINT lod_base        = 2;  // uint
    static const SHARED_UINT tracks          = 3;  // float4, origin xz, 1 / size, valid
    static const SHARED_UINT tracks_previous = 7;  // float4, same layout
    static const SHARED_UINT body            = 11; // float4, active, center xz, contact radius
    static const SHARED_UINT lod_distance    = 15; // float, metres, a mesh shader group past it builds the mid distance blade, 0 never does
    static const SHARED_UINT blade_state     = 16; // bool, grass_blade_prepare.hlsl ran for this draw list, see grass_blade_state.hlsl
    static const SHARED_UINT blend_reach     = 17; // float, metres, detail past it sinks to its dirt line instead of blending with the ground, 0 blends all of it
}

namespace pass_grass_populate
{
    static const SHARED_UINT cell_size             = 0;  // float
    static const SHARED_UINT ring_radius           = 1;  // float
    static const SHARED_UINT lod_base              = 2;  // uint
    static const SHARED_UINT max_instances_per_lod = 3;  // uint
    static const SHARED_UINT height_min            = 4;  // float
    static const SHARED_UINT height_max            = 5;  // float
    static const SHARED_UINT max_slope_cos         = 6;  // float
    static const SHARED_UINT inner_radius          = 7;  // float
    static const SHARED_UINT terrain_mapping       = 8;  // float4, map origin xz, 1 / map size xz
    static const SHARED_UINT patch_size            = 12; // float, signed
    static const SHARED_UINT patch_coverage        = 13; // float
    static const SHARED_UINT patch_edge            = 14; // float
    static const SHARED_UINT ground_mask           = 15; // uint
    static const SHARED_UINT min_slope_cos         = 16; // float
    static const SHARED_UINT slope_bias            = 17; // float
    static const SHARED_UINT height_fade           = 18; // float
    static const SHARED_UINT root_radius           = 19; // float, 0 when the blade mesh is not bounded
}

namespace pass_grass_indirect_args
{
    static const SHARED_UINT lod_caps  = 0; // uint x 3
    static const SHARED_UINT lod_count = 3; // uint
    static const SHARED_UINT cluster_pass = 4;
    static const SHARED_UINT cluster_offsets = 5; // uint x 3
    static const SHARED_UINT cluster_counts = 8; // uint x 3
}

namespace pass_grass_interaction
{
    static const SHARED_UINT origin          = 0;  // float2
    static const SHARED_UINT cell_size       = 2;  // float
    static const SHARED_UINT history_valid   = 3;  // bool
    static const SHARED_UINT origin_previous = 4;  // float2
    static const SHARED_UINT contact_count   = 6;  // uint
    static const SHARED_UINT delta_time      = 7;  // float
    static const SHARED_UINT track_center    = 8;  // float2
    static const SHARED_UINT track_radius    = 10; // float
    static const SHARED_UINT track_recovery  = 11; // float
    static const SHARED_UINT contact_extent  = 12; // float2
}

namespace pass_vegetation_interaction
{
    static const SHARED_UINT origin           = 0; // float2
    static const SHARED_UINT cell_size        = 2; // float
    static const SHARED_UINT history_valid    = 3; // bool
    static const SHARED_UINT origin_previous  = 4; // float2
    static const SHARED_UINT interactor_count = 6; // uint
    static const SHARED_UINT delta_time       = 7; // float
    static const SHARED_UINT frequency        = 8; // float, hz
    static const SHARED_UINT damping          = 9; // float, ratio
}

// the early and late cull run the same kernels, history_hiz says whether the early cull tested against
// last frame's hi-z, both get the same value because the late cull replays that test
namespace pass_instance_cull
{
    static const SHARED_UINT hiz_depth_bias = 0; // float
    static const SHARED_UINT task_count     = 1; // uint
    static const SHARED_UINT max_hiz_mip    = 2; // float
    static const SHARED_UINT max_instances  = 3; // uint
    static const SHARED_UINT late           = 4; // bool
    static const SHARED_UINT history_hiz    = 5; // bool
    static const SHARED_UINT max_impostors  = 6; // uint, 0 disables direct impostor batching
    static const SHARED_UINT collect_stats  = 7; // bool
}

namespace pass_indirect_cull
{
    static const SHARED_UINT hiz_depth_bias        = 0; // float
    static const SHARED_UINT max_hiz_mip           = 1; // float
    static const SHARED_UINT max_meshlet_instances = 2; // uint
    static const SHARED_UINT split_opaque_alpha    = 3; // bool
    static const SHARED_UINT wind_cache_limit      = 4; // uint
    static const SHARED_UINT late                  = 5; // bool
    static const SHARED_UINT history_hiz           = 6; // bool
    static const SHARED_UINT collect_stats         = 7; // bool
}

namespace pass_indirect_cull_triangle
{
    static const SHARED_UINT max_meshlet_instances = 0; // uint
    static const SHARED_UINT region_cap            = 1; // uint, per half capacity, doubles as the alpha region base
    static const SHARED_UINT late                  = 2; // bool, read the meshlets the late cull appended
}

// cull_phase.hlsl, records where the early survivors end and turns the late appended range into its own args
namespace pass_cull_phase
{
    static const SHARED_UINT mode = 0; // uint, CULL_PHASE_MODE_*
    static const SHARED_UINT finish_stats = 1; // bool, final cull of a sampled frame
    static const SHARED_UINT split_grids = 2; // bool, mesh draws can span two dispatches
}

// visibility_classify.hlsl / visibility_resolve.hlsl, tile classification and compute material resolve
namespace pass_visibility
{
    static const SHARED_UINT tile_stride           = 0; // uint, max tiles per category in visibility_tiles
    static const SHARED_UINT clear_gbuffer         = 1; // bool, zero g-buffer targets on sky/empty pixels during classify
    static const SHARED_UINT scatter_cleared       = 2; // bool, gpu scatter already drew into gbuffer_color (a > 0 masks visibility)
    static const SHARED_UINT category              = 3; // uint, 0 = opaque, 1 = alpha, 2 = impostor
    static const SHARED_UINT meshlet_half_capacity = 4; // uint, half of meshlet_instances capacity (opaque < half, alpha >= half)
}

// shadow_cull.hlsl, the count and write passes run the same kernel so both see identical visibility
namespace pass_shadow_cull
{
    static const SHARED_UINT slice_count      = 0; // uint
    static const SHARED_UINT caster_count     = 1; // uint
    static const SHARED_UINT task_count       = 2; // uint
    static const SHARED_UINT visible_capacity = 3; // uint
    static const SHARED_UINT write            = 4; // bool, false counts survivors, true writes them
}

// tessellated_cull.hlsl, one thread per tessellated draw, the early cull writes args [0, n) and the late cull [n, 2n)
namespace pass_tessellated_cull
{
    static const SHARED_UINT draw_count     = 0; // uint
    static const SHARED_UINT max_hiz_mip    = 1; // float
    static const SHARED_UINT hiz_depth_bias = 2; // float
    static const SHARED_UINT history_hiz    = 3; // bool
    static const SHARED_UINT late           = 4; // bool
}

namespace pass_virtual_shadow
{
    static const SHARED_UINT light_index  = 0;
    static const SHARED_UINT caster_count = 1;
    static const SHARED_UINT task_count   = 2;
    static const SHARED_UINT capacity     = 3;
    static const SHARED_UINT reset        = 4;
    static const SHARED_UINT phase        = 5;
}

namespace pass_light
{
    static const SHARED_UINT tile_category   = 0; // uint
    static const SHARED_UINT foliage_special = 1; // bool
    static const SHARED_UINT virtual_light   = 2;
    static const SHARED_UINT virtual_debug   = 3;
}

namespace pass_reflections_ssr
{
    static const SHARED_UINT checkerboard  = 0; // bool, thread x is a packed column
    static const SHARED_UINT history_valid = 1; // bool, last frame's lit scene can be read
    static const SHARED_UINT mip_count     = 2; // float, skysphere mips
}

namespace pass_reflections_shade
{
    static const SHARED_UINT light_count   = 0; // uint
    static const SHARED_UINT mip_count     = 1; // float, skysphere mips
    static const SHARED_UINT light_culling = 2; // bool
    static const SHARED_UINT checkerboard  = 3; // bool, thread x is a packed column
}

namespace pass_dnsr
{
    static const SHARED_UINT width         = 0;
    static const SHARED_UINT height        = 1;
    static const SHARED_UINT history_valid = 2;
    static const SHARED_UINT stability     = 3;
}

namespace pass_nrd_reflections
{
    static const SHARED_UINT checkerboard = 0; // bool, the radiance holds one pixel of each horizontal pair, packed to the left half
    static const SHARED_UINT packed_input = 1; // bool, unpack only, the same for the input the denoiser read
    static const SHARED_UINT mix_rays     = 2; // bool, unpack only, the output still holds the traced rays and ray reconstruction gets both
}

namespace pass_reflections_apply
{
    static const SHARED_UINT ray_traced_refraction = 0; // bool
    static const SHARED_UINT mip_count             = 1; // float, skysphere mips
    static const SHARED_UINT light_count           = 2; // uint
}

namespace pass_transparent
{
    static const SHARED_UINT mip_count              = 0; // float, skysphere mips
    static const SHARED_UINT light_count            = 1; // uint
    static const SHARED_UINT ray_traced_reflections = 2; // bool
    static const SHARED_UINT has_refraction_source  = 3; // bool
    static const SHARED_UINT apply_fog              = 4; // bool
}

namespace pass_ray_traced_shadows
{
    static const SHARED_UINT light_culling       = 0; // bool
    static const SHARED_UINT local_shadow_lights = 1; // uint x nrd_local_shadow_max, light index per sigma slot, 0 is empty
    static const SHARED_UINT distant_start       = local_shadow_lights + nrd_local_shadow_max; // float, camera distance in metres
    static const SHARED_UINT temporal_noise      = distant_start + 1; // bool, new rays every frame, for a denoiser that averages over time
}

// nrd_pack_shadows.hlsl and nrd_unpack_shadows.hlsl
namespace pass_nrd_shadows
{
    static const SHARED_UINT tan_light_angular_radius = 0; // float
    static const SHARED_UINT local_slice              = 1; // uint
    static const SHARED_UINT is_local                 = 2; // bool
    static const SHARED_UINT light_index              = 3; // uint, the local light the slice belongs to
}

namespace pass_path_tracing
{
    static const SHARED_UINT samples = 0; // previous samples, zero discards history
    static const SHARED_UINT bounces = 1;
    static const SHARED_UINT stride = 2;
    static const SHARED_UINT phase = 3;
    static const SHARED_UINT write_guides = 4;
    static const SHARED_UINT denoiser_samples = 5;
    static const SHARED_UINT environment_scale = 6; // positive for a captured sky
}

namespace pass_restir_temporal
{
    static const SHARED_UINT history_m_cap        = 0; // float, 0 keeps the default confidence cap
    static const SHARED_UINT instance_remap_count = 1; // uint, entries of restir_instance_remap, 0 when the history's tlas slots still match
    static const SHARED_UINT pool_remap_count     = 2; // uint, entries of restir_pool_remap, 0 when the history's emissive pool indices still match
}

namespace pass_rt_gi
{
    static const SHARED_UINT grid_width           = 0; // uint, uniform probe grid width
    static const SHARED_UINT grid_height          = 1; // uint, uniform probe grid height
    static const SHARED_UINT max_adaptive_probes  = 2; // uint, capacity of adaptive probe pool after uniform probes
    static const SHARED_UINT atlas_probes_x       = 3; // uint, number of 8x8 probe tiles per row in probe atlas
    static const SHARED_UINT light_count          = 4; // uint, shading light count
    static const SHARED_UINT mip_count            = 5; // float, skysphere mip count
    static const SHARED_UINT prev_frame_valid     = 6; // bool, previous probe data and radiance are valid
    static const SHARED_UINT debug_mode           = 7; // uint, r.ray_traced_gi_debug
    static const SHARED_UINT phase                = 8; // uint, sub-pass phase (0 = uniform place, 1 = adaptive place, etc.)
    static const SHARED_UINT history_valid        = 9; // bool, temporal history initialized
    static const SHARED_UINT tile_size            = 10; // uint, uniform probe spacing in pixels
}

namespace pass_bend_sss
{
    static const SHARED_UINT light_coordinate       = 0;  // float4
    static const SHARED_UINT wave_offset            = 4;  // float2
    static const SHARED_UINT inv_depth_texture_size = 6;  // float2
    static const SHARED_UINT near_depth             = 8;  // float
    static const SHARED_UINT far_depth              = 9;  // float
    static const SHARED_UINT array_slice            = 10; // uint
}

namespace pass_light_cluster_visualize
{
    static const SHARED_UINT mode = 0; // uint
    static const SHARED_UINT cap  = 1; // float, lights per cluster that map to full red
}

namespace pass_light_flare
{
    static const SHARED_UINT near_distance   = 0; // float
    static const SHARED_UINT size_scale      = 1; // float
    static const SHARED_UINT intensity_scale = 2; // float
    static const SHARED_UINT disc_size       = 3; // float, pixels
    static const SHARED_UINT max_size        = 4; // float, pixels
    static const SHARED_UINT occlusion       = 5; // bool
    static const SHARED_UINT fade_length     = 6; // float
}

// distant_lamp.hlsl
namespace pass_distant_lamp
{
    static const SHARED_UINT color        = 0; // float3
    static const SHARED_UINT intensity    = 3; // float, radiant intensity of one lamp
    static const SHARED_UINT fade_eye     = 4; // float3, where the real lights were handed out from
    static const SHARED_UINT fade_start   = 7; // float, metres
    static const SHARED_UINT fade_end     = 8; // float, metres
    static const SHARED_UINT range        = 9; // float, metres
    static const SHARED_UINT tan_half_fov = 10; // float, vertical
    static const SHARED_UINT angle        = 11; // float, half angle of the cone that hangs below the lantern
}

// distant_car.hlsl
namespace pass_distant_car
{
    static const SHARED_UINT tan_half_fov = 0; // float, vertical
}

// fog_froxel.hlsl and fog_medium.hlsl
namespace pass_fog
{
    static const SHARED_UINT reset_history  = 0; // bool, inject
    static const SHARED_UINT mist_density   = 1; // float, inject
    static const SHARED_UINT mist_height    = 2; // float, inject
    static const SHARED_UINT ground_mist    = 3; // float, inject
    static const SHARED_UINT mist_variation = 4; // float, inject
    static const SHARED_UINT trace_shadows  = 5; // bool, sky visibility and inject
    static const SHARED_UINT sample_atlas   = 6; // bool, inject
    static const SHARED_UINT debug_mode     = 0; // float, composite
}

namespace pass_split_rc
{
    static const SHARED_UINT width         = 0;
    static const SHARED_UINT height        = 1;
    static const SHARED_UINT cascade       = 2;
    static const SHARED_UINT reset         = 3;
    static const SHARED_UINT rate          = 4;
    static const SHARED_UINT phase         = 5;
    static const SHARED_UINT multibounce   = 6;
    static const SHARED_UINT previous      = 7;
    static const SHARED_UINT contact       = 8;
    static const SHARED_UINT falloff       = 10;
    static const SHARED_UINT cutoff        = 11;
    static const SHARED_UINT spread        = 12;
    static const SHARED_UINT instances     = 13;
    static const SHARED_UINT lights        = 14;
    static const SHARED_UINT mode          = 15;
    static const SHARED_UINT depth_jitter  = 16; // float2, projection used by rc_depths
}

namespace pass_light_image_based
{
    static const SHARED_UINT split_diffuse         = 3;
    static const SHARED_UINT split_specular        = 4;
    static const SHARED_UINT split_contact         = 5;
    static const SHARED_UINT environment_mip_count = 0; // float
    static const SHARED_UINT rt_gi_debug           = 1; // uint, r.ray_traced_gi_debug
    static const SHARED_UINT rt_gi_ready           = 2; // bool, rt_gi history target is populated this frame
}

namespace pass_light_integration
{
    static const SHARED_UINT mip_level = 0; // uint
    static const SHARED_UINT mip_count = 1; // uint
}

namespace pass_skysphere
{
    static const SHARED_UINT warmup_blend = 0; // float, 0 in steady state selects the partial dispatch
}

namespace pass_clouds
{
    static const SHARED_UINT reset_history   = 0; // bool, temporal
    static const SHARED_UINT write_velocity  = 0; // bool, final composite only
    static const SHARED_UINT environment_row = 0; // uint, environment, first pixel row of the strip
}

namespace pass_lens_drops
{
    static const SHARED_UINT phase      = 0;
    static const SHARED_UINT clear_grid = 0;
    static const SHARED_UINT simulate   = 1;
    static const SHARED_UINT spawn      = 2;
    static const SHARED_UINT insert     = 3;
    static const SHARED_UINT target     = 4;
    static const SHARED_UINT merge      = 5;
    static const SHARED_UINT lights     = 6;
}

#define CAR_RAIN_CAPACITY 131000u
#define CAR_RAIN_GRID_SIZE 262144u
namespace pass_car_rain
{
    static const SHARED_UINT specific     = 0;  // float3, gravity minus acceleration in car space
    static const SHARED_UINT dt           = 3;
    static const SHARED_UINT air          = 4;  // float3, relative to the moving car
    static const SHARED_UINT dryness      = 7;
    static const SHARED_UINT gravity      = 8;  // float3
    static const SHARED_UINT rain         = 11;
    static const SHARED_UINT exposure     = 12;
    static const SHARED_UINT seed         = 13;
    static const SHARED_UINT paint_count  = 14;
    static const SHARED_UINT dirty        = 15;
    static const SHARED_UINT offset       = 16; // first dirt command
    static const SHARED_UINT count        = 17; // commands or impact samples
    static const SHARED_UINT reset        = 18; // water, dirt, paint
    static const SHARED_UINT warmup       = 19;
    static const SHARED_UINT phase        = 19; // spatial passes only
    static const SHARED_UINT insert       = 0;
    static const SHARED_UINT target       = 1;
    static const SHARED_UINT merge        = 2;

    // Wipe reuses the weather slots for chassis-space blade endpoints.
    static const SHARED_UINT previous_start = 0;  // float3
    static const SHARED_UINT previous_end   = 4;  // float3
    static const SHARED_UINT current_start  = 8;  // float3
    static const SHARED_UINT current_end    = 12; // float3
    static const SHARED_UINT gather         = 0;
    static const SHARED_UINT release        = 1;
}

// every ocean shader through ocean_common.hlsl
namespace pass_ocean
{
    static const SHARED_UINT wind_direction     = 0;  // float2
    static const SHARED_UINT wind_speed         = 2;  // float
    static const SHARED_UINT reset_history      = 3;  // bool
    static const SHARED_UINT cascade_lengths    = 4;  // float4, metres
    static const SHARED_UINT amplitude          = 8;  // float
    static const SHARED_UINT choppiness         = 9;  // float
    static const SHARED_UINT displacement_scale = 10; // float
    static const SHARED_UINT elapsed            = 11; // seconds since previous FFT update
    static const SHARED_UINT fft_vertical       = 12; // bool
}

namespace pass_ssao
{
    static const SHARED_UINT reset_history = 0; // bool
    static const SHARED_UINT mip_count     = 1; // uint, packed depth and normal mips the cortao prepass writes
    static const SHARED_UINT step_size     = 2; // uint, a-trous wavelet step (1, 2, 4)
    static const SHARED_UINT final_pass    = 3; // bool, final a-trous pass resolves bent normal
}

namespace pass_depth_of_field
{
    static const SHARED_UINT aperture = 0; // float
    static const SHARED_UINT focus_distance = 1; // meters, zero selects autofocus
    static const SHARED_UINT blades         = 2; // float, below 3 the opening is round
    static const SHARED_UINT squeeze        = 3; // float, 1 spherical, 2 anamorphic
    static const SHARED_UINT strength       = 4; // float, 1 is what the lens would do
    static const SHARED_UINT photo          = 5; // uint, spend the taps of a photo
    static const SHARED_UINT dilate         = 6; // uint, how many tiles the largest foreground blur reaches, 0 builds the tiles
}

namespace pass_motion_blur
{
    static const SHARED_UINT shutter_speed = 0; // float
    static const SHARED_UINT mode          = 1; // float, above 1.5 shows the radial mask
    static const SHARED_UINT photo_frame_time = 2; // float, the time the spin of a photo's wheels is given over, 0 while the game runs
}

namespace pass_photo_motion
{
    static const SHARED_UINT shutter    = 0; // float, seconds
    static const SHARED_UINT body_count = 1; // uint, the world in slot 0 not counted
    static const SHARED_UINT id_count   = 2; // uint
    static const SHARED_UINT history    = 3; // uint, frames added up so far
}

namespace pass_cas
{
    static const SHARED_UINT sharpness = 0; // float
}

namespace pass_film_grain
{
    static const SHARED_UINT iso = 0; // float
}

namespace pass_chromatic_aberration
{
    static const SHARED_UINT aperture = 0; // float
}

namespace pass_vhs
{
    static const SHARED_UINT force_sdr = 0; // bool
}

namespace pass_cinematic
{
    static const SHARED_UINT fade       = 0; // float, 0 clear to 1 solid color
    static const SHARED_UINT fade_color = 1; // float3, display referred
    static const SHARED_UINT letterbox  = 4; // float, target aspect ratio, 0 is off
    static const SHARED_UINT force_sdr  = 5; // bool
}

namespace pass_xr_mirror
{
    static const SHARED_UINT display_size = 0; // float2, pixels the mirror texture is stretched over
    static const SHARED_UINT encode_srgb  = 2; // bool, srgb for a png instead of the desktop swapchain encoding
}

namespace pass_video_nv12
{
    static const SHARED_UINT frame_size = 0; // float2, pixels of the recording, the texture can be wider
}

namespace pass_bloom
{
    static const SHARED_UINT phase       = 0;
    static const SHARED_UINT weight      = 1; // float, fraction of the lower mip
    static const SHARED_UINT prefilter   = 0;
    static const SHARED_UINT downsample  = 1;
    static const SHARED_UINT reconstruct = 2;
    static const SHARED_UINT composite   = 3;
}

namespace pass_output
{
    static const SHARED_UINT tonemapping   = 0; // uint
    static const SHARED_UINT force_sdr     = 1; // bool
    static const SHARED_UINT output_linear = 2; // bool, sdr without the srgb encode, for targets that encode on write
    static const SHARED_UINT white_balance = 3; // float3, linear RGB gains including exposure trim
    static const SHARED_UINT grade         = 6; // float3, contrast, highlights and saturation
    static const SHARED_UINT local_exposure = 9; // float, strength of automatic local contrast compression
}

namespace pass_dlss_reactivity
{
    static const SHARED_UINT scale = 0; // float
}

namespace pass_upscaler_exposure
{
    static const SHARED_UINT inverse = 0; // bool, back to radiometric after the upscaler
}

namespace pass_taau
{
    static const SHARED_UINT reset_history = 0; // bool
    static const SHARED_UINT write_history = 1; // bool, mono only, writes the history into the post-process scratch
}

namespace pass_auto_exposure
{
    static const SHARED_UINT adaptation_speed      = 0; // float
    static const SHARED_UINT exposure_compensation = 1; // float
    static const SHARED_UINT has_depth             = 2; // bool
    static const SHARED_UINT has_sky_probe         = 3; // bool
}

namespace exposure_grid
{
    static const SHARED_UINT width  = 32;
    static const SHARED_UINT height = 18;
    static const SHARED_UINT slices = 16;
    static const SHARED_FLOAT min_ev = -8.0f; // log2 nits
    static const SHARED_FLOAT step_ev = 2.0f;
}

namespace pass_downsample
{
    static const SHARED_UINT minimum = 0; // bool
    static const SHARED_UINT maximum = 1; // bool
}

namespace pass_spd
{
    static const SHARED_UINT mip_count        = 0; // uint
    static const SHARED_UINT work_group_count = 1; // uint
    static const SHARED_UINT resolution       = 2; // float2
}

namespace pass_blur
{
    static const SHARED_UINT radius     = 0; // float
    static const SHARED_UINT vertical   = 1; // bool
    // composite, pixel rectangle of the target the blurred backdrop is copied into
    static const SHARED_UINT rect_x0    = 2; // float
    static const SHARED_UINT rect_y0    = 3; // float
    static const SHARED_UINT rect_x1    = 4; // float
    static const SHARED_UINT rect_y1    = 5; // float
    static const SHARED_UINT phase      = 6;
    static const SHARED_UINT gaussian   = 0;
    static const SHARED_UINT downsample = 1;
    static const SHARED_UINT composite  = 2;
}

namespace pass_vapor_rate
{
    static const SHARED_UINT tile_width  = 0;
    static const SHARED_UINT tile_height = 1;
}

namespace pass_particles
{
    static const SHARED_UINT emitter_index = 0; // uint
    static const SHARED_UINT use_texture   = 1; // bool
}

namespace pass_particles_volumetric
{
    static const SHARED_UINT reset_history = 0; // bool
    static const SHARED_UINT subsampled    = 1; // bool, accumulate rotating splats only when needed
}

// particles_fluid.hlsl, and every particle kernel that samples the fluid grid through common_particle_fluid.hlsl
// the grid mapping keeps its slots clear of the two tables above, a zero cell size means the fluid is not running
namespace pass_particles_fluid
{
    static const SHARED_UINT trace_scene     = 2;  // bool, TLAS available
    static const SHARED_UINT fade_rate       = 3;  // float, additional dissipation before sleep
    static const SHARED_UINT origin          = 4;  // float3, world position of the grid's minimum corner
    static const SHARED_UINT cell_size       = 7;  // float, metres
    static const SHARED_UINT origin_previous = 8;  // float3, solver kernels only from here on
    static const SHARED_UINT delta_time      = 11; // float
    static const SHARED_UINT ground_plane    = 12; // float4, cells below it are solid
    static const SHARED_UINT history_valid   = 16; // bool
    static const SHARED_UINT body_count      = 17; // uint
    static const SHARED_UINT wheel_count     = 18; // uint
    static const SHARED_UINT source_count    = 19; // uint
}

namespace pass_icon
{
    static const SHARED_UINT icon_size  = 0; // float2, pixels
    static const SHARED_UINT resolution = 2; // float2
}

namespace pass_font
{
    static const SHARED_UINT display_encoded = 0; // bool
    static const SHARED_UINT outline_color   = 1; // float4, zero alpha uses the per vertex color
}

namespace pass_outline
{
    static const SHARED_UINT color = 0; // float4
}

namespace pass_imgui
{
    static const SHARED_UINT flags       = 0; // uint
    static const SHARED_UINT mip_level   = 1; // float
    static const SHARED_UINT array_level = 2; // float
}

// texture_compress_bc1/3/4/5/7.hlsl
namespace pass_texture_compress
{
    static const SHARED_UINT blocks_per_group = 64;

    static const SHARED_UINT block_count_x  = 0; // uint
    static const SHARED_UINT block_count    = 1; // uint
    static const SHARED_UINT channel_0      = 2; // first source component for BC4/5
    static const SHARED_UINT input_offset   = 3; // uint
    static const SHARED_UINT output_offset  = 4; // uint
    static const SHARED_UINT mip_width      = 5; // uint
    static const SHARED_UINT mip_height     = 6; // uint
    static const SHARED_UINT groups_per_row = 7; // uint
    static const SHARED_UINT channel_1      = 8; // second source component for BC5
}

namespace pass_preview_studio
{
    static const SHARED_UINT backdrop_tint = 0; // float3
    static const SHARED_UINT replace_sky   = 3; // bool
    static const SHARED_UINT wire_mode     = 4; // float, 0 keeps the shaded wires, 1 bright, 2 dark
}

// note, the full uv state (tiling, offset, invert, rotation, world_space_uv) lives on DrawData,
// not here, so multiple renderables can share a material yet have per-instance uv tweaks
struct MaterialParameters
{
    // Dense material records reference shared texture descriptors; absent maps use slot 0.
    SHARED_UINT texture_indices[16];

    SHARED_FLOAT4 color SHARED_DEFAULT(spartan::math::Vector4::Zero);

    SHARED_FLOAT roughness  SHARED_DEFAULT(0.0f);
    SHARED_FLOAT metalness SHARED_DEFAULT(0.0f);
    SHARED_FLOAT normal     SHARED_DEFAULT(0.0f);
    SHARED_FLOAT height     SHARED_DEFAULT(0.0f);

    SHARED_UINT  flags             SHARED_DEFAULT(0);
    SHARED_FLOAT local_width       SHARED_DEFAULT(0.0f);
    SHARED_FLOAT local_height      SHARED_DEFAULT(0.0f);
    SHARED_FLOAT emissive_strength SHARED_DEFAULT(0.0f); // 0-1 scale for emissive_from_albedo, 1 maps to the composition nits

    SHARED_FLOAT subsurface_scattering;
    SHARED_FLOAT sheen;
    SHARED_FLOAT anisotropic;
    SHARED_FLOAT anisotropic_rotation;

    SHARED_FLOAT clearcoat;
    SHARED_FLOAT clearcoat_roughness;
    SHARED_FLOAT flake_strength;
    SHARED_FLOAT flake_scale;

    SHARED_FLOAT4 pearl_color SHARED_DEFAULT(spartan::math::Vector4::One);
    SHARED_FLOAT4 coat_tint SHARED_DEFAULT(spartan::math::Vector4::One);
    // rgb multiplies the emission map, w set means the color also emits on its own when there is no map
    SHARED_FLOAT4 emissive_color SHARED_DEFAULT(spartan::math::Vector4(1.0f, 1.0f, 1.0f, 0.0f));
    // rgb is the sheen color and w its roughness, black rgb derives the sheen from the base color and roughness
    SHARED_FLOAT4 sheen_color SHARED_DEFAULT(spartan::math::Vector4::Zero);

    SHARED_FLOAT alpha_cutoff SHARED_DEFAULT(0.6f);
    SHARED_FLOAT alpha_blend  SHARED_DEFAULT(0.0f); // transparent pixels blend over the background by alpha instead of shading as glass
    SHARED_FLOAT iridescence           SHARED_DEFAULT(0.0f); // thin film weight over the paint
    SHARED_FLOAT iridescence_thickness SHARED_DEFAULT(0.0f); // thin film thickness in nanometres

    SHARED_FLOAT pearl_strength;
    SHARED_FLOAT ior;
    SHARED_FLOAT absorption SHARED_DEFAULT(0.0f); // beer lambert dye density for glass, independent of alpha
    SHARED_FLOAT thickness  SHARED_DEFAULT(0.0f); // glass shell or foliage sheet thickness in meters

    // terrain, two disjoint roles sharing one block
    // on a terrain layer material these carry the procedural rule that decides where the layer appears
    // on the terrain surface material they carry the layer table location and the analysis map mapping
    // every group below is 16 bytes so the structured buffer layout stays aligned on both apis
    SHARED_FLOAT2 terrain_slope_range  SHARED_DEFAULT(spartan::math::Vector2::Zero); // radians, weight ramps in across the range
    SHARED_FLOAT2 terrain_height_range SHARED_DEFAULT(spartan::math::Vector2::Zero); // meters

    SHARED_FLOAT terrain_curvature_influence  SHARED_DEFAULT(0.0f); // positive favours concave, negative favours convex
    SHARED_FLOAT terrain_flow_influence       SHARED_DEFAULT(0.0f); // positive favours water channels
    SHARED_FLOAT terrain_occlusion_influence  SHARED_DEFAULT(0.0f); // positive favours crevices and valley floors
    SHARED_FLOAT terrain_insolation_influence SHARED_DEFAULT(0.0f); // positive favours sun facing slopes

    SHARED_FLOAT terrain_wear_influence       SHARED_DEFAULT(0.0f); // positive favours eroded bedrock
    SHARED_FLOAT terrain_deposition_influence SHARED_DEFAULT(0.0f); // positive favours accumulated sediment
    SHARED_FLOAT terrain_talus_influence      SHARED_DEFAULT(0.0f); // positive favours scree below cliffs
    SHARED_FLOAT terrain_weight_bias          SHARED_DEFAULT(1.0f); // overall priority against the other layers

    SHARED_FLOAT terrain_tiling_scale   SHARED_DEFAULT(1.0f); // multiplies the terrain uv, per layer texel density
    SHARED_FLOAT terrain_blend_contrast SHARED_DEFAULT(0.2f); // height blend band width, smaller is sharper
    SHARED_FLOAT terrain_porosity       SHARED_DEFAULT(0.5f); // how much the layer darkens when wet
    SHARED_FLOAT terrain_macro_strength SHARED_DEFAULT(1.0f); // large scale colour breakup amount

    SHARED_FLOAT4 terrain_world_mapping SHARED_DEFAULT(spartan::math::Vector4::Zero); // xy = world min xz, zw = 1 / world size xz

    SHARED_FLOAT terrain_sea_level   SHARED_DEFAULT(0.0f);
    SHARED_FLOAT terrain_snow_level  SHARED_DEFAULT(0.0f);
    SHARED_UINT  terrain_layer_base  SHARED_DEFAULT(0); // bindless material index of layer 0
    SHARED_UINT  terrain_layer_count SHARED_DEFAULT(0);

    SHARED_UINT  terrain_layer_stride SHARED_DEFAULT(0); // bindless indices between consecutive layers
    SHARED_UINT  terrain_flags        SHARED_DEFAULT(0);
    SHARED_FLOAT terrain_snow_amount  SHARED_DEFAULT(1.0f); // global snow multiplier, 0 disables the snow layer
    SHARED_FLOAT terrain_wetness      SHARED_DEFAULT(0.0f); // global wetness added on top of the flow driven amount

    // on any material, how far the ground creeps over this surface where it sinks into the terrain,
    // it scales the global blend height, 0 opts the material out
    SHARED_FLOAT terrain_blend           SHARED_DEFAULT(1.0f);
    // 0 is a long gradient up the surface, 1 is a hard waterline
    SHARED_FLOAT terrain_blend_sharpness SHARED_DEFAULT(0.5f);
    SHARED_FLOAT terrain_coating         SHARED_DEFAULT(0.0f);
    SHARED_FLOAT terrain_coating_scale   SHARED_DEFAULT(3.0f);

    // Additional surface flags. Thin walls, glTF normals, flexible stems.
    SHARED_UINT surface_flags SHARED_DEFAULT(0);
    // burley diffusion distance per color channel in meters, zero means the material has no diffusion profile
    SHARED_FLOAT3 subsurface_radius SHARED_DEFAULT(spartan::math::Vector3::Zero);

#ifndef __cplusplus
    bool has_subsurface_profile() { return subsurface_scattering > 0.0f && max(max(subsurface_radius.x, subsurface_radius.y), subsurface_radius.z) > 0.0f; }
    bool is_foliage()            { return (flags & ((1u << 11) | (1u << 12) | (1u << 21))) != 0u; }
    bool is_thin_walled()        { return (surface_flags & 1u) != 0; }
    // the left handed import mirrors the tangent frame, so the bitangent rebuilt from cross(n, t) points down the texture
    bool is_normal_green_up()    { return (surface_flags & 2u) != 0; }
    bool has_stem_wind()         { return (surface_flags & 4u) != 0; }
    // the surface of a Water component with a size, thickness = depth, normal = wave size, height = metres between the closest walls
    bool is_water_body()         { return (surface_flags & 8u) != 0; }
    float retroreflection()      { return float((surface_flags >> 8) & 0xFFu) * 4.0f; } // cd/lx/m2, white sheeting at 0.2 degrees
    bool has_texture_albedo()    { return (flags & (1 << 2))  != 0; }
    bool has_texture_normal()    { return (flags & (1 << 1))  != 0; }
    bool has_texture_height()    { return (flags & (1 << 0))  != 0; }
    bool has_texture_occlusion() { return (flags & (1 << 7))  != 0; }
    bool has_texture_roughness() { return (flags & (1 << 3))  != 0; }
    bool has_texture_metalness() { return (flags & (1 << 4))  != 0; }
    bool has_texture_emissive()  { return (flags & (1 << 6))  != 0; }
    bool is_terrain()            { return (flags & (1 << 8))  != 0; }
    bool emissive_from_albedo()  { return (flags & (1 << 15)) != 0; }
    bool has_emissive_color()    { return emissive_color.w > 0.0f; }
    bool is_alpha_tested()       { return (flags & (1 << 16)) != 0; }
    bool is_albedo_srgb()        { return (flags & (1 << 17)) != 0; }
    bool is_emissive_srgb()      { return (flags & (1 << 18)) != 0; }
    bool is_motion_blur_radial() { return (flags & (1 << 19)) != 0; }
    bool is_skid_mark()          { return (flags & (1 << 20)) != 0; }
    // a flat color emitter the emissive triangle pool samples directly, its hits must not add emission again
    bool is_pooled_emitter()     { return (flags & (1 << 24)) != 0; }
    bool is_hair()               { return (flags & (1u << 26)) != 0; }
    bool has_skin_layers()       { return (flags & (1u << 30)) != 0; }

    // terrain_flags bits, see terrain_layer.h
    bool terrain_layer_biplanar() { return (terrain_flags & (1 << 0)) != 0; }
    bool terrain_layer_pom()      { return (terrain_flags & (1 << 1)) != 0; }
    bool terrain_layer_snow()     { return (terrain_flags & (1 << 2)) != 0; }
    bool terrain_layer_cover()    { return (terrain_flags & (1 << 5)) != 0; }
    bool terrain_layer_below_sea(){ return (terrain_flags & (1 << 3)) != 0; }
    bool terrain_has_maps()       { return (terrain_flags & (1 << 4)) != 0; }
    bool terrain_layer_sand()     { return (terrain_flags & (1 << 16)) != 0; }
    bool terrain_layer_clearing() { return (terrain_flags & (1 << 17)) != 0; }
    // on the surface material bits 8 to 11 hold how many layers to sample and 12 to 15 the debug view
    uint terrain_layer_quality()  { return (terrain_flags >> 8)  & 0xFu; }
    uint terrain_debug_view()     { return (terrain_flags >> 12) & 0xFu; }
#endif
};

struct LightParameters
{
    SHARED_COLOR  color;
    SHARED_FLOAT3 position;
    SHARED_FLOAT  intensity;
    SHARED_FLOAT3 direction;
    SHARED_FLOAT  range;
    SHARED_FLOAT3 direction_right;
    SHARED_FLOAT  angle;
    SHARED_UINT   flags;
    SHARED_UINT   screen_space_shadow_slice_index;
    SHARED_FLOAT  area_width;
    SHARED_FLOAT  area_height;
    // Per-light constants shared by raster, ray hits and volume samples.
    SHARED_FLOAT3 area_up;
    SHARED_FLOAT  area_radius;
    SHARED_FLOAT  spot_cos_outer;
    SHARED_FLOAT  spot_angle_scale;
    SHARED_UINT   identity_low;
    SHARED_UINT   identity_high;
    SHARED_MATRIX transform[6];
    SHARED_FLOAT2 atlas_offsets[6];
    SHARED_FLOAT2 atlas_scales[6];
    SHARED_FLOAT2 atlas_texel_sizes[6];
};

struct Aabb
{
    SHARED_FLOAT3 min;
    SHARED_FLOAT  padding1;
    SHARED_FLOAT3 max;
    SHARED_FLOAT  padding2;
};

// per-blas-instance data (indexed by InstanceIndex() in rt shaders)
// carries the per-renderable uv state too so rt and raster see the same per-instance tweak
struct GeometryInfo
{
    SHARED_UINT vertex_offset;
    SHARED_UINT index_offset;

    SHARED_FLOAT2 uv_tiling      SHARED_DEFAULT(spartan::math::Vector2(1.0f, 1.0f));
    SHARED_FLOAT2 uv_offset      SHARED_DEFAULT(spartan::math::Vector2::Zero);
    SHARED_FLOAT2 uv_invert      SHARED_DEFAULT(spartan::math::Vector2::Zero);
    SHARED_FLOAT  uv_rotation    SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  uv_world_space SHARED_DEFAULT(0.0f);

    SHARED_UINT material_index;
    SHARED_UINT padding_rt;
    SHARED_UINT decal_offset SHARED_DEFAULT(0);
    SHARED_UINT decal_count SHARED_DEFAULT(0);
    // Explicit rows of the CPU row-vector matrices, independent of HLSL matrix packing.
    // Object-to-world xyz holds the linear rows; their w components hold translation xyz.
    SHARED_FLOAT4 object_to_world_0;
    SHARED_FLOAT4 object_to_world_1;
    SHARED_FLOAT4 object_to_world_2;
    SHARED_FLOAT4 world_to_object_0;
    SHARED_FLOAT4 world_to_object_1;
    SHARED_FLOAT4 world_to_object_2;
};

// emissive triangle for the restir nee pool, 64 bytes
// built once per frame on the cpu by walking renderables with non-zero emission, world space
// positions and normal are precomputed, area is in world units, the rgb radiance is the
// material emission radiance estimate (color * intensity), the shader samples a triangle by
// stepping a linear prefix sum stored in the alpha channels of v0.w (cumulative weight) and
// v1.w (per triangle weight = area * lum(emission)), the last triangle's cumulative weight is
// the total weight used to normalize the area pdf to a probability density
// see sample_emissive_tri_candidate in restir_pt.hlsl
struct EmissiveTriangle
{
    SHARED_FLOAT3 v0;          // world space vertex 0
    SHARED_FLOAT  weight;      // per triangle picking weight (area * lum(emission))
    SHARED_FLOAT3 v1;          // world space vertex 1
    SHARED_FLOAT  cdf;         // prefix sum of weight up to and including this triangle
    SHARED_FLOAT3 v2;          // world space vertex 2
    SHARED_FLOAT  area;        // world space triangle area
    SHARED_FLOAT3 normal;      // world space triangle normal (front side)
    SHARED_FLOAT  pad0         SHARED_DEFAULT(0.0f);
    SHARED_FLOAT3 emission;    // emitted radiance per unit projected area (world units)
    SHARED_FLOAT  pad1         SHARED_DEFAULT(0.0f);
};

// gpu-driven indirect draw arguments (matches VkDrawIndexedIndirectCommand layout)
// when used as the args for vkCmdDrawIndirect (non-indexed) the first 16 bytes alias to VkDrawIndirectCommand:
// index_count -> vertex_count, instance_count -> instance_count, first_index -> first_vertex, vertex_offset -> first_instance
struct IndirectDrawArgs
{
    SHARED_UINT index_count    SHARED_DEFAULT(0);
    SHARED_UINT instance_count SHARED_DEFAULT(0);
    SHARED_UINT first_index    SHARED_DEFAULT(0);
    SHARED_INT  vertex_offset  SHARED_DEFAULT(0);
    SHARED_UINT first_instance SHARED_DEFAULT(0);
};

// gpu-driven indirect dispatch arguments (matches VkDispatchIndirectCommand layout)
struct IndirectDispatchArgs
{
    SHARED_UINT group_count_x SHARED_DEFAULT(0);
    SHARED_UINT group_count_y SHARED_DEFAULT(1);
    SHARED_UINT group_count_z SHARED_DEFAULT(1);
};

// Receiver-scoped rigid surface deposits. The material buffer blue channel stores their coverage.
#define decal_max_per_receiver 48
struct DecalParameters
{
    SHARED_MATRIX world_to_decal;
    SHARED_FLOAT4 color; // linear albedo and opacity
    SHARED_FLOAT4 surface; // roughness, relief in metres, seed, grass fraction
    SHARED_UINT source_material SHARED_DEFAULT(0xffffffffu);
    SHARED_UINT kind SHARED_DEFAULT(0); // 0: deposit, 1: paint scratch (same buffer layout)
    SHARED_UINT use_texture_alpha SHARED_DEFAULT(0); // decals retain authored coverage even when no texel clips
    SHARED_UINT padding2 SHARED_DEFAULT(0);
};

// per-draw data for gpu-driven rendering (one entry per renderable lod, looked up with meshlet_instance_draw_index)
// flags bit 0: skinned (instance cull uses the dynamic world aabb, phase b keeps every meshlet, triangle pass skips backface)
// flags bit 1: per-instance (both cull phases rebuild the per-instance world transform from instance_index for per-instance bounds)
// flags bit 2: retired (was the hw-instancing fallback, the two-phase cull culls every instance individually)
// flags bit 3: two-sided material (triangle pass skips backface)
// flags bit 4: alpha-tested material (triangle pass routes survivors to the alpha half so the depth prepass can run opaque depth-only)
// flags bit 5: skip hi-z (recently moved, last frame occluder depth would pop the mesh)
// flags bit 6: exclude this draw from terrain blending/coating
// flags bit 7: part of the occupied car, its rain droplets answer the car's g forces
// flags bits 8-10: lod index of this draw, bits 11-13: mesh lod count, instance cull keeps the instance only on the lod its screen coverage wants
// geometry_first_index/geometry_vertex_offset hold the global geometry offsets for the lod (replaces what indirect_draw_args used to carry)
struct DrawData
{
    SHARED_MATRIX transform;
    SHARED_MATRIX transform_previous;
    SHARED_UINT decal_offset SHARED_DEFAULT(0);
    SHARED_UINT decal_count SHARED_DEFAULT(0);
    SHARED_UINT   motion_blur_id    SHARED_DEFAULT(0);
    SHARED_UINT   material_index    SHARED_DEFAULT(0);
    SHARED_FLOAT  wind_height       SHARED_DEFAULT(0.0f); // root to crown, shared across all wood and leaf submeshes
    SHARED_UINT   aabb_index        SHARED_DEFAULT(0);
    SHARED_UINT   geometry_first_index   SHARED_DEFAULT(0); // global first index into the geometry index buffer for this lod
    SHARED_UINT   flags             SHARED_DEFAULT(0);
    SHARED_UINT   instance_offset   SHARED_DEFAULT(0); // offset into the global instance buffer
    SHARED_UINT   instance_index    SHARED_DEFAULT(0); // per-draw instance to fetch, vs uses this in place of sv_instanceid
    SHARED_UINT   geometry_vertex_offset SHARED_DEFAULT(0); // global vertex offset for this lod (added to lod-local indices)
    SHARED_UINT   geometry_meshlet_offset SHARED_DEFAULT(0); // global first meshlet index for this lod, phase b expands meshlets from here
    SHARED_UINT   geometry_meshlet_count  SHARED_DEFAULT(0); // meshlet count for this lod, phase b loops over this many meshlets per surviving instance
    SHARED_UINT   meshlet_vertex_base SHARED_DEFAULT(0); // 32-bit global base; MeshletBounds offsets remain mesh-local
    SHARED_UINT   meshlet_micro_base  SHARED_DEFAULT(0);

    // per-renderable uv state, resolved on the cpu from the renderable's override or the material default
    // lets multiple renderables share a material yet tweak tiling, offset, rotation, invert, or world_space_uv independently
    SHARED_FLOAT2 uv_tiling        SHARED_DEFAULT(spartan::math::Vector2(1.0f, 1.0f));
    SHARED_FLOAT2 uv_offset        SHARED_DEFAULT(spartan::math::Vector2::Zero);
    SHARED_FLOAT2 uv_invert        SHARED_DEFAULT(spartan::math::Vector2::Zero);
    SHARED_FLOAT  uv_rotation      SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  uv_world_space   SHARED_DEFAULT(0.0f);

    // lod-local aabb, the cull shader uses this to dequantize the compressed MeshletBounds center/radius
    // diag is the precomputed length(extent), it's the reference distance for the u16-normalized radius and saves a sqrt per cull task
    SHARED_FLOAT3 geometry_bounds_min                  SHARED_DEFAULT(spartan::math::Vector3::Zero);
    SHARED_FLOAT  geometry_bounds_diag                 SHARED_DEFAULT(0.0f);
    SHARED_FLOAT3 geometry_bounds_extent               SHARED_DEFAULT(spartan::math::Vector3::Zero);
    // per-instance gpu distance cull, squared so the cull shader avoids a sqrt, the cpu side fills it from renderable->GetMaxRenderDistance(),
    // a sentinel of zero disables the check and is used for renderables that should never be distance-culled (terrain tiles for example),
    // this is critical for consolidated world-spanning entities (forest trees, rocks) where the per-entity cpu check always passes and the
    // gpu would otherwise burn cull task and survivor budget on instances far beyond the artist-set max render distance
    SHARED_FLOAT  max_render_distance_squared   SHARED_DEFAULT(0.0f);
    // Positive for the near draw, negative for its distant counterpart. Zero disables crossfading.
    SHARED_FLOAT  instance_lod_distance         SHARED_DEFAULT(0.0f);
    SHARED_UINT   previous_vertex_offset SHARED_DEFAULT(0); // relative arena offset, zero means unchanged pose

    SHARED_FLOAT3 cluster_center SHARED_DEFAULT(spartan::math::Vector3::Zero);
    SHARED_FLOAT  cluster_radius SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  cluster_error  SHARED_DEFAULT(0.0f);
    // foliage impostor, only read when flag bit 14 marks this draw as the camera facing card
    SHARED_UINT   impostor_texel_offset SHARED_DEFAULT(0);
    SHARED_UINT   impostor_layout       SHARED_DEFAULT(0); // frames | resolution << 8 | layers << 24
    SHARED_FLOAT3 impostor_center       SHARED_DEFAULT(spartan::math::Vector3::Zero);
    SHARED_FLOAT  impostor_radius       SHARED_DEFAULT(0.0f);
    SHARED_FLOAT2 impostor_uv_min       SHARED_DEFAULT(spartan::math::Vector2::Zero);
    SHARED_FLOAT2 impostor_uv_scale     SHARED_DEFAULT(spartan::math::Vector2::One);
};

// One CPU record describes up to 64 consecutive instances of a geometry range. GPU
// lanes expand the range; this avoids per-instance CPU writes and uploads.
#define INSTANCE_CULL_BATCH_SIZE 64u
#define INSTANCE_CULL_LATE_TASKS 32u
// CullTask.refinement_draw stores this tag plus a resident refinement draw index.
#define CULL_TASK_CLUSTER_REFINEMENT 0x40000000u
#define CULL_TASK_LEVEL_SHIFT 20u
#define CULL_TASK_LEVEL_MASK 0xfffffu
#define INSTANCE_CULL_DISPATCH_WIDTH 65535u
struct CullTask
{
    SHARED_UINT draw_index     SHARED_DEFAULT(0);
    SHARED_UINT canopy_draw SHARED_DEFAULT(0); // index + 1; bit 31 marks sibling ranges
    // Every batch starts at a multiple of INSTANCE_CULL_BATCH_SIZE. Its inclusive
    // end identifies both the aligned base and the valid lanes in the last batch.
    SHARED_UINT last_instance SHARED_DEFAULT(0);
    SHARED_UINT refinement_draw SHARED_DEFAULT(0); // optional tagged refinement draw
};

// emitted by the instance cull pass (phase a) for every surviving (renderable lod, instance) tuple
// the meshlet cull pass (phase b) dispatches one workgroup per entry and expands that instance's meshlets
// in the late cull the top bit of instance_index says the early cull already drew this instance
#define SURVIVING_INSTANCE_DRAWN_EARLY 0x80000000u
struct SurvivingInstance
{
    SHARED_UINT draw_index     SHARED_DEFAULT(0);
    SHARED_UINT instance_index SHARED_DEFAULT(0);
};

// occlusion culling runs twice a frame over the same survivor lists
// early: test against last frame's hi-z, draw the depth prepass, build a hi-z from it
// late: test against that hi-z, append what the early cull rejected, draw only the appended range
// Depth and visibility consume (base, draw count) for the current phase. G-buffer and
// debug draws use the full counts, starting at zero. Each meshlet pair is opaque, alpha.
#define CULL_PHASE_MESHLET_BASE_OPAQUE  0u
#define CULL_PHASE_MESHLET_BASE_ALPHA   1u
#define CULL_PHASE_TRIANGLE_BASE_OPAQUE 2u
#define CULL_PHASE_TRIANGLE_BASE_ALPHA  3u
#define CULL_PHASE_MESHLET_COUNT        4u // 2 totals
#define CULL_PHASE_MESHLET_DRAW_COUNT   6u // 2 active counts
#define CULL_PHASE_IMPOSTOR_BASE        8u
#define CULL_PHASE_IMPOSTOR_COUNT       9u
#define CULL_PHASE_IMPOSTOR_DRAW_COUNT  10u
#define CULL_PHASE_COUNT                11u
#define CULL_PHASE_MODE_SNAPSHOT        0u
#define CULL_PHASE_MODE_LATE_MESHLETS   1u
#define CULL_PHASE_MODE_LATE_TRIANGLES  2u
#define CULL_PHASE_MODE_EARLY_MESHLETS  3u

// a dispatch dimension is capped at 65535 groups, so mesh draws lay their meshlets out in rows of this many groups
// triangle_dispatch_args slots 4 to 7 hold the grids of slots 0 to 3, a power of two keeps every grid within 2^22 groups
// slots 8 and 9 hold early/total and late impostor counts, slots 10 and 11 hold their 16-quad-per-group mesh grids
#define MESH_GRID_WIDTH                 256u
#define MESH_GRID_MAX_GROUPS            (1u << 22u)
#define MESH_GRID_ARGS_SLOT             4u
#define IMPOSTOR_BATCH_SIZE             16u
#define IMPOSTOR_ARGS_SLOT              8u
#define IMPOSTOR_GRID_ARGS_SLOT         10u

// Tags 1-5 store category + 1. Tag zero with a nonzero payload is a road.
// ID zero remains sky, so meshlet zero always uses a conventional tag.
// Meshlet payloads use 22 bits relative to the dispatch-sized block and 7 for the triangle.
// Tags 6 and 7 address the second block in the full opaque and alpha resolve kernels.
// Impostors use all 29 payload bits for the quad index.
#define VIS_CATEGORY_SHIFT              29u
#define VIS_CATEGORY_TAG(category)      (((category) + 1u) << VIS_CATEGORY_SHIFT)
#define VIS_FLAG_IMPOSTOR               VIS_CATEGORY_TAG(VIS_CATEGORY_IMPOSTOR)
#define VIS_TRI_BITS                    7u
#define VIS_TRI_MASK                    ((1u << VIS_TRI_BITS) - 1u)
#define VIS_IMPOSTOR_MASK               ((1u << VIS_CATEGORY_SHIFT) - 1u)
#define VIS_MESHLET_MASK                (VIS_IMPOSTOR_MASK >> VIS_TRI_BITS)
#define VIS_TILE_SIZE                   8u
#define VIS_CATEGORY_OPAQUE             0u
#define VIS_CATEGORY_ALPHA              1u
#define VIS_CATEGORY_IMPOSTOR           2u
#define VIS_CATEGORY_OPAQUE_STANDARD    3u
#define VIS_CATEGORY_OPAQUE_TERRAIN     4u
#define VIS_CATEGORY_OPAQUE_ROAD        5u
#define VIS_CATEGORY_COUNT              6u
#define VIS_SECOND_BLOCK_TAG            6u

inline SHARED_UINT visibility_category(SHARED_UINT id)
{
    const SHARED_UINT tag = id >> VIS_CATEGORY_SHIFT;
    if (tag == 0u && id != 0u) return VIS_CATEGORY_OPAQUE_ROAD;
    return tag >= VIS_SECOND_BLOCK_TAG ? tag - VIS_SECOND_BLOCK_TAG : tag - 1u;
}

inline SHARED_UINT visibility_meshlet(SHARED_UINT id)
{
    const SHARED_UINT block = (id >> VIS_CATEGORY_SHIFT) >= VIS_SECOND_BLOCK_TAG ? MESH_GRID_MAX_GROUPS : 0u;
    return block | ((id >> VIS_TRI_BITS) & VIS_MESHLET_MASK);
}
// material flags behind the heavy g-buffer paths
#define VIS_MATERIAL_FLAG_HEIGHT        (1u << 0)
#define VIS_MATERIAL_FLAG_TERRAIN       (1u << 8)
// Only the road surface with ordinary texture, colour-space and shoulder
// flags qualifies. Mixed materials keep the general opaque kernel.
#define VIS_ROAD_SURFACE                (1u << 22)
#define VIS_ROAD_MATERIAL_FLAGS         (0xFFu | (1u << 17) | (1u << 18) | VIS_ROAD_SURFACE | (1u << 29))
#define VIS_ROAD_EXCLUDED_DRAW_FLAGS    ((1u << 7) | (1u << 14) | (16383u << 16))
// water, road, road paint, car paint, these always need the full resolve
#define VIS_MATERIAL_FULL_FLAGS         ((1u << 13) | (1u << 22) | (1u << 23) | (1u << 25))
// Statistics and the exact early/late survivor counts are never dispatched.
// Keep the counts separate from the rounded grids used for indirect dispatch.
#define GEOMETRY_STATS_SLOT             12u
#define INSTANCE_COUNT_SLOT             13u
#define MESH_SECOND_GRID_ARGS_SLOT      (INSTANCE_COUNT_SLOT + 2u) // same order as slots 4 to 7
#define TRIANGLE_DISPATCH_ARGS_COUNT    (MESH_SECOND_GRID_ARGS_SLOT + 4u)

// gpu-driven shadow maps, one record per shadow casting draw, culled per (atlas slice, instance) by shadow_cull.hlsl
// the lod geometry is stored twice because directional cascades bias the lod one step coarser than local lights
// bounds are the world aabb when shadow_caster_flag_world_bounds is set, otherwise the lod 0 local aabb of one instance
#define shadow_caster_flag_world_bounds 1u
#define shadow_caster_flag_wind         2u
#define shadow_caster_flag_lod          4u
#define shadow_caster_lod_shift         3u
#define shadow_caster_lod_count_shift   6u
#define shadow_cull_group_size          64u

// The directory wraps in world space. Only the inner 12 pages on either side of the camera are requested.
static const SHARED_UINT vsm_levels        = 8u;
static const SHARED_UINT vsm_grid          = 32u;
static const SHARED_UINT vsm_table_count   = vsm_levels * vsm_grid * vsm_grid;
static const SHARED_UINT vsm_pool_width    = 32u;
static const SHARED_UINT vsm_pool_count    = vsm_pool_width * vsm_pool_width;
#if defined(API_GRAPHICS_WEBGPU) || defined(API_WEBGPU)
// Leave room for both filter borders within WebGPU's 4096-wide shadow budget.
static const SHARED_UINT vsm_page_texels   = 120u;
#else
static const SHARED_UINT vsm_page_texels   = 128u;
#endif
static const SHARED_UINT vsm_border        = 4u;
static const SHARED_UINT vsm_tile_size     = vsm_page_texels + 2u * vsm_border;
static const SHARED_UINT vsm_atlas_size    = vsm_pool_width * vsm_tile_size;

struct ShadowCaster
{
    SHARED_UINT draw_data_index        SHARED_DEFAULT(0);
    SHARED_UINT instance_offset        SHARED_DEFAULT(0); // global instance pool offset, 0 when not instanced
    SHARED_UINT instance_count         SHARED_DEFAULT(1);
    SHARED_UINT flags                  SHARED_DEFAULT(0);
    SHARED_UINT index_count_directional SHARED_DEFAULT(0);
    SHARED_UINT first_index_directional SHARED_DEFAULT(0);
    SHARED_INT  vertex_offset_directional SHARED_DEFAULT(0);
    SHARED_UINT index_count_local      SHARED_DEFAULT(0);
    SHARED_UINT first_index_local      SHARED_DEFAULT(0);
    SHARED_INT  vertex_offset_local    SHARED_DEFAULT(0);
    SHARED_UINT shadow_revision        SHARED_DEFAULT(0);
    SHARED_UINT padding1               SHARED_DEFAULT(0);
    SHARED_FLOAT3 bounds_min           SHARED_DEFAULT(spartan::math::Vector3::Zero);
    SHARED_FLOAT  max_shadow_distance  SHARED_DEFAULT(0.0f); // 0 disables the per instance distance test
    SHARED_FLOAT3 bounds_max           SHARED_DEFAULT(spartan::math::Vector3::Zero);
    SHARED_FLOAT  padding2             SHARED_DEFAULT(0.0f);
};

#define tessellated_flag_skip_hiz 1u
struct TessellatedDraw
{
    SHARED_FLOAT3 bounds_min           SHARED_DEFAULT(spartan::math::Vector3::Zero);
    SHARED_FLOAT  max_distance_squared SHARED_DEFAULT(0.0f); // 0 disables the distance test
    SHARED_FLOAT3 bounds_max           SHARED_DEFAULT(spartan::math::Vector3::Zero);
    SHARED_UINT   flags                SHARED_DEFAULT(0);
    SHARED_UINT   index_count          SHARED_DEFAULT(0);
    SHARED_UINT   first_index          SHARED_DEFAULT(0);
    SHARED_UINT   vertex_offset        SHARED_DEFAULT(0);
    SHARED_UINT   first_instance       SHARED_DEFAULT(0);
    SHARED_UINT   instance_count       SHARED_DEFAULT(1);
    SHARED_UINT   padding[3]           SHARED_DEFAULT({});
};

// Optional root-wind cache, indexed by global instance. Overflow falls back to the mesh evaluator, which is not
// bit-identical to the compute one, so the slot choice must not depend on per-pass survivor order.
#define TREE_WIND_CACHE_CAPACITY 262144u
struct CachedTreeWind
{
    SHARED_FLOAT4 current_axis_drive;
    SHARED_FLOAT4 current_phase_gust_micro;
    SHARED_FLOAT4 previous_axis_drive;
    SHARED_FLOAT4 previous_phase_gust_micro;
};

// emitted by the meshlet cull pass for every surviving (renderable lod, meshlet, instance) tuple
// indexed by the triangle cull pass (one workgroup per surviving meshlet)
struct MeshletInstance
{
    // The high bit records whether culling populated the root-wind cache. Its slot is
    // draw.instance_offset + instance_index, so storing that index again wastes 4 bytes.
    SHARED_UINT draw_index_and_wind SHARED_DEFAULT(0);
    SHARED_UINT meshlet_index       SHARED_DEFAULT(0);
    SHARED_UINT instance_index      SHARED_DEFAULT(0);
};

inline SHARED_UINT meshlet_instance_draw_index(MeshletInstance instance)
{
    return instance.draw_index_and_wind & 0x7fffffffu;
}

inline SHARED_UINT meshlet_instance_wind_slot(MeshletInstance instance, SHARED_UINT instance_offset)
{
    return (instance.draw_index_and_wind & 0x80000000u) != 0u ? instance_offset + instance.instance_index + 1u : 0u;
}

#ifdef __cplusplus
static_assert(sizeof(MeshletInstance) == 12);
#endif

// per-meshlet bounding sphere and topology ranges
// center/radius are quantized into the lod's local aabb (drawdata.geometry_bounds_min, drawdata.geometry_bounds_extent), the cull shader dequantizes on read
// first_index is relative to the lod's index_offset within the global index buffer, triangle_count is packed into the high 7 bits
// first_vertex is mesh-local in the unique-vertex remap buffer; DrawData supplies the global base, vertex_count occupies the high 7 bits
// first_micro indexes the packed micro-index buffer (one uint local index per corner, 3 * triangle_count entries)
// the bounds are conservative, the cpu-side packer pads radius to cover center/radius quantization error so culling can never reject a sphere that the true geometry occupied
struct MeshletBounds
{
    // [u16 cx | u16 cy] center x/y as unorm quantized into the lod aabb
    SHARED_UINT center_xy             SHARED_DEFAULT(0);
    // [u16 cz | u16 r] center z as unorm into the lod aabb, radius as unorm into the lod aabb diagonal length
    SHARED_UINT center_z_radius       SHARED_DEFAULT(0);
    // backface cone, [s8 ax | s8 ay | s8 az | s8 cutoff], snorm, cutoff = 127 means degenerate cone -> no backface cull
    SHARED_UINT cone_axis_cutoff      SHARED_DEFAULT(0);
    // [bits 0..24 first_index] + [bits 25..31 triangle_count], first_index max 32m (33,554,432), triangle_count max 127 (engine cap 124)
    SHARED_UINT first_index_tri_count SHARED_DEFAULT(0);
    // [bits 0..24 first_vertex] + [bits 25..31 vertex_count], first_vertex into the unique remap buffer, vertex_count max 64
    SHARED_UINT first_vertex_vert_count SHARED_DEFAULT(0);
    // byte/element offset into the micro-index buffer, one uint local index per triangle corner
    SHARED_UINT first_micro           SHARED_DEFAULT(0);
};
// packing helpers for the meshlet bounds, kept here so cpu builder and gpu cull stay in lockstep
#define MESHLET_FIRST_INDEX_BITS   25u
#define MESHLET_FIRST_INDEX_MAX    ((1u << MESHLET_FIRST_INDEX_BITS) - 1u)
#define MESHLET_FIRST_INDEX_MASK   MESHLET_FIRST_INDEX_MAX
#define MESHLET_TRI_COUNT_SHIFT    MESHLET_FIRST_INDEX_BITS
#define MESHLET_TRI_COUNT_MASK     0x7Fu
#define MESHLET_FIRST_VERTEX_BITS  25u
#define MESHLET_FIRST_VERTEX_MAX   ((1u << MESHLET_FIRST_VERTEX_BITS) - 1u)
#define MESHLET_FIRST_VERTEX_MASK  MESHLET_FIRST_VERTEX_MAX
#define MESHLET_VERT_COUNT_SHIFT   MESHLET_FIRST_VERTEX_BITS
#define MESHLET_VERT_COUNT_MASK    0x7Fu

// must mirror meshlet_max_triangles in geometry_processing.h, 124 triangles -> 372 indices
#define MESHLET_MAX_TRIANGLES 124
#define MESHLET_MAX_INDICES   (MESHLET_MAX_TRIANGLES * 3)
#define MESHLET_MAX_VERTICES  64
#define MESH_SHADER_NUMTHREADS 32
#define GRASS_MESH_MAX_VERTICES 64
#define GRASS_MESH_MAX_TRIANGLES 64
#define GRASS_BLADE_STATE_CAPACITY (1536 * 1024) // blades, 64 bytes each, 96 MiB, see grass_blade_state.hlsl

// clustered lighting grid dimensions, 16x9 matches a 16:9 aspect ratio and 24 exponential z slices
// keep these in sync with the cluster_z_scale, cluster_z_bias compute on the cpu
#define CLUSTER_COUNT_X     16
#define CLUSTER_COUNT_Y     9
#define CLUSTER_COUNT_Z     24
#define CLUSTER_COUNT_TOTAL (CLUSTER_COUNT_X * CLUSTER_COUNT_Y * CLUSTER_COUNT_Z)
#define CLUSTER_MAX_LIGHTS  256
#define CLUSTER_LIGHT_CAPACITY 16384u // size of the source light buffer

// visible triangle, packed into a single uint
// high 24 bits: meshlet instance index (16M cap), low 8 bits: triangle index within the meshlet (124 cap)
// emitted by the triangle cull pass, consumed by the vertex shader via sv_vertexid / 3
#define VISIBLE_TRI_PACK(mi, tri) (((mi) << 8u) | ((tri) & 0xffu))
#define VISIBLE_TRI_MI(packed)    ((packed) >> 8u)
#define VISIBLE_TRI_IDX(packed)   ((packed) & 0xffu)

// vertex pulling - global geometry buffer exposed as a structured buffer (24 bytes)
// uv is half2, normal/tangent are octahedral snorm 16:16, decoded in shader via unpack_vertex_*
struct PulledVertex
{
    SHARED_FLOAT3 position;
    SHARED_UINT   uv;      // f16 x | f16 y
    SHARED_UINT   normal;  // s16 oct.x | s16 oct.y
    SHARED_UINT   tangent; // s16 oct.x | s16 oct.y
};

// vertex pulling - instance buffer, 32 bytes per instance, mirrors the cpu side Instance struct
// positions are full float, a half quantizes to a quarter metre a few hundred metres from the
// tile origin, which floats trees off the ground and buries rocks in it
struct PackedInstance
{
    SHARED_FLOAT pos_x;
    SHARED_FLOAT pos_y;
    SHARED_FLOAT pos_z;
    SHARED_UINT  rotation_xy; // signed normalized 16-bit quaternion components
    SHARED_UINT  rotation_zw;
    SHARED_FLOAT scale_x;
    SHARED_FLOAT scale_y;
    SHARED_FLOAT scale_z;
};

// 16-byte grass instance, written by the populate compute
struct GrassInstance
{
    SHARED_FLOAT pos_x;
    SHARED_FLOAT pos_y;
    SHARED_FLOAT pos_z;
    SHARED_UINT  normal_yaw_scale; // normal_oct (high 16) | yaw_packed (8) | scale_packed (8)
};

// gpu particle (176 bytes, keep the structured-buffer stride aligned to float4)
struct Particle
{
    SHARED_FLOAT3 position;
    SHARED_FLOAT  lifetime     SHARED_DEFAULT(0.0f); // remaining
    SHARED_FLOAT3 previous_position;
    SHARED_FLOAT previous_size SHARED_DEFAULT(0.0f);
    SHARED_FLOAT4 ground_plane; // captured at birth; zero normal disables ballistic ground collision
    SHARED_FLOAT3 velocity;
    SHARED_FLOAT  max_lifetime SHARED_DEFAULT(0.0f); // initial
    SHARED_FLOAT4 color;                              // current rgba
    SHARED_FLOAT  size          SHARED_DEFAULT(0.0f); // current
    SHARED_UINT   emitter_index SHARED_DEFAULT(0);    // emitter that spawned this particle
    SHARED_FLOAT  start_size    SHARED_DEFAULT(0.0f); // birth size, captured so later emitter changes do not resize live particles
    SHARED_FLOAT  end_size      SHARED_DEFAULT(0.0f); // death size, captured for the same reason
    SHARED_FLOAT4 birth_color;
    SHARED_FLOAT4 wake_origin;  // xyz = shed contact point, w = circulation strength
    SHARED_FLOAT4 wake_axis;    // xyz = travel direction at birth, w = tire radius
    SHARED_FLOAT4 birth_effect; // buoyancy, cooling rate, rollup, emissive strength
    // Stable owner identity prevents recycled emitter indices adopting old particles.
    SHARED_UINT owner_id_low  SHARED_DEFAULT(0);
    SHARED_UINT owner_id_high SHARED_DEFAULT(0);
    SHARED_UINT fluid_deposited SHARED_DEFAULT(0); // this parcel also fed the Eulerian grid at birth
    SHARED_UINT end_rgb9e5 SHARED_DEFAULT(0); // HDR fade colour captured at birth
};

// gpu emitter parameters
struct EmitterParams
{
    SHARED_FLOAT4 ground_plane;
    SHARED_FLOAT3 position;
    SHARED_FLOAT  emission_rate    SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  lifetime         SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  start_speed      SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  start_size       SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  end_size         SHARED_DEFAULT(0.0f);
    SHARED_COLOR  start_color;
    SHARED_COLOR  end_color;
    SHARED_FLOAT  gravity_modifier SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  radius           SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  delta_time       SHARED_DEFAULT(0.0f);
    SHARED_UINT   max_particles    SHARED_DEFAULT(0); // total active particle buffer span
    SHARED_UINT   range_start      SHARED_DEFAULT(0);
    SHARED_UINT   range_count      SHARED_DEFAULT(0);
    SHARED_UINT   emit_count       SHARED_DEFAULT(0);
    SHARED_UINT   frame            SHARED_DEFAULT(0);
    SHARED_UINT   emitter_count    SHARED_DEFAULT(0);
    SHARED_UINT   blend_mode       SHARED_DEFAULT(0);
    SHARED_UINT   lighting_mode    SHARED_DEFAULT(0);
    SHARED_UINT   render_mode      SHARED_DEFAULT(0);
    SHARED_FLOAT  volume_density   SHARED_DEFAULT(1.0f);
    SHARED_FLOAT  volume_anisotropy SHARED_DEFAULT(0.35f);
    SHARED_FLOAT  volume_shadowing SHARED_DEFAULT(0.5f);
    SHARED_FLOAT3 emission_direction;
    SHARED_FLOAT  emission_cone_angle SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  directional_blend   SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  soft_depth_scale     SHARED_DEFAULT(20.0f);
    SHARED_FLOAT  drag                 SHARED_DEFAULT(1.2f);
    SHARED_FLOAT  turbulence_strength  SHARED_DEFAULT(0.3f);
    SHARED_FLOAT  wind_influence       SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  velocity_inheritance SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  velocity_stretch     SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  emissive_strength    SHARED_DEFAULT(0.0f);
    SHARED_UINT   flipbook_rows        SHARED_DEFAULT(1);
    SHARED_UINT   flipbook_columns     SHARED_DEFAULT(1);
    SHARED_FLOAT  flipbook_fps         SHARED_DEFAULT(0.0f);
    SHARED_FLOAT3 emitter_velocity;
    // splat every nth particle into the volume grid, each one scatters into hundreds of voxels so the
    // cost is unbounded in live particle count, the survivors carry the dropped density
    SHARED_UINT   volume_splat_stride SHARED_DEFAULT(1);
    // smoking tire aerodynamics, centre and axis locate the axle, radius is the tread radius, the
    // tread drags a boundary layer around itself and the ground confines it to the rear lower quadrant
    SHARED_FLOAT3 vortex_center;
    SHARED_FLOAT  vortex_strength SHARED_DEFAULT(0.0f);
    SHARED_FLOAT3 vortex_axis;
    SHARED_FLOAT  vortex_radius   SHARED_DEFAULT(0.0f);
    // thermal buoyancy that fades as the plume entrains cold air, shear rollup of the wall jet against
    // the tarmac, and the counter rotating pair shed off the tread shoulders once the emitter moves
    SHARED_FLOAT  thermal_strength SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  thermal_decay    SHARED_DEFAULT(2.5f);
    SHARED_FLOAT  rollup_strength  SHARED_DEFAULT(0.0f);
    SHARED_FLOAT  wake_strength    SHARED_DEFAULT(0.0f);
    // warps the texture lookup with a scrolling field so a puff boils from the inside, what a flipbook
    // buys with baked frames except continuous in time, so it cannot strobe or pop back to frame zero
    SHARED_FLOAT  churn_strength   SHARED_DEFAULT(0.0f);
    // set when a top level acceleration structure is bound, the simulation then traces against the real
    // world instead of the depth buffer, which only ever knew about the front layer of what was on screen
    SHARED_UINT   collision_traced SHARED_DEFAULT(0);
    // how far a particle has to get from the emitter before collision engages, an emitter buried inside
    // geometry such as an exhaust tip needs enough of this to clear the bodywork around it
    SHARED_FLOAT  collision_clearance SHARED_DEFAULT(0.0f);
    // weather rain, particles die where the rain occlusion grid says a roof or the ground stops them
    SHARED_UINT   rain_occluded SHARED_DEFAULT(0);
    // permit litter to fade in on visible surfaces
    SHARED_UINT   seed_visible  SHARED_DEFAULT(0);
    // set for smoke that also lives in the fluid grid, inside the grid its particles ride the solved flow
    // as tracers and stay out of the volume, the grid density stands in for them until they leave it
    SHARED_UINT   fluid_tracer   SHARED_DEFAULT(0);
    SHARED_UINT   leaf_material SHARED_DEFAULT(0xffffffffu);
    SHARED_UINT   leaf_instance SHARED_DEFAULT(0);
    SHARED_UINT   owner_id_low  SHARED_DEFAULT(0);
    SHARED_UINT   owner_id_high SHARED_DEFAULT(0);
};

// world space body wake samples, shared by every emitter, kept out of EmitterParams since d3d12 caps structured buffer elements at 2048 bytes
struct ParticleWakeSample
{
    SHARED_FLOAT4 center_strength;
    SHARED_FLOAT4 axis_length;
    SHARED_FLOAT4 shape; // half width, vortex radius, age, reserved
};

// one entry of the fluid scene, what the four vectors hold depends on the kind, see particles_fluid.hlsl
// body, two records: centre | right, half width | up, half height | forward, half length
//                    linear velocity | angular velocity | pivot | unused
// wheel:             hub, radius | axle, half width | hub velocity, spin in rad/s | unused
// source:            position, radius | velocity, density per second | heat, shade, jet rate | previous position
struct ParticleFluidRecord
{
    SHARED_FLOAT4 a;
    SHARED_FLOAT4 b;
    SHARED_FLOAT4 c;
    SHARED_FLOAT4 d;
};

// c++ backward compatibility aliases
#ifdef __cplusplus
namespace spartan
{
    using Cb_Frame            = FrameBufferData;
    using Pcb_Pass            = PassBufferData;
    using Sb_Material         = MaterialParameters;
    using Sb_Light            = LightParameters;
    using Sb_Aabb             = Aabb;
    using Sb_GeometryInfo     = GeometryInfo;
    using Sb_EmissiveTriangle = EmissiveTriangle;
    using Sb_IndirectDrawArgs     = IndirectDrawArgs;
    using Sb_IndirectDispatchArgs = IndirectDispatchArgs;
    static_assert(sizeof(DecalParameters) == 112);
    using Sb_DrawData         = DrawData;
    using Sb_MeshletBounds    = MeshletBounds;
    using Sb_CullTask          = CullTask;
    using Sb_SurvivingInstance = SurvivingInstance;
    using Sb_ShadowCaster      = ShadowCaster;
    static_assert(sizeof(Sb_ShadowCaster) == 80);
    using Sb_TessellatedDraw   = TessellatedDraw;
    static_assert(sizeof(Sb_TessellatedDraw) == 64);
    using Sb_MeshletInstance   = MeshletInstance;
    using Sb_CachedTreeWind    = CachedTreeWind;
    static_assert(sizeof(Sb_CachedTreeWind) == 64);
    using Sb_Particle         = Particle;
    using Sb_EmitterParams    = EmitterParams;
    using Sb_ParticleWake     = ParticleWakeSample;
    using Sb_ParticleFluidRecord = ParticleFluidRecord;
    static_assert(sizeof(Sb_ParticleFluidRecord) == 64);
    using Sb_GrassInstance    = GrassInstance;
    static_assert(sizeof(LensDrop) == 48);

    static_assert(sizeof(Sb_IndirectDrawArgs) == sizeof(uint32_t) * 5);
    static_assert(sizeof(Sb_MeshletBounds) == sizeof(uint32_t) * 6);
}
#else
// hlsl backward compatibility alias
#define aabb Aabb
#endif

#endif // SPARTAN_SHARED_BUFFERS
