/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_VERTEX_PROCESSING
#define SPARTAN_COMMON_VERTEX_PROCESSING

#include "common.hlsl"
#include "common_vegetation.hlsl"
#include "terrain_deformation.hlsl"
#if defined(GRASS_INSTANCED)
#include "grass_body.hlsl"
#include "common_car_cabin.hlsl"
#endif

// Depth, shadow and G-buffer passes share the transforms to keep depth and motion vectors consistent.

// shared in-shader vertex container
// holds the 24-byte cpu vertex plus per-instance fields populated from the geometry_instances buffer in gpu-driven paths
// this struct must NOT be used as a vertex shader input parameter, the cpu input layout only supplies the 4 base attributes
// for cpu-driven entry points use Vertex_PosUvNorTan_Cpu and call to_full_vertex to fill the instance fields with zeros
struct Vertex_PosUvNorTan
{
    float3 position;
    uint   vertex_id;
    uint   uv_packed;
    uint   normal_packed;
    uint   tangent_packed;
    float4x4 instance_transform;
};

// matches the 24-byte PosUvNorTan input layout plus the system-provided vertex index
// uv/normal/tangent are R32_Uint and decoded in shader, the instance fields are not part of the input layout
struct Vertex_PosUvNorTan_Cpu
{
    uint   vertex_id      : SV_VertexID;
    float3 position       : POSITION;
    uint   uv_packed      : TEXCOORD;
    uint   normal_packed  : NORMAL;
    uint   tangent_packed : TANGENT;
};

static const float4x4 identity_transform = float4x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1);

// Direct draws start with an identity instance transform.
Vertex_PosUvNorTan to_full_vertex(Vertex_PosUvNorTan_Cpu cpu_input)
{
    Vertex_PosUvNorTan v;
    v.position            = cpu_input.position;
    v.vertex_id           = cpu_input.vertex_id;
    v.uv_packed           = cpu_input.uv_packed;
    v.normal_packed       = cpu_input.normal_packed;
    v.tangent_packed      = cpu_input.tangent_packed;
    v.instance_transform = identity_transform;
    return v;
}

// CPU meshes and procedural grass use different encodings for the same affine transform.
float4x4 instance_matrix(float3 position, float4 q, float3 scale)
{
    float xx = q.x * q.x, xy = q.x * q.y, xz = q.x * q.z, xw = q.x * q.w;
    float yy = q.y * q.y, yz = q.y * q.z, yw = q.y * q.w;
    float zz = q.z * q.z, zw = q.z * q.w;
    return float4x4(
        float4(float3(1.0f - 2.0f * (yy + zz), 2.0f * (xy + zw), 2.0f * (xz - yw)) * scale.x, 0),
        float4(float3(2.0f * (xy - zw), 1.0f - 2.0f * (xx + zz), 2.0f * (yz + xw)) * scale.y, 0),
        float4(float3(2.0f * (xz + yw), 2.0f * (yz - xw), 1.0f - 2.0f * (xx + yy)) * scale.z, 0),
        float4(position, 1));
}

// Mesh instances store a signed 16-bit quaternion and three independent scales.
float4x4 compose_packed_instance(PackedInstance instance)
{
    float4 q = normalize(float4(
        (int(instance.rotation_xy << 16) >> 16), (int(instance.rotation_xy) >> 16),
        (int(instance.rotation_zw << 16) >> 16), (int(instance.rotation_zw) >> 16)) / 32767.0f);
    float3 position = float3(instance.pos_x, instance.pos_y, instance.pos_z);
    float3 scale    = float3(instance.scale_x, instance.scale_y, instance.scale_z);
    return instance_matrix(position, q, scale);
}

// Mesh shaders cache the instance transform once per meshlet.
Vertex_PosUvNorTan pull_vertex_cached(uint vertex_id)
{
    PulledVertex pulled = load_pulled_vertex(vertex_id);

    Vertex_PosUvNorTan v;
    v.position           = pulled.position;
    v.vertex_id          = vertex_id;
    v.uv_packed          = pulled.uv;
    v.normal_packed      = pulled.normal;
    v.tangent_packed     = pulled.tangent;
    v.instance_transform = identity_transform;

    return v;
}

Vertex_PosUvNorTan pull_vertex(uint vertex_id, uint instance_id, uint instance_offset)
{
    // Non-instanced draws address the identity instance at slot zero.
    Vertex_PosUvNorTan v = pull_vertex_cached(vertex_id);
    v.instance_transform = compose_packed_instance(geometry_instances[instance_offset + instance_id]);
    return v;
}

// gpu-driven path entry, populates _draw and the meshlet handle from the visible triangle list
// vertex_id is sv_vertexid for a non-instanced indirect draw, vertex_count = visible_triangle_count * 3
// both draws issue with first_vertex 0 so the region base must be added here rather than relying on sv_vertexid (api dependent)
Vertex_PosUvNorTan pull_visible_triangle_vertex(uint vertex_id, out MeshletInstance mi_out)
{
    uint local_triangle = vertex_id / 3u;
    uint corner         = vertex_id - local_triangle * 3u;
    uint region_base    = pass_uint(pass_visible_triangles::region_base);
    // the late draws cover only what the late cull appended after the early survivors of the same half
    if (pass_bool(pass_visible_triangles::late))
        region_base += cull_phase[region_base == 0u ? CULL_PHASE_TRIANGLE_BASE_OPAQUE : CULL_PHASE_TRIANGLE_BASE_ALPHA];
    uint triangle_slot  = region_base + local_triangle;

    uint packed       = visible_triangles[triangle_slot];
    uint mi_idx       = VISIBLE_TRI_MI(packed);
    uint triangle_idx = VISIBLE_TRI_IDX(packed);

    mi_out = meshlet_instances[mi_idx];
    _draw  = indirect_draw_data[meshlet_instance_draw_index(mi_out)];

    MeshletBounds mb      = meshlet_bounds[mi_out.meshlet_index];
    uint global_index_pos = _draw.geometry_first_index + meshlet_decode_first_index(mb) + triangle_idx * 3u + corner;
    uint local_vertex_id  = geometry_indices[global_index_pos];
    uint global_vertex_id = local_vertex_id + _draw.geometry_vertex_offset;

    return pull_vertex(global_vertex_id, mi_out.instance_index, _draw.instance_offset);
}

// vertex buffer output
struct gbuffer_vertex
{
    precise float4 position  : SV_POSITION;
    float4 position_previous : POS_CLIP_PREVIOUS;
    float3 normal            : NORMAL_WORLD;
    float3 tangent           : TANGENT_WORLD;
    float4 uv_misc           : TEXCOORD;  // xy uv, z height percent, w instance data
    float width_percent      : TEXCOORD2; // temp, will remove
    nointerpolation uint material_index : TEXCOORD3; // for indirect draws, material index passed from vs
    nointerpolation uint view_id        : TEXCOORD4; // multiview eye index (0 = left, 1 = right)
    // per-renderable uv transform passed through for the pixel shader's world-space-uv path,
    // nointerpolation since these are constant per draw
    nointerpolation float4 uv_xform_ts  : TEXCOORD5; // xy = tiling, zw = offset
    nointerpolation float4 uv_xform_ir  : TEXCOORD6; // xy = invert, z = rotation, w = unused
    nointerpolation uint draw_flags    : TEXCOORD8;
    nointerpolation uint2 decal_range  : TEXCOORD9;
    nointerpolation uint motion_blur_id : TEXCOORD10;
    float2 ocean_world_xz               : TEXCOORD7; // undisplaced clipmap world xz, fft normal/foam are indexed in this domain
};

// The indirect path exports one draw index instead of repeating immutable UV
// transforms, material index and flags at every vertex. Pixel invocations fetch
// those fields from the same draw record already used by geometry processing.
struct gbuffer_indirect_vertex
{
    precise float4 position  : SV_POSITION;
    float4 position_previous : POS_CLIP_PREVIOUS;
    float3 normal            : NORMAL_WORLD;
    float3 tangent           : TANGENT_WORLD;
    float4 uv_misc           : TEXCOORD;
    float width_percent      : TEXCOORD2;
    nointerpolation uint draw_index : TEXCOORD3;
    nointerpolation uint view_id    : TEXCOORD4;
    float2 ocean_world_xz     : TEXCOORD7;
};

gbuffer_indirect_vertex pack_gbuffer_indirect(gbuffer_vertex vertex, uint draw_index)
{
    gbuffer_indirect_vertex packed;
    packed.position = vertex.position;
    packed.position_previous = vertex.position_previous;
    packed.normal = vertex.normal;
    packed.tangent = vertex.tangent;
    packed.uv_misc = vertex.uv_misc;
    packed.width_percent = vertex.width_percent;
    packed.draw_index = draw_index;
    packed.view_id = vertex.view_id;
    packed.ocean_world_xz = vertex.ocean_world_xz;
    return packed;
}

gbuffer_vertex unpack_gbuffer_indirect(gbuffer_indirect_vertex packed)
{
    _draw = indirect_draw_data[packed.draw_index];
    gbuffer_vertex vertex;
    vertex.position = packed.position;
    vertex.position_previous = packed.position_previous;
    vertex.normal = packed.normal;
    vertex.tangent = packed.tangent;
    vertex.uv_misc = packed.uv_misc;
    vertex.width_percent = packed.width_percent;
    vertex.material_index = _draw.material_index;
    vertex.view_id = packed.view_id;
    vertex.ocean_world_xz = packed.ocean_world_xz;
    vertex.uv_xform_ts = float4(_draw.uv_tiling, _draw.uv_offset);
    vertex.uv_xform_ir = float4(_draw.uv_invert, _draw.uv_rotation, _draw.uv_world_space);
    vertex.motion_blur_id = _draw.motion_blur_id;
    vertex.draw_flags = _draw.flags;
    vertex.decal_range = uint2(_draw.decal_offset, _draw.decal_count);
    return vertex;
}

// Scatter draw constants are uniform, so they do not need vertex exports.
struct gbuffer_scatter_vertex
{
    precise float4 position : SV_POSITION;
    float4 position_previous : POS_CLIP_PREVIOUS;
    float3 normal : NORMAL_WORLD;
    float3 tangent : TANGENT_WORLD;
    float4 uv_misc : TEXCOORD;
    float width_percent : TEXCOORD2;
};

gbuffer_scatter_vertex pack_gbuffer_scatter(gbuffer_vertex vertex)
{
    gbuffer_scatter_vertex packed;
    packed.position = vertex.position;
    packed.position_previous = vertex.position_previous;
    packed.normal = vertex.normal;
    packed.tangent = vertex.tangent;
    packed.uv_misc = vertex.uv_misc;
    packed.width_percent = vertex.width_percent;
    return packed;
}

gbuffer_vertex unpack_gbuffer_scatter(gbuffer_scatter_vertex packed)
{
    gbuffer_vertex vertex = (gbuffer_vertex)0;
    vertex.position = packed.position;
    vertex.position_previous = packed.position_previous;
    vertex.normal = packed.normal;
    vertex.tangent = packed.tangent;
    vertex.uv_misc = packed.uv_misc;
    vertex.width_percent = packed.width_percent;
    vertex.material_index = buffer_pass.material_index;
    vertex.uv_xform_ts = float4(1, 1, 0, 0);
    return vertex;
}

// slim mesh-shader depth payload, opaque prepass uses position only via depth_mesh_position
struct depth_mesh_position
{
    precise float4 position : SV_POSITION;
};

struct depth_mesh_vertex
{
    precise float4 position             : SV_POSITION;
    float4 uv_misc                      : TEXCOORD;
    nointerpolation uint material_index : TEXCOORD3;
    nointerpolation uint view_id        : TEXCOORD4;
};

// Culling must use exactly the same transform as the visible and depth geometry.
float4x4 pull_instance_transform(uint instance_offset, uint instance_id)
{
    if (instance_offset == 0u)
        return identity_transform;
    return compose_packed_instance(geometry_instances[instance_offset + instance_id]);
}

float3x3 rotation_matrix(float3 axis, float angle)
{
    float c = cos(angle);
    float s = sin(angle);
    float t = 1.0f - c;

    axis = normalize(axis);

    return float3x3(
        t * axis.x * axis.x + c,
        t * axis.x * axis.y - s * axis.z,
        t * axis.x * axis.z + s * axis.y,
        
        t * axis.x * axis.y + s * axis.z,
        t * axis.y * axis.y + c,
        t * axis.y * axis.z - s * axis.x,
        
        t * axis.x * axis.z - s * axis.y,
        t * axis.y * axis.z + s * axis.x,
        t * axis.z * axis.z + c
    );
}

// world-space tile period for the baked wind field, must match the artistic intent for gust scale
// every wind_world_period meters the texture wraps once, smaller values give smaller, more chaotic gusts
static const float wind_world_period = 80.0f;
static const float wind_flow_uv_per_second  = 0.03f;
static const float wind_micro_uv_per_second = 0.12f;

// gust fronts: bands of pressure that roll downwind, the pressure channel sets where they are strong
static const float wind_gust_length   = 64.0f;  // meters along the wind per texture tile for the gust strength patches
static const float wind_gust_width    = 170.0f; // meters across the wind per texture tile, long patches make long fronts
static const float wind_gust_speed    = 6.0f;   // meters per second the fronts travel downwind
static const float wind_front_spacing = 16.0f;  // meters between successive fronts of the primary train

// one front per unit phase, the arrival is quicker than the relaxation but both stay soft, a rise over
// a seventh of the spacing drew a hard edged band that the eye tracks across the whole field
float wind_front(float phase)
{
    float s    = frac(phase);
    float rise = smoothstep(1.0f, 0.62f, s);
    float tail = smoothstep(0.0f, 0.62f, s);
    return rise * tail;
}

// Grass blades are light, a 2 m/s breeze already lays them over noticeably, so the response
// rises fast and saturates instead of growing linearly with wind speed
float grass_wind_response()
{
    return 1.0f - exp(-length(buffer_frame.wind.xz) * 0.3f);
}

// trees and shrubs use the same saturating curve, a light breeze already moves the canopy
float tree_wind_response()
{
    return 1.0f - exp(-length(buffer_frame.wind.xz) * 0.35f);
}

// smooth world-space value noise for coherent botanical tint, arch, micro-gust eddies, and wildflower species drifts
float foliage_value_noise(float2 p)
{
    // Integer corners, a float hash reads raw bits and the compiler can fuse the + 1 into its multiply,
    // neighbouring cells then disagree about the corner they share and the field steps on every cell edge
    uint2  i = (uint2)(int2)floor(p);
    float2 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);
    float a = hash_unit(hash_mix(i.x * 374761393u + i.y * 668265263u));
    float b = hash_unit(hash_mix((i.x + 1u) * 374761393u + i.y * 668265263u));
    float c = hash_unit(hash_mix(i.x * 374761393u + (i.y + 1u) * 668265263u));
    float d = hash_unit(hash_mix((i.x + 1u) * 374761393u + (i.y + 1u) * 668265263u));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// Sample the same 15 m patches at the blade root and on the distant terrain.
float grass_meadow_field(float2 world_xz)
{
    return foliage_value_noise(world_xz * 0.065f + float2(7.1f, 19.3f));
}

float grass_dry_patch(float meadow)
{
    // Drier pockets turn first. Leave some variation between neighbouring stalks.
    return 0.96f * smoothstep(0.48f, 0.92f, buffer_frame.grass_dryness + (meadow - 0.5f) * 0.94f);
}

// shaped gust pressure at a world position, 0..1, the same value drives bending and the wind sheen
// two front trains travel with the pressure patches, the flow channel bends the front lines so they
// curve and break up, and calm stretches between patches keep the fronts readable
float wind_gust(float2 world_xz, float time)
{
    float2 wind_xz  = buffer_frame.wind.xz;
    float  wind_mag = length(wind_xz);
    float2 along    = wind_mag > 1e-4f ? wind_xz / wind_mag : float2(0.0f, 1.0f);
    float2 across   = float2(-along.y, along.x);

    float  travel = dot(world_xz, along) - time * wind_gust_speed;
    float  side   = dot(world_xz, across);
    float4 field  = tex_wind_field.SampleLevel(GET_SAMPLER(sampler_bilinear_wrap), float2(travel / wind_gust_length, side / wind_gust_width), 0);

    // near ground turbulence intensity is about 0.2 to 0.3, gusts modulate the breeze instead of
    // switching it on and off, and multi-scale micro eddies break up coherent long-wave stripes
    float front_a  = wind_front(travel / wind_front_spacing + field.r * 1.1f + field.g * 0.6f);
    float front_b  = wind_front(travel / (wind_front_spacing * 1.63f) + side / (wind_front_spacing * 7.0f) + field.g * 1.1f + 0.37f);
    float eddy     = foliage_value_noise(world_xz * 0.075f - along * time * 1.35f + float2(field.r, field.g) * 1.8f);
    float micro_ed = foliage_value_noise(world_xz * 0.21f - along * time * 2.1f + float2(11.7f, 29.3f));
    float front    = 0.44f * front_a + 0.31f * front_b + 0.25f * eddy;
    float strength = smoothstep(0.1f, 0.9f, field.b);
    return saturate(0.22f + 0.78f * strength * (0.40f + 0.48f * front + 0.12f * micro_ed));
}

// shared wind sample for grass and trees
// reading from the once-per-frame baked wind_field texture: rg = flow vector, b = gust pressure, a = micro turbulence
struct wind_sample
{
    float3 bend_dir_world; // unit vector in world xz plane the surface should bend toward
    float  bend_strength;  // dimensionless bend amplitude, scales with wind magnitude and local gust pressure
    float  gust;           // raw gust pressure 0..1, useful for non-rotational displacement
    float  micro;          // signed high-frequency jitter, [-0.5, 0.5]
};

// Both individual blades and authored plants sample the same travelling fronts.
// The instance wind cache stores the raw gust for current and previous frames.
float grass_pressure(float gust)
{
    return grass_wind_response() * (0.4f + 0.9f * smoothstep(0.2f, 1.0f, gust));
}

wind_sample evaluate_wind(
    float3 world_position,
    float time_offset
)
{
    float3 wind_world = buffer_frame.wind;
    float  wind_mag   = length(float2(wind_world.x, wind_world.z));
    float2 wind_dir   = wind_mag > 1e-4f ? float2(wind_world.x, wind_world.z) / wind_mag : float2(0.0f, 1.0f);

    float2 uv = world_position.xz * (1.0f / wind_world_period);
    float4 wf = tex_wind_field.SampleLevel(
        GET_SAMPLER(sampler_bilinear_wrap),
        uv,
        0
    );
    if (time_offset < 0.0f)
    {
        float history_delta = -time_offset;
        float2 flow_uv = uv +
            wind_dir *
            history_delta *
            wind_flow_uv_per_second;
        float2 micro_uv = uv -
            float2(0.31f, -0.27f) *
            history_delta *
            wind_micro_uv_per_second;

        wf.rg = tex_wind_field.SampleLevel(
            GET_SAMPLER(sampler_bilinear_wrap),
            flow_uv,
            0
        ).rg;
        wf.a = tex_wind_field.SampleLevel(
            GET_SAMPLER(sampler_bilinear_wrap),
            micro_uv,
            0
        ).a;
    }
    wf.b = wind_gust(world_position.xz, (float)buffer_frame.time + time_offset);

    // bias the bend direction with the local flow vector so the field is not purely along the macro wind
    float2 dir_xz = wind_dir + wf.rg * 0.55f;
    float  dlen   = length(dir_xz);
    dir_xz        = dlen > 1e-4f ? dir_xz / dlen : wind_dir;

    wind_sample s;
    s.bend_dir_world = float3(dir_xz.x, 0.0f, dir_xz.y);
    // the mean breeze keeps every blade leaning, gusts add on top, calm and gusted grass differing by
    // more than about 3x reads as patches switching on and off rather than as one field of wind
    s.bend_strength = grass_pressure(wf.b);
    s.gust           = wf.b;
    s.micro          = wf.a - 0.5f;
    return s;
}

#ifdef GRASS_INSTANCED
// Adjacent vertex lanes often belong to the same blade. Elect one lane per
// contiguous run, including partially active waves, to fetch its root wind.
// Instance boundaries are explicit: neither vertex ordering nor wave size is assumed.
wind_sample evaluate_grass_instance_wind(float3 root, float time_offset, uint instance_id)
{
    uint lane = WaveGetLaneIndex();
    uint previous_lane = lane > 0u ? lane - 1u : lane;
    uint4 active = WaveActiveBallot(true);
    bool previous_active = (active[previous_lane / 32u] & (1u << (previous_lane % 32u))) != 0u;
    uint previous_instance = WaveReadLaneAt(instance_id, previous_lane);
    uint4 starts = WaveActiveBallot(lane == 0u || !previous_active || previous_instance != instance_id);
    uint word = lane / 32u;
    uint mask = starts[word] & (0xffffffffu >> (31u - lane % 32u));
    while (mask == 0u && word > 0u) mask = starts[--word];
    uint leader = word * 32u + firstbithigh(mask);
    wind_sample sample = (wind_sample)0;
    if (lane == leader) sample = evaluate_wind(root, time_offset);
    sample.bend_dir_world = WaveReadLaneAt(sample.bend_dir_world, leader);
    sample.bend_strength = WaveReadLaneAt(sample.bend_strength, leader);
    sample.gust = WaveReadLaneAt(sample.gust, leader);
    sample.micro = WaveReadLaneAt(sample.micro, leader);
    return sample;
}
#endif

// per-instance phase + natural frequency, derived from world-space base position
// keeps blades from moving in lockstep, deterministic so motion vectors stay correct
float2 wind_instance_phase_freq(float3 instance_pos)
{
    float h = frac(sin(dot(instance_pos, float3(12.9898f, 78.233f, 37.719f))) * 43758.5453f);
    return float2(h * PI2, 2.0f + frac(h * 17.13f) * 1.5f);
}

// Root wind is identical for every vertex in one meshlet. Mesh shaders cache
// both time samples; vertex-pull and shadow paths use the same evaluator.
struct TreeWindState
{
    wind_sample wind;
    float2 phase_freq;
    float3 axis;
    float response;
    float trunk_drive;
};

TreeWindState evaluate_tree_wind(float4x4 transform, float time_offset)
{
    TreeWindState state;
    float3 root = transform[3].xyz;
    float3 up = normalize(transform[1].xyz);
    state.wind = evaluate_wind(root, time_offset);
    state.phase_freq = wind_instance_phase_freq(root);
    state.response = tree_wind_response();
    float3 raw_axis = cross(up, state.wind.bend_dir_world);
    float axis_length_sq = dot(raw_axis, raw_axis);
    state.axis = axis_length_sq > 1e-8f ? raw_axis * rsqrt(axis_length_sq) : normalize(transform[0].xyz);
    float slow_time = ((float)buffer_frame.time + time_offset) * (0.32f + state.phase_freq.y * 0.065f);
    float sway = sin(slow_time + state.phase_freq.x) * 0.55f
               + sin(slow_time * 1.37f + state.phase_freq.x * 2.17f) * 0.30f
               + sin(slow_time * 0.73f + state.phase_freq.x * 0.61f) * 0.15f;
    state.trunk_drive = state.response * (0.9f + 0.6f * sway + 1.5f * state.wind.gust) * DEG_TO_RAD;
    return state;
}

CachedTreeWind pack_tree_wind(TreeWindState current, TreeWindState previous)
{
    CachedTreeWind cached;
    cached.current_axis_drive = float4(current.axis, current.trunk_drive);
    cached.current_phase_gust_micro = float4(current.phase_freq, current.wind.gust, current.wind.micro);
    cached.previous_axis_drive = float4(previous.axis, previous.trunk_drive);
    cached.previous_phase_gust_micro = float4(previous.phase_freq, previous.wind.gust, previous.wind.micro);
    return cached;
}

TreeWindState unpack_tree_wind(float4 axis_drive, float4 phase_gust_micro)
{
    TreeWindState state = (TreeWindState)0;
    state.axis = axis_drive.xyz;
    state.trunk_drive = axis_drive.w;
    state.phase_freq = phase_gust_micro.xy;
    state.wind.gust = phase_gust_micro.z;
    state.wind.micro = phase_gust_micro.w;
    return state;
}

#ifdef CACHE_MESH_TREE_WIND
static TreeWindState mesh_tree_wind_current;
static TreeWindState mesh_tree_wind_previous;
static float4x4 mesh_transform;
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
static float4x4 mesh_transform_previous;
#endif
void cache_mesh_instance(DrawData draw, uint instance_index, uint cache_slot_plus_one)
{
    float4x4 instance = pull_instance_transform(draw.instance_offset, instance_index);
    mesh_transform = mul(instance, draw.transform);
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
    mesh_transform_previous = mul(instance, draw.transform_previous);
#endif
    if ((draw.flags & (1u << 14)) == 0u && (material_parameters[draw.material_index].flags & (1u << 9)) != 0u && tree_wind_response() > 0.0f)
    {
        if (cache_slot_plus_one != 0u)
        {
            CachedTreeWind cached = tree_wind_cache[cache_slot_plus_one - 1u];
            mesh_tree_wind_current = unpack_tree_wind(cached.current_axis_drive, cached.current_phase_gust_micro);
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
            mesh_tree_wind_previous = unpack_tree_wind(cached.previous_axis_drive, cached.previous_phase_gust_micro);
#endif
            return;
        }
        mesh_tree_wind_current = evaluate_tree_wind(mesh_transform, 0.0f);
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
        mesh_tree_wind_previous = evaluate_tree_wind(mesh_transform_previous, -buffer_frame.delta_time);
#endif
    }
}
#endif


// deflection the interaction field holds at a world xz, cars, people and anything else push it
float2 sample_vegetation_interaction(float2 world_xz, float time_offset)
{
    float4 mapping = time_offset < 0.0f ? buffer_frame.vegetation_field_previous : buffer_frame.vegetation_field;
    if (mapping.w < 0.5f)
        return 0.0f;

    float2 uv = (world_xz - mapping.xy) * mapping.z;
    if (any(uv <= 0.0f) || any(uv >= 1.0f))
        return 0.0f;

    if (time_offset < 0.0f)
        return tex_vegetation_interaction_previous.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0).xy;
    return tex_vegetation_interaction.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0).xy;
}

#ifdef GRASS_BEND_PRECOMPUTED
static float2 grass_interaction_precomputed[2];
#endif

// moves a vertex by the field sampled at its rest position, flex is 0 where the plant is rigid
// the stem keeps its length, so a pushed tip also drops, like a pendulum about the root
void apply_vegetation_interaction(float2 rest_xz, float3 root, float3 up, float flex, float time_offset, inout float3 position_world)
{
    if (flex <= 0.0f)
        return;

#ifdef GRASS_BEND_PRECOMPUTED
    float2 push = grass_interaction_precomputed[time_offset < 0.0f ? 1 : 0] * flex;
#else
    float2 push = sample_vegetation_interaction(rest_xz, time_offset) * flex;
#endif
    float push_sq = dot(push, push);
    if (push_sq < 1e-8f)
        return;

    float3 offset = position_world - root;
    float len     = length(offset);
    float limit   = 0.85f * len;
    if (push_sq > limit * limit)
    {
        push    *= limit * rsqrt(push_sq);
        push_sq  = limit * limit;
    }
    float vertical  = saturate(dot(offset, up) / max(len, 1e-4f));
    float drop      = (len - sqrt(max(len * len - push_sq, 0.0f))) * vertical;
    position_world += float3(push.x, 0.0f, push.y) - up * drop;
}

// branches and leaves that stick out flex, the core and trunk stay rigid, and only the part of
// the plant within reach of a body on the ground is touched
float vegetation_flex(float3 rest_offset, float3 up)
{
    float height = dot(rest_offset, up);
    float radius = length(rest_offset - up * height);
    return smoothstep(0.08f, 0.7f, radius) * smoothstep(0.0f, 0.3f, height) * (1.0f - smoothstep(2.4f, 3.6f, height));
}

// the part of the grass and flower bend that every vertex of a blade shares, it depends on the root, the time and
// the wind there, never on the vertex, so the vertex shader evaluates it per vertex and the mesh shader once per blade
struct grass_bend
{
    float3 wind_axis;
    float  wind_angle;        // wind bend per unit of h^1.5, before the slope limit
    float  max_allowed_angle; // keeps the blade above horizontal
    float3 rest_axis;
    float  rest_angle;        // resting arch per unit of h^1.5
    float  rest_scale;        // how far the breeze deepens or relaxes the arch
};

grass_bend grass_bend_compute(bool is_grass_blade, float3 instance_pos, float3 instance_up, float3 blade_forward, float instance_scale, float time_offset, uint instance_id)
{
    float time = (float)buffer_frame.time + time_offset;

    // A loaded flower stem responds to the slow part of the breeze. Evaluate
    // the same continuous sway at both frame times. Reprojecting the current
    // turbulence texture cannot reconstruct the previous petal position.
    if (!is_grass_blade)
    {
        float2 wind = buffer_frame.wind.xz;
        float speed = length(wind);
        float2 direction = speed > 1e-4f ? wind / speed : float2(0.0f, 1.0f);
        float response = 1.0f - exp(-speed * 0.18f);
        float phase = foliage_value_noise(instance_pos.xz * 0.13f) * PI2;
        float sway = sin(time * 1.13f + phase) + 0.45f * sin(time * 0.73f + phase * 1.7f);
        float heading = hash(instance_pos.xz + float2(43.1f, 19.7f)) * PI2;
        float stem = hash(instance_pos.zx + float2(29.3f, 61.7f));
        float3 wind_axis = cross(instance_up, float3(direction.x, 0.0f, direction.y));
        float3 rest_axis = cross(instance_up, float3(cos(heading), 0.0f, sin(heading)));
        grass_bend flower;
        flower.wind_axis = wind_axis * rsqrt(max(dot(wind_axis, wind_axis), 1e-8f));
        flower.wind_angle = response * (12.0f + 2.2f * sway) * DEG_TO_RAD;
        flower.max_allowed_angle = 32.0f * DEG_TO_RAD;
        flower.rest_axis = rest_axis * rsqrt(max(dot(rest_axis, rest_axis), 1e-8f));
        flower.rest_angle = lerp(4.0f, 14.0f, stem) * DEG_TO_RAD;
        flower.rest_scale = 1.0f + 0.04f * response * sin(time * (1.3f + 0.5f * stem) + heading);
        return flower;
    }

#if defined(GRASS_INSTANCED) && !defined(GRASS_BEND_PRECOMPUTED)
    wind_sample ws = evaluate_grass_instance_wind(instance_pos, time_offset, instance_id);
#else
    wind_sample ws = evaluate_wind(instance_pos, time_offset);
#endif

    // retain subtle blade variation without breaking gust coherence
    float2 inst          = wind_instance_phase_freq(instance_pos);
    float  instance_phase = inst.x;
    float  nat_freq       = inst.y;
    float  spring         = sin(
        time * nat_freq +
        instance_phase
    ) * 0.03f;
    float wind_response = grass_wind_response();
    float ambient_wobble = (
        sin(
            time * 0.80f +
            instance_phase
        ) * 1.60f +
        sin(
            time * 0.53f +
            instance_phase * 1.70f
        ) * 0.70f
    ) * DEG_TO_RAD * wind_response;

    // peak bend angle of 55 deg
    float bend_amp     = ws.bend_strength * (1.0f + spring);
    float micro_jitter = ws.micro *
        0.035f *
        ws.bend_strength;
    // blades inside a front flutter against the pressure, the shimmer that sells a passing gust
    float gust_flutter = (
        sin(time * (5.5f + nat_freq * 1.6f) + instance_phase * 3.1f) * 0.7f +
        sin(time * (8.3f + nat_freq * 2.1f) + instance_phase * 5.3f) * 0.3f
    ) * smoothstep(0.15f, 0.6f, ws.gust) * wind_response * (5.0f * DEG_TO_RAD);

    grass_bend bend;
    bend.wind_angle = (
        bend_amp * (55.0f * DEG_TO_RAD) +
        ambient_wobble +
        micro_jitter +
        gust_flutter
    );

    // never let the blade rotate below horizontal
    static const float3 vertical      = float3(0.0f, 1.0f, 0.0f);
    float current_angle_from_vertical = acos(saturate(dot(instance_up, vertical)));
    bend.max_allowed_angle            = max(0.0f, (75.0f * DEG_TO_RAD) - current_angle_from_vertical);

    // rotation axis perpendicular to bend direction in the horizontal plane
    float3 raw_axis       = cross(instance_up, ws.bend_dir_world);
    float  axis_length_sq = dot(raw_axis, raw_axis);
    bend.wind_axis        = axis_length_sq > 0.0001f ? raw_axis * rsqrt(axis_length_sq) : float3(1.0f, 0.0f, 0.0f);

    {
        // Gravity gives every blade a graceful resting arch over its own broad face (midrib),
        // rather than bending sideways edge-on. Taller mature blades arch more than short shoots.
        float height_factor = saturate((instance_scale - 0.35f) / 1.0f);
        float base_arch     = lerp(18.0f, 36.0f, hash(instance_pos.zx + float2(73.1f, 5.9f)));
        float tall_droop    = height_factor * lerp(10.0f, 24.0f, hash(instance_pos.xz * 1.7f + float2(11.3f, 37.9f)));

        // When looking steeply down at grass near the camera's feet, upright blades foreshorten
        // into tiny green dots and expose naked soil. Smoothly open each blade's resting arch
        // outward along its own deterministic face direction so top-down views show full ribbons.
        float3 cam_pos       = time_offset < 0.0f ? buffer_frame.camera_position_previous : buffer_frame.camera_position;
        float3 to_cam        = cam_pos - instance_pos;
        float  cam_dist_3d   = length(to_cam);
        float  up_dot_view   = dot(instance_up, to_cam / max(cam_dist_3d, 1e-4f));
        float  steep_look    = smoothstep(0.35f, 0.92f, up_dot_view);
        float  near_feet     = 1.0f - smoothstep(4.0f, 18.0f, cam_dist_3d);
        float  topdown_splay = steep_look * lerp(14.0f, 40.0f, near_feet);
        bend.rest_angle      = min(base_arch + tall_droop + topdown_splay, 76.0f) * DEG_TO_RAD;

        // Let the resting arch deepen and relax in the breeze. Keep its direction
        // stable, and retain the exact resting pose at zero wind. Shared gusts drive
        // the strength while each blade's phase/frequency keeps the flex from marching
        // in unison. 'time' includes the previous-frame offset for motion vectors.
        float rest_flex = sin(time * (1.3f + nat_freq * 0.2f) + instance_phase) * 0.65f +
                          sin(time * 0.93f + instance_phase * 1.7f) * 0.35f;
        bend.rest_scale = 1.0f + rest_flex * wind_response * (0.10f + 0.14f * ws.gust);

        // Arch broad-side along the blade's own face normal with a tiny deterministic twist,
        // so blades radiate naturally in 360 degrees without ever collapsing edge-on from above.
        float3 rest_direction = blade_forward - instance_up * dot(blade_forward, instance_up);
        float  dir_len_sq     = dot(rest_direction, rest_direction);
        if (dir_len_sq > 1e-6f)
        {
            rest_direction *= rsqrt(dir_len_sq);
            float  twist     = (hash(instance_pos.xz + float2(17.3f, 91.7f)) - 0.5f) * (24.0f * DEG_TO_RAD);
            float3 side      = cross(instance_up, rest_direction);
            rest_direction   = normalize(rest_direction * cos(twist) + side * sin(twist));
        }
        else
        {
            float rest_heading = hash(instance_pos.xz + float2(17.3f, 91.7f)) * PI2;
            rest_direction     = float3(cos(rest_heading), 0.0f, sin(rest_heading));
        }
        float3 rest_axis = cross(instance_up, rest_direction);
        bend.rest_axis   = rest_axis * rsqrt(max(dot(rest_axis, rest_axis), 1e-8f));
    }

    return bend;
}

struct GrassBladeProfile
{
    float near_width;
    float width_comp;
    float width_var;
    float oat_width;
    float dist_widen;
    float topdown_widen;
    float height;
    float tint;
    float distance;
};

#if defined(GRASS_BEND_PRECOMPUTED)
// the current and the previous frame bend of the blade a mesh shader thread is building, set before every vertex
static grass_bend grass_bend_precomputed[2];
static GrassBladeProfile grass_profile_precomputed;
#endif

float3 grass_root_pressure(Surface surface, float3 instance_pos, float time_offset)
{
    float3 grass_press = 0.0f;
#ifdef GRASS_INSTANCED
    if (surface.is_grass_blade() || surface.is_flower())
    {
        float4 mapping = time_offset < 0.0f ? pass_float4(pass_grass_draw::tracks_previous) : pass_float4(pass_grass_draw::tracks);
        float2 uv = (instance_pos.xz - mapping.xy) * mapping.z;
        if (mapping.w > 0.5f && all(uv > 0.0f) && all(uv < 1.0f))
        {
            float4 pressed;
            if (time_offset < 0.0f)
                pressed = tex2.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0);
            else
                pressed = tex.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0);
            // Premultiplied height stays correct when filtering against empty texels.
            float height_weight = pressed.z > 0.0001f ?
                1.0f - smoothstep(0.25f, 0.65f, abs(pressed.w / pressed.z - instance_pos.y)) : 0.0f;
            grass_press = pressed.xyz * height_weight;
        }
    }
#endif

    // a blade in a tire rut stays whole and lies over, the tire pressed it into the floor of the rut
    if (surface.is_grass_blade() || surface.is_flower())
    {
        float rut_press = saturate(-terrain_deformation_offset(instance_pos.xz) / 0.01f);
        if (rut_press > grass_press.z)
        {
            // along the track when no tire direction was recorded, which is across the slope of the rut wall,
            // on the flat floor each blade falls its own way
            float2 direction = grass_press.xy;
            if (dot(direction, direction) < 1e-6f)
            {
                float2 gradient = terrain_deformation_gradient(instance_pos.xz);
                float heading   = hash(instance_pos.xz + float2(41.7f, 13.3f)) * PI2;
                direction       = dot(gradient, gradient) > 0.01f ? float2(-gradient.y, gradient.x) : float2(cos(heading), sin(heading));
            }
            grass_press = float3(direction, rut_press);
        }
    }
    return grass_press;
}

float grass_camera_bias(float3 instance_pos, float3 instance_up, float3 blade_normal, float press, float time_offset)
{
    const float camera_bias_strength = 0.9f;

    float3 camera_position = time_offset < 0.0f ?
        buffer_frame.camera_position_previous :
        buffer_frame.camera_position;
    float3 to_camera = camera_position - instance_pos;
    float3 view_planar = to_camera - instance_up * dot(to_camera, instance_up);
    float view_length_sq = dot(view_planar, view_planar);
    view_planar *= rsqrt(max(view_length_sq, 1e-8f));

    blade_normal -= instance_up * dot(blade_normal, instance_up);
    blade_normal *= rsqrt(max(dot(blade_normal, blade_normal), 1e-8f));

    float facing_cos = clamp(dot(blade_normal, view_planar), -1.0f, 1.0f);
    float facing_sin = dot(cross(blade_normal, view_planar), instance_up);
    // bias = 0.45 * sin(2 * view_angle), bounded to about 26 degrees. Keeping
    // the signed cosine makes both faces agree, with no flip at the blade edge.
    // A 45-degree view stays about 19 degrees off broadside; a 90-degree view
    // still sees the edge. Fade near overhead where the viewing azimuth vanishes.
    float overhead_fade = saturate(view_length_sq / max(dot(to_camera, to_camera) * 0.04f, 1e-8f));
    return camera_bias_strength * facing_sin * facing_cos * overhead_fade * (1.0f - press);
}

#if defined(GRASS_BEND_PRECOMPUTED)
static float4 grass_root_precomputed[2]; // pressure.xyz and camera bias angle
#endif

// Keep the lower two thirds of a tree aligned with its rest-pose ray tracing
// geometry. Short shrubs still flex from ground level. Use the same pivot in
// meshlet culling, shadow maps, visibility reconstruction and motion vectors.
float tree_wind_pivot(float tree_height)
{
    return tree_height * (2.0f / 3.0f) * smoothstep(1.0f, 2.0f, tree_height);
}

float tree_wind_flex(float height, float pivot, float tree_height)
{
    return smoothstep(pivot, max(0.4f, tree_height), height);
}

// The raster and visibility paths must reconstruct the same tree silhouette, including
// contact with the interaction field when the wind is still.
void sway_tree(bool foliage, float4x4 transform, bool previous, float time_offset,
    inout float3 position_world, inout float3 normal_world, inout float3 tangent_world)
{
    float3 instance_up   = normalize(transform[1].xyz);
    float3 instance_pos  = transform[3].xyz;
    float3 position_rest = position_world;
    float3 offset        = position_rest - instance_pos;
    float  height        = max(0.0f, dot(offset, instance_up));
    float  tree_height   = _draw.wind_height * length(transform[1].xyz);
    float  pivot         = tree_wind_pivot(tree_height);
    float  flex          = tree_wind_flex(height, pivot, tree_height);
    if (!foliage && height <= pivot && pivot > 0.0f)
    {
        return;
    }
    float  response      = tree_wind_response();
    if (response > 0.0f)
    {
        float time = (float)buffer_frame.time + time_offset;
        // All submeshes share the root sample and physical height: bark and foliage
        // must agree even when their material bounds differ. No per-vertex gusts.
#ifdef CACHE_MESH_TREE_WIND
        TreeWindState state;
        if (previous) state = mesh_tree_wind_previous;
        else state = mesh_tree_wind_current;
#else
        TreeWindState state = evaluate_tree_wind(transform, time_offset);
#endif
        wind_sample ws = state.wind;
        float2 inst = state.phase_freq;
        float3 axis = state.axis;
        MaterialParameters plant = GetMaterial();
        if (plant.has_stem_wind())
        {
            // A tuft contains many roots. Bend only the vertical part of each
            // offset so the outer blades stay planted. Taller stems are stiffer.
            float length_m = max(plant.local_height * length(transform[1].xyz), 0.001f);
            float h = saturate(height / length_m);
            float stiffness = smoothstep(0.32f, 2.25f, length_m);
            float flex = lerp(sqrt(h), h * sqrt(h), stiffness);
            float flutter = sin(time * (5.5f + inst.y * 1.6f) + inst.x) * ws.gust;
            float angle = grass_pressure(ws.gust) * (1.0f + 0.09f * flutter)
                        * lerp(65.0f, 23.0f, stiffness) * DEG_TO_RAD * flex;
            float3x3 bend = rotation_matrix(axis, angle);
            position_world += (mul(bend, instance_up) - instance_up) * height;
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
            normal_world = normalize(mul(bend, normal_world));
            tangent_world = normalize(mul(bend, tangent_world));
#endif
            apply_vegetation_interaction(position_rest.xz, instance_pos, instance_up, h * flex, time_offset, position_world);
            return;
        }
        // Two bends about the pivot: a slow sway that grows with height and a
        // faster shake that fades with height, so shrubs and saplings visibly move
        // while tall trunks only pick up a little of it.
        float slow_weight = height / (height + 5.0f);
        float fast_weight = 1.0f / (1.0f + height * 0.4f);
        float fast_wave = sin(time * (3.2f + inst.y * 0.21f) + inst.x) * 0.6f
                        + sin(time * (5.3f + inst.y * 0.17f) + inst.x * 1.7f) * 0.4f;
        float fast_drive = response * (0.6f + 1.2f * ws.gust) * fast_wave * 4.0f * DEG_TO_RAD;
        float trunk_angle = (state.trunk_drive * slow_weight + fast_drive * fast_weight) * flex;
        float3x3 trunk_rotation = rotation_matrix(axis, trunk_angle);

        // Smooth spatial branch modes avoid hard sectors or random per-vertex
        // phases, which tear leaf cards. Outer branches flex more than the core.
        float3 radial = offset - instance_up * dot(offset, instance_up);
        float radius = length(radial);
        float branch_weight = smoothstep(0.1f, 2.0f, radius);
        float branch_phase = inst.x + dot(offset, float3(0.37f, 0.19f, 0.29f));
        float branch_wave = sin(time * (1.15f + inst.y * 0.14f) + branch_phase) * 0.65f
                          + sin(time * (1.83f + inst.y * 0.11f) + branch_phase * 0.83f) * 0.35f;
        float branch_angle = response * branch_weight * flex
                           * (1.2f + 2.5f * ws.gust + branch_wave * 1.2f)
                           * DEG_TO_RAD;
        float3 branch_pivot = instance_up * (height - pivot);

        if (foliage)
        {
            // Centimetre-scale detail, never the old wind-independent canopy bob.
            // Fade high frequencies continuously with distance to avoid shimmer.
            // Use the corresponding camera for the motion-vector evaluation.
            float3 camera = time_offset < 0.0f ? buffer_frame.camera_position_previous : buffer_frame.camera_position;
            float detail = 1.0f - smoothstep(25.0f, 90.0f, length(camera - instance_pos));
            float flutter = sin(time * 8.3f + branch_phase * 2.0f)
                          * sin(time * 3.7f + branch_phase);
            float flutter_angle = response * branch_weight * detail * smoothstep(0.0f, 0.4f, height)
                                * (0.35f + ws.gust * 0.65f)
                                * (flutter + ws.micro * 0.3f) * 0.045f / max(radius, 1.0f);
            branch_angle += flutter_angle;
        }

        // The trunk, branch and leaf all rotate about the same axis. Their
        // angles add; only the trunk acts on the branch pivot itself.
        float3x3 combined = rotation_matrix(axis, trunk_angle + branch_angle);
        position_world += (mul(trunk_rotation, branch_pivot) - branch_pivot) + (mul(combined, radial) - radial);
        normal_world = normalize(mul(combined, normal_world));
        tangent_world = normalize(mul(combined, tangent_world));
    }

    apply_vegetation_interaction(position_rest.xz, instance_pos, instance_up,
        vegetation_flex(position_rest - instance_pos, instance_up), time_offset, position_world);
}

void apply_tree_wind(bool foliage, float4x4 transform, bool previous, float time_offset,
    inout float3 position_world, inout float3 normal_world, inout float3 tangent_world)
{
    sway_tree(foliage, transform, previous, time_offset, position_world, normal_world, tangent_world);
    bend_around_buildings(position_world);
}

// Cantilever bend shared by blades and flowering stems. Pressure progressively
// replaces wind and the resting arch with the direction of the tire track.
float3x3 stem_rotation(grass_bend bend, float3 up, float3 press, float h, float taper, float rest)
{
    float wind = clamp(bend.wind_angle * taper, -bend.max_allowed_angle, bend.max_allowed_angle);
    float3 rotation = bend.wind_axis * wind + bend.rest_axis * (bend.rest_angle * rest * bend.rest_scale);
    float theta = length(rotation);
    float3 axis = theta > 1e-6f ? rotation / theta : up;
    theta = min(theta, bend.max_allowed_angle);
    if (press.z > 0.0001f)
    {
        float3 direction = float3(press.x, 0.0f, press.y);
        direction -= up * dot(direction, up);
        float3 press_axis = cross(up, direction);
        press_axis *= rsqrt(max(dot(press_axis, press_axis), 1e-6f));
        float press_angle = (86.0f * DEG_TO_RAD) * pow(h, 0.35f);
        rotation = axis * theta * (1.0f - press.z) + press_axis * press_angle * press.z;
        theta = length(rotation);
        axis = theta > 1e-6f ? rotation / theta : up;
    }
    return rotation_matrix(axis, theta);
}

float3 flower_stem(float3 stem, float3 root, float3 up, float h, float time_offset, Surface surface, out float3x3 rot)
{
    grass_bend bend = grass_bend_compute(false, root, up, 0.0f, 1.0f, time_offset, 0u);
    float taper = h * sqrt(h);
    rot = stem_rotation(bend, up, grass_root_pressure(surface, root, time_offset), h, taper, h);
    float3 bent = mul(rot, stem);
    apply_vegetation_interaction(root.xz, 0.0f, up, taper, time_offset, bent);
    return bent;
}

struct vertex_processing
{
    static void process_world_space(Surface surface, inout float3 position_world, inout gbuffer_vertex vertex, float4x4 transform, uint instance_id, float time_offset)
    {
        float3 instance_up   = normalize(transform[1].xyz);
        float3 instance_pos  = float3(transform[3].x, transform[3].y, transform[3].z);

#if defined(GRASS_BEND_PRECOMPUTED)
        float3 grass_press = grass_root_precomputed[time_offset < 0.0f ? 1 : 0].xyz;
#else
        float3 grass_press = grass_root_pressure(surface, instance_pos, time_offset);
#endif

        // pools and fountains, the waves of the sea that fit between their walls
        if (surface.is_water() && GetMaterial().is_water_body())
        {
            position_world.y += water_body_height(position_world.xz, instance_pos.y, GetMaterial(), time_offset < 0.0f);
            return;
        }

        // fft ocean, displace the camera-centered clipmap by the summed cascade displacement
        if (surface.is_water() && !surface.is_river() && !surface.is_pool() && buffer_frame.ocean_enabled > 0.5f)
        {
            float2 world_xz = position_world.xz;
            float depth     = get_ocean_water_depth(world_xz);
            float3 disp     = 0.0f;
            uint cascades   = buffer_frame.ocean_cascade_count;

            // Match generate_ocean_clipmap: 128 cells from centre to edge on
            // the first two levels, 96 on the transition ring, then 64.
            // Filter continuously across the joins so shared vertices agree.
            float2 to_camera = world_xz - (time_offset < 0.0f ? buffer_frame.camera_position_previous.xz : buffer_frame.camera_position.xz);
            float radius     = max(abs(to_camera.x), abs(to_camera.y));
            float cell       = max(0.125f, radius * lerp(1.0f / 96.0f, 1.0f / 48.0f, smoothstep(32.0f, 64.0f, radius)));
            [loop] for (uint c = 0; c < cascades; ++c)
            {
                float L     = buffer_frame.ocean_cascade_length[c];
                float scale = ocean_cascade_depth_scale(depth, L) * (1.0f - smoothstep(L / 32.0f, L / 12.0f, cell));
                if (scale <= 1e-4f)
                {
                    continue;
                }
                float2 uv = world_xz / L;
                float3 displacement;
                if (time_offset < 0.0f)
                {
                    displacement = tex_ocean_displacement_previous.SampleLevel(
                        GET_SAMPLER(sampler_bilinear_wrap),
                        float3(uv, (float)c),
                        0.0f
                    ).xyz;
                }
                else
                {
                    displacement = tex_ocean_displacement.SampleLevel(
                        GET_SAMPLER(sampler_bilinear_wrap),
                        float3(uv, (float)c),
                        0.0f
                    ).xyz;
                }
                disp += displacement * scale;
            }

            // attenuate open ocean swell on elevated water surfaces
            float above = position_world.y - buffer_frame.ocean_sea_level;
            disp *= lerp(1.0f, 0.22f, saturate(above / 1.5f));

            // breaking surf and the swash sheet on the sand, the open sea only
            float floor_y = -100000.0f;
            if (above < 0.5f)
            {
                OceanShore shore = ocean_shore_evaluate(world_xz, ocean_shore_time(time_offset < 0.0f ? -buffer_frame.delta_time : 0.0f), cell);
                disp   += shore.displacement;
                floor_y = shore.floor_y;

                // bow waves, splashes, and wakes of bodies moving through the sea; sampled at the displaced xz so
                // vertex relief and pixel normals align 1:1, with cell-width filtering on outer clipmap rings
                bool previous  = time_offset < 0.0f;
                float4 wake_map = previous ? buffer_frame.ocean_wake_previous : buffer_frame.ocean_wake;
                if (wake_map.w >= 0.5f && cell < 4.0f)
                {
                    float2 wake_xz = world_xz + disp.xz;
                    float wake     = sample_ocean_wake_fast(wake_xz, previous).x;
                    if (cell > 0.35f)
                    {
                        float tap = cell * 0.65f;
                        wake      = wake * 0.5f;
                        wake     += sample_ocean_wake_fast(wake_xz + float2(tap, 0.0f), previous).x * 0.125f;
                        wake     += sample_ocean_wake_fast(wake_xz - float2(tap, 0.0f), previous).x * 0.125f;
                        wake     += sample_ocean_wake_fast(wake_xz + float2(0.0f, tap), previous).x * 0.125f;
                        wake     += sample_ocean_wake_fast(wake_xz - float2(0.0f, tap), previous).x * 0.125f;
                    }
                    disp.y += wake;
                }
            }

            position_world   += disp;
            // Depress the displaced surface inside the moving hull. The
            // pixel cut handles triangles spanning the gunwale at coarse LOD.
            [loop] for (uint h = 0; h < buffer_frame.ocean_hull_count; ++h)
            {
                float4x4 hull = time_offset < 0.0f ? buffer_frame.ocean_hull_previous[h] : buffer_frame.ocean_hull[h];
                float3 local = mul(float4(position_world, 1.0f), hull).xyz;
                float up = hull[1][1];
                if (up > 0.01f && local.y > -0.35f && local.y < 4.0f)
                {
                    float inside = 1.0f - smoothstep(-0.28f, 0.015f, ocean_hull_clearance(local));
                    position_world.y -= inside * (local.y + 0.35f) / up;
                }
            }
            position_world.y  = max(position_world.y, floor_y);
            return;
        }

        // Broadside attraction: follow small view changes, then smoothly release toward
        // edge-on at wider angles. The root supplies one rotation for the entire blade.
        if (surface.is_grass_blade())
        {
#if defined(GRASS_BEND_PRECOMPUTED)
            float bias_angle = grass_root_precomputed[time_offset < 0.0f ? 1 : 0].w;
#else
            float bias_angle = grass_camera_bias(instance_pos, instance_up, transform[2].xyz, grass_press.z, time_offset);
#endif
            float3x3 bias_rot = rotation_matrix(instance_up, bias_angle);

            float3 offset  = position_world - instance_pos;
            position_world = instance_pos + mul(bias_rot, offset);
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
            vertex.normal  = normalize(mul(bias_rot, vertex.normal));
            vertex.tangent = normalize(mul(bias_rot, vertex.tangent));
#endif
        }

        if (surface.is_grass_blade())
        {
            // the blade shares everything but its height, a mesh shader computes that once per blade, see grass_mesh.hlsl
#if defined(GRASS_BEND_PRECOMPUTED)
            grass_bend bend = grass_bend_precomputed[time_offset < 0.0f ? 1 : 0];
#else
            grass_bend bend = grass_bend_compute(true, instance_pos, instance_up, transform[2].xyz, length(transform[1].xyz), time_offset, instance_id);
#endif

            float h = saturate(vertex.uv_misc.z);
            float h_cantilever = h * sqrt(h);
            float3x3 rot = stem_rotation(bend, instance_up, grass_press, h, h_cantilever, lerp(h, h_cantilever, 0.35f));
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
            vertex.normal   = normalize(mul(rot, vertex.normal));
            vertex.tangent  = normalize(mul(rot, vertex.tangent));
#endif
            float3 offset = position_world - instance_pos;
            position_world = instance_pos + mul(rot, offset);
#if defined(GRASS_INSTANCED)
            float4 body = pass_float4(pass_grass_draw::body);
            if (body.x > 0.5f)
            {
                MaterialParameters grass_material = GetMaterial();
                float blade_reach = grass_material.local_height * length(transform[1].xyz)
                    + grass_material.local_width * length(transform[0].xyz);
                float2 body_offset = instance_pos.xz - body.yz;
                float contact_radius = body.w + blade_reach + 0.04f;
                if (dot(body_offset, body_offset) <= contact_radius * contact_radius)
                {
                    bend_grass_around_body(grass_body_load(time_offset < 0.0f ? 1 : 0), instance_pos, blade_reach,
                        position_world, vertex.normal, vertex.tangent);
                }
            }
#endif
            // a blade is one point of the field, the whole blade leans from its root
            apply_vegetation_interaction(instance_pos.xz, instance_pos, instance_up, h_cantilever, time_offset, position_world);
        }
        else if (surface.has_wind_animation())
        {
            apply_tree_wind(surface.is_foliage() || surface.has_texture_alpha_mask(), transform, time_offset < 0.0f, time_offset,
                position_world, vertex.normal, vertex.tangent);
        }

#if defined(GRASS_INSTANCED)
        // Bending keeps most blades off the body. One that still ends up inside, or is rooted there, folds back into
        // its root under the floor. Flowers never bend around the car, so they rely on this alone.
        if (near_car_cabin(position_world, 0.0f) && pass_float4(pass_grass_draw::body).x > 0.5f)
        {
            if (car_cabin_contains(position_world, 0.01f) || car_cabin_contains(instance_pos, 0.01f))
                position_world = instance_pos - float3(0.0f, 0.05f, 0.0f);
        }
#endif
    }
};

// foliage impostors, the frame math must match geometry_processing::impostor_frame_direction/basis on the cpu
static const uint draw_flag_impostor = 1u << 14;

float3 impostor_frame_direction(uint2 frame, uint frames)
{
    // specialized variants fold frames to 0, tint rejects a constant division by zero
    float2 o = (float2(frame) + 0.5f) / (float)max(frames, 1u) * 2.0f - 1.0f;
    float px = (o.x + o.y) * 0.5f;
    float pz = (o.x - o.y) * 0.5f;
    return normalize(float3(px, 1.0f - abs(px) - abs(pz), pz));
}

void impostor_frame_basis(float3 direction, out float3 right, out float3 up)
{
    float3 reference = direction.y > 0.999f ? float3(0.0f, 0.0f, 1.0f) : float3(0.0f, 1.0f, 0.0f);
    right            = normalize(cross(reference, direction));
    up               = cross(direction, right);
}

// a whole island of trees would otherwise reach the 2 px contribution cull as millions of specks, so
// nearest baked frame for a mesh local view direction, views from below reuse the horizon ring
uint2 impostor_nearest_frame(float3 view_local, uint frames)
{
    view_local.y = max(view_local.y, 0.0f);
    float s      = max(abs(view_local.x) + view_local.y + abs(view_local.z), 1e-6f);
    float2 p     = view_local.xz / s;
    float2 o     = float2(p.x + p.y, p.x - p.y);
    float2 f     = (o * 0.5f + 0.5f) * (float)frames - 0.5f;
    return (uint2)clamp(round(f), 0.0f, (float)(frames - 1));
}

// Per-frame conservative [0, 1] UV bounding box (u0, v0, u1, v1) at the start of the atlas.
float4 impostor_frame_bounds(DrawData draw, uint2 frame, uint frames)
{
    uint bounds_idx = draw.impostor_texel_offset + frame.y * frames + frame.x;
    uint packed     = meshlet_vertices[bounds_idx];
    return float4(
        (float)(packed & 0xFFu),
        (float)((packed >> 8u) & 0xFFu),
        (float)((packed >> 16u) & 0xFFu),
        (float)(packed >> 24u)
    ) * (1.0f / 255.0f);
}

// The CPU packs each nonempty tile once and points empty tiles to a shared zero block.
static const uint impostor_tile_size = 4u;
uint impostor_frame_table(uint2 frame, uint frames, uint resolution)
{
    uint tiles = resolution / impostor_tile_size;
    return _draw.impostor_texel_offset + frames * frames + (frame.y * frames + frame.x) * tiles * tiles;
}

uint impostor_texel_address(uint table, uint2 coord, uint resolution, uint layers)
{
    uint2 tile = coord / impostor_tile_size;
    uint2 local = coord % impostor_tile_size;
    uint offset = meshlet_vertices[table + tile.y * (resolution / impostor_tile_size) + tile.x];
    return _draw.impostor_texel_offset + offset + (local.y * impostor_tile_size + local.x) * layers * 2u;
}

// The instance culler submits both representations in this band. Both draws
// evaluate the same root distance, even for submeshes with different bounds.
static const float STREAM_LOD_BEGIN = 0.80f;
float stream_lod_coverage(float split, float3 root)
{
    float f = 1.0f - smoothstep(STREAM_LOD_BEGIN, 1.0f, distance(root, buffer_frame.camera_position) / abs(split));
    // Regular prepass vertices use 2. Negative values encode the far draw
    // and its complementary threshold without another interpolator.
    return split < 0.0f ? -1.0f - f : (f >= 1.0f ? 2.0f : f);
}

static const float TREE_IMPOSTOR_FADE_BAND = 1.65f;

// Returns t in [0, 1]: 0 = 100% impostor, 1 = 100% 3D geometry, (0, 1) = dithered crossfade band.
float compute_tree_impostor_fade(float3 center_local, float radius_local, float diameter_pixels, float4x4 world_xform)
{
    if (diameter_pixels <= 0.0f)
        return 1.0f;
    float3 center  = mul(float4(center_local, 1.0f), world_xform).xyz;
    float3 basis_x = world_xform[0].xyz;
    float3 basis_y = world_xform[1].xyz;
    float3 basis_z = world_xform[2].xyz;
    float  scale   = sqrt(max(dot(basis_x, basis_x), max(dot(basis_y, basis_y), dot(basis_z, basis_z))));
    float  radius  = radius_local * scale;
    float  w       = mul(float4(center, 1.0f), buffer_frame.view_projection).w;
    float  nearest = w - radius * abs(buffer_frame.projection[2][3]);
    if (nearest <= 0.0f)
        return 1.0f;
    float geometry_res_y = max(get_render_resolution_active().y, buffer_frame.resolution_output.y);
    float diameter_px    = (radius * abs(buffer_frame.projection[1][1]) * geometry_res_y) / nearest;
    float fade_high   = diameter_pixels * TREE_IMPOSTOR_FADE_BAND;
    return saturate((diameter_px - diameter_pixels) / max(fade_high - diameter_pixels, 1e-4f));
}

bool impostor_alpha_test(float2 uv_frames, MaterialTexture2D albedo_texture, float alpha_threshold)
{
    uint frames        = _draw.impostor_layout & 0xFFu;
    uint resolution    = (_draw.impostor_layout >> 8) & 0xFFFFu;
    uint layers        = (_draw.impostor_layout >> 24) & 0x7Fu;
    bool baked_rgba    = (_draw.impostor_layout & 0x80000000u) != 0u;
    uint2 frame        = min((uint2)floor(uv_frames), frames - 1u);
    float2 uv_in_frame = frac(uv_frames);
    uint frame_table   = impostor_frame_table(frame, frames, resolution);

    if (baked_rgba)
    {
        float2 texel_coords    = uv_in_frame * (float)resolution;
        float  texel_footprint = max(length(ddx(texel_coords)), length(ddy(texel_coords)));
        if (texel_footprint >= 1.0f)
        {
            uint2 coord = min((uint2)texel_coords, resolution - 1u);
            uint  addr  = impostor_texel_address(frame_table, coord, resolution, 1u);
            return (meshlet_vertices[addr + 1u] & (1u << 31)) != 0u;
        }

        float2 fpos   = texel_coords - 0.5f;
        int2   t0     = (int2)floor(fpos);
        float2 frac_t = frac(fpos);
        float  cov    = 0.0f;
        [unroll]
        for (int dy = 0; dy <= 1; dy++)
        {
            [unroll]
            for (int dx = 0; dx <= 1; dx++)
            {
                int2 coord  = clamp(t0 + int2(dx, dy), int2(0, 0), int2((int)resolution - 1, (int)resolution - 1));
                uint addr   = impostor_texel_address(frame_table, (uint2)coord, resolution, 1u);
                float valid = (meshlet_vertices[addr + 1u] & (1u << 31)) != 0u ? 1.0f : 0.0f;
                float w     = (dx == 0 ? (1.0f - frac_t.x) : frac_t.x) * (dy == 0 ? (1.0f - frac_t.y) : frac_t.y);
                cov        += valid * w;
            }
        }
        return cov >= 0.5f;
    }

    uint2 texel = min((uint2)(uv_in_frame * (float)resolution), resolution - 1u);
    uint base   = impostor_texel_address(frame_table, texel, resolution, layers);

    uint width, height, mip_count;
    albedo_texture.GetDimensions(0, width, height, mip_count);
    float mip = max(log2((float)max(width, 1u)) - log2((float)max(resolution, 1u)) - 1.0f, 0.0f);

    for (uint layer = 0; layer < layers; layer++)
    {
        uint geometry = meshlet_vertices[base + layer * 2u + 1u];
        if ((geometry & (1u << 31)) == 0u)
        {
            break;
        }

        uint packed_uv  = meshlet_vertices[base + layer * 2u];
        float2 source   = float2(packed_uv & 0xFFFFu, packed_uv >> 16) * (1.0f / 65535.0f);
        float2 layer_uv = _draw.impostor_uv_min + source * _draw.impostor_uv_scale;
        float a         = albedo_texture.SampleLevel(samplers[sampler_bilinear_wrap], layer_uv, mip).a;
        if (a > alpha_threshold)
        {
            return true;
        }
    }
    return false;
}

#ifdef VISIBILITY_RESOLVE
static float2 vis_duv_dx;
static float2 vis_duv_dy;
#endif

// uv holds frame + position inside the frame; performs depth-guided view parallax and validity-aware
// 2x2 bilinear filtering on baked_rgba impostors, unpacking rgb, volumetric cavity ao, micro-normal, and depth_z
bool impostor_resolve(
    float2 uv_frames,
    float3 view_dir_frame,
    MaterialTexture2D albedo_texture,
    float alpha_threshold,
    out float4 albedo_sample,
    out float3 normal_frame,
    out bool is_bark,
    out float cavity_ao,
    out float depth_z,
    out float2 resolved_uv_frames
)
{
    uint frames        = _draw.impostor_layout & 0xFFu;
    uint resolution    = (_draw.impostor_layout >> 8) & 0xFFFFu;
    uint layers        = (_draw.impostor_layout >> 24) & 0x7Fu;
    bool baked_rgba    = (_draw.impostor_layout & 0x80000000u) != 0u;
    uint2 frame        = min((uint2)floor(uv_frames), frames - 1u);
    float2 uv_in_frame = frac(uv_frames);
    uint frame_table   = impostor_frame_table(frame, frames, resolution);

    albedo_sample      = float4(1.0f, 1.0f, 1.0f, 1.0f);
    normal_frame       = float3(0.0f, 0.0f, 1.0f);
    is_bark            = false;
    cavity_ao          = 1.0f;
    depth_z            = 0.0f;
    resolved_uv_frames = uv_frames;

    if (baked_rgba)
    {
        // Compute screen-space texel footprint before branching on validity so derivatives remain well-defined.
        float2 texel_coords = uv_in_frame * (float)resolution;
#ifdef VISIBILITY_RESOLVE
        float texel_footprint = max(length(vis_duv_dx * (float)resolution), length(vis_duv_dy * (float)resolution));
#else
        float texel_footprint = max(length(ddx(texel_coords)), length(ddy(texel_coords)));
#endif

        uint2 center_texel = min((uint2)texel_coords, resolution - 1u);
        uint center_addr   = impostor_texel_address(frame_table, center_texel, resolution, 1u);
        uint center_geom   = meshlet_vertices[center_addr + 1u];
        bool center_valid  = (center_geom & (1u << 31)) != 0u;

        // depth-guided view parallax shifts protruding leaf clusters relative to inner boughs as the camera moves
        float center_z     = (float)((center_geom >> 16) & 0x3FFFu) * (2.0f / 16383.0f) - 1.0f;
        uint  resolved_addr = center_addr;
        uint  resolved_geom = center_geom;
        float resolved_z    = center_z;
        if (center_valid && texel_footprint < 1.5f)
        {
            float2 parallax_uv = saturate(uv_in_frame - view_dir_frame.xy * (center_z * 0.35f));
            uint2 p_texel      = min((uint2)(parallax_uv * (float)resolution), resolution - 1u);
            uint  p_addr       = impostor_texel_address(frame_table, p_texel, resolution, 1u);
            uint  p_geom       = meshlet_vertices[p_addr + 1u];
            if ((p_geom & (1u << 31)) != 0u)
            {
                uv_in_frame        = parallax_uv;
                resolved_uv_frames = float2(frame) + uv_in_frame;
                resolved_addr      = p_addr;
                resolved_geom      = p_geom;
                resolved_z         = (float)((p_geom >> 16) & 0x3FFFu) * (2.0f / 16383.0f) - 1.0f;
            }
        }

        // Distant impostors where >= 1 baked texel maps into a single screen pixel get zero visual gain from a
        // 4-tap scattered buffer filter; unpack the resolved texel directly to cut global memory traffic by 4-5x.
        if (!center_valid || texel_footprint < 1.0f)
        {
            // validity-aware 2x2 bilinear filter eliminates blocky 128px texel stepping without bleeding empty borders
            float2 fpos = uv_in_frame * (float)resolution - 0.5f;
            int2   t0   = (int2)floor(fpos);
            float2 frac_t = frac(fpos);

            float3 rgb_sum    = 0.0f;
            float3 norm_sum   = 0.0f;
            float  ao_sum     = 0.0f;
            float  z_sum      = 0.0f;
            float  bark_sum   = 0.0f;
            float  weight_sum = 0.0f;

            [unroll]
            for (int dy = 0; dy <= 1; dy++)
            {
                [unroll]
                for (int dx = 0; dx <= 1; dx++)
                {
                    int2 coord = clamp(t0 + int2(dx, dy), int2(0, 0), int2((int)resolution - 1, (int)resolution - 1));
                    uint addr  = impostor_texel_address(frame_table, (uint2)coord, resolution, 1u);
                    uint geom  = meshlet_vertices[addr + 1u];
                    if ((geom & (1u << 31)) == 0u)
                    {
                        continue;
                    }

                    float w = (dx == 0 ? (1.0f - frac_t.x) : frac_t.x) * (dy == 0 ? (1.0f - frac_t.y) : frac_t.y);
                    uint packed0 = meshlet_vertices[addr];
                    float3 sample_rgb = float3(
                        (packed0 & 0xFFu) * (1.0f / 255.0f),
                        ((packed0 >> 8) & 0xFFu) * (1.0f / 255.0f),
                        ((packed0 >> 16) & 0xFFu) * (1.0f / 255.0f)
                    );
                    float sample_ao = ((packed0 >> 24) & 0xFFu) * (1.0f / 255.0f);
                    float2 o        = float2(geom & 0xFFu, (geom >> 8) & 0xFFu) * (2.0f / 255.0f) - 1.0f;
                    float3 sample_n = normalize(float3(o, max(1.0f - abs(o.x) - abs(o.y), 0.0f)));
                    float  sample_z = (float)((geom >> 16) & 0x3FFFu) * (2.0f / 16383.0f) - 1.0f;

                    rgb_sum    += sample_rgb * w;
                    norm_sum   += sample_n * w;
                    ao_sum     += sample_ao * w;
                    z_sum      += sample_z * w;
                    bark_sum   += ((geom & (1u << 30)) != 0u ? 1.0f : 0.0f) * w;
                    weight_sum += w;
                }
            }

            if (weight_sum > 1e-5f)
            {
                float inv_w   = 1.0f / weight_sum;
                albedo_sample = float4(rgb_sum * inv_w, 1.0f);
                normal_frame  = normalize(norm_sum);
                cavity_ao     = ao_sum * inv_w;
                depth_z       = z_sum * inv_w;
                is_bark       = (bark_sum * inv_w) > 0.5f;
                return true;
            }
        }

        if (!center_valid)
        {
            return false;
        }

        uint packed_rgba = meshlet_vertices[resolved_addr];
        albedo_sample = float4(
            (packed_rgba & 0xFFu) * (1.0f / 255.0f),
            ((packed_rgba >> 8) & 0xFFu) * (1.0f / 255.0f),
            ((packed_rgba >> 16) & 0xFFu) * (1.0f / 255.0f),
            1.0f
        );
        cavity_ao    = ((packed_rgba >> 24) & 0xFFu) * (1.0f / 255.0f);
        float2 o     = float2(resolved_geom & 0xFFu, (resolved_geom >> 8) & 0xFFu) * (2.0f / 255.0f) - 1.0f;
        normal_frame = normalize(float3(o, max(1.0f - abs(o.x) - abs(o.y), 0.0f)));
        depth_z      = resolved_z;
        is_bark      = (resolved_geom & (1u << 30)) != 0u;
        return true;
    }

    // one impostor texel covers many source texels, a coarse mip keeps the cutout from sparkling
    uint2 texel = min((uint2)(uv_in_frame * (float)resolution), resolution - 1u);
    uint base   = impostor_texel_address(frame_table, texel, resolution, layers);
    uint width, height, mip_count;
    albedo_texture.GetDimensions(0, width, height, mip_count);
    float mip = max(log2((float)max(width, 1u)) - log2((float)max(resolution, 1u)) - 1.0f, 0.0f);

    for (uint layer = 0; layer < layers; layer++)
    {
        uint geometry = meshlet_vertices[base + layer * 2u + 1u];
        if ((geometry & (1u << 31)) == 0u)
        {
            break;
        }

        uint packed_uv    = meshlet_vertices[base + layer * 2u];
        float2 source     = float2(packed_uv & 0xFFFFu, packed_uv >> 16) * (1.0f / 65535.0f);
        float2 layer_uv   = _draw.impostor_uv_min + source * _draw.impostor_uv_scale;
        float4 texel_rgba = albedo_texture.SampleLevel(samplers[sampler_bilinear_wrap], layer_uv, mip);
        if (texel_rgba.a > alpha_threshold)
        {
            float2 o      = float2(geometry & 0xFFu, (geometry >> 8) & 0xFFu) * (2.0f / 255.0f) - 1.0f;
            normal_frame  = normalize(float3(o, max(1.0f - abs(o.x) - abs(o.y), 0.0f)));
            depth_z       = (float)((geometry >> 16) & 0x7FFFu) * (2.0f / 32767.0f) - 1.0f;
            albedo_sample = texel_rgba;
            cavity_ao     = 0.55f;
            return true;
        }
    }
    return false;
}

// dynamic high-frequency self-shadowing across the impostor's baked depth height-field along the sun ray:
// returns shadow factor in [0, 0.94] where 0 = sunlit outer cluster, 0.94 = deeply self-shadowed pocket
float impostor_raymarch_sun_shadow(float2 uv_frames, float depth_z, float3 light_dir_frame, float dither)
{
    uint frames        = _draw.impostor_layout & 0xFFu;
    uint resolution    = (_draw.impostor_layout >> 8) & 0xFFFFu;
    bool baked_rgba    = (_draw.impostor_layout & 0x80000000u) != 0u;
    if (!baked_rgba || resolution == 0u)
    {
        return 0.0f;
    }

    uint2 frame        = min((uint2)floor(uv_frames), frames - 1u);
    float2 uv_in_frame = frac(uv_frames);
    uint frame_table   = impostor_frame_table(frame, frames, resolution);

    static const float step_t[4] = { 0.042f, 0.108f, 0.215f, 0.365f };
    const float jitter           = lerp(0.78f, 1.22f, dither);
    const float depth_bias       = 0.028f;
    const float max_thickness    = 0.72f;

    float optical_depth = 0.0f;
    [unroll]
    for (uint s = 0u; s < 4u; s++)
    {
        float t          = step_t[s] * jitter;
        float2 sample_uv = uv_in_frame + light_dir_frame.xy * (0.5f * t);
        if (any(sample_uv < 0.0f) || any(sample_uv >= 1.0f))
        {
            break;
        }

        uint2 coord = min((uint2)(sample_uv * (float)resolution), resolution - 1u);
        uint geom   = meshlet_vertices[impostor_texel_address(frame_table, coord, resolution, 1u) + 1u];
        if ((geom & (1u << 31)) == 0u)
        {
            continue;
        }

        float sample_z = (float)((geom >> 16) & 0x3FFFu) * (2.0f / 16383.0f) - 1.0f;
        float ray_z    = depth_z + light_dir_frame.z * t;
        float dz       = sample_z - ray_z;
        if (dz > depth_bias && dz < max_thickness)
        {
            // heavier attenuation when ray passes through solid foreground clusters or bark
            float hit_weight = (geom & (1u << 30)) != 0u ? 1.15f : 0.78f;
            float thickness  = smoothstep(depth_bias, depth_bias + 0.11f, dz);
            optical_depth   += hit_weight * thickness;
        }
    }

    // exponential Beer-Lambert attenuation gives crisp cluster shadows while preserving slight thin-rim glow
    float transmission = exp(-optical_depth * 1.55f);
    return saturate((1.0f - transmission) * 0.94f);
}

// Width and height multipliers, tint and distance depend only on the blade root.
// Mesh groups evaluate this once per blade and share the distance with LOD selection.
GrassBladeProfile grass_blade_profile(float4x4 transform)
{
    float2 root_xz = transform[3].xz;
    float  blade_scale = max(length(transform[1].xyz), 0.1f);
    // Smooth multi-scale meadow colour & height structure: dense short base tufts + mid blades + sparse tall Mediterranean dry oat stalks
    float meadow_macro = grass_meadow_field(root_xz);
    float meadow_tuft  = foliage_value_noise(root_xz * 0.34f + float2(43.7f, 11.9f));
    float blade_var    = hash(root_xz + float2(31.7f, 83.1f));
    float stalk_roll   = hash(root_xz * 2.7f + float2(61.3f, 23.9f));
    float is_tall_oat  = smoothstep(0.86f, 0.96f, stalk_roll);
    float tuft_height  = lerp(0.76f, 1.18f, meadow_tuft) * lerp(1.0f, 1.42f, is_tall_oat);
    // Short, sheltered shoots stay green longest. The exposed stems and
    // scattered oats cure first, even within a single tuft.
    float height_bias  = lerp(-0.09f, 0.07f, saturate(blade_scale - 0.35f)) + is_tall_oat * 0.28f;
    float variation    = meadow_macro * 0.29f + meadow_tuft * 0.34f + blade_var * 0.37f + height_bias;
    variation          = saturate(0.5f + (variation - 0.5f) * 1.26f);
    float dry          = grass_dry_patch(meadow_macro);
    float tint         = lerp(variation, 1.0f, dry * lerp(dry, 1.0f, is_tall_oat));

    // Botanical blade aspect: slender photographic meadow blades, with extra-fine tall emergent dry stalks.
    // Smoothly widen blades with distance as rings thin AND gently broaden when viewed steeply from above.
    float3 root_pos      = transform[3].xyz;
    float3 to_cam_v      = buffer_frame.camera_position - root_pos;
    float  cam_dist_3d_v = length(to_cam_v);
    float  cam_dist      = length(to_cam_v.xz);
    float3 root_up       = transform[1].xyz / blade_scale;
    float  steep_v       = smoothstep(0.42f, 0.92f, dot(root_up, to_cam_v / max(cam_dist_3d_v, 1e-4f)));
    float  topdown_widen = lerp(1.0f, 1.24f, steep_v * (1.0f - smoothstep(3.0f, 16.0f, cam_dist_3d_v)));
    float  dist_widen    = lerp(1.0f, 2.75f, smoothstep(14.0f, 145.0f, cam_dist));
    float  dist_height   = lerp(1.0f, 1.26f, smoothstep(14.0f, 115.0f, cam_dist));
    float  width_comp    = clamp(pow(blade_scale, -0.35f), 0.65f, 1.22f);
    float  width_var     = lerp(0.76f, 1.12f, hash(root_xz * 1.9f + float2(13.7f, 47.3f)));
    float  near_width    = lerp(0.79f, 1.0f, smoothstep(3.0f, 14.0f, cam_dist));
    // Keep the original order of the width products in the vertex path.
    GrassBladeProfile profile;
    profile.near_width    = near_width;
    profile.width_comp    = width_comp;
    profile.width_var     = width_var;
    profile.oat_width     = lerp(0.95f, 0.65f, is_tall_oat);
    profile.dist_widen    = dist_widen;
    profile.topdown_widen = topdown_widen;
    profile.height        = tuft_height * dist_height;
    profile.tint          = tint;
    profile.distance      = cam_dist_3d_v;
    return profile;
}

gbuffer_vertex transform_to_world_space(Vertex_PosUvNorTan input, uint instance_id, matrix transform, inout float3 position_world, inout float3 position_world_previous, inout float3 position_relative, inout float3 position_relative_previous)
{
    MaterialParameters material = GetMaterial();
    Surface surface;
#ifdef GRASS_SPECIALIZED
    surface.flags = 1u << 11; // this pipeline is exclusively grass blades
#else
    surface.flags = material.flags;
#endif
    surface.thickness = material.thickness;

    gbuffer_vertex vertex;
    vertex.uv_misc.w = instance_id;

    // decode packed vertex attributes
    float2 input_uv      = unpack_vertex_uv(input.uv_packed);
#ifdef CACHE_MESH_TREE_WIND_CURRENT_ONLY
    float3 input_normal  = 0.0f;
    float3 input_tangent = 0.0f;
#else
    float3 input_normal  = unpack_vertex_oct(input.normal_packed);
    float3 input_tangent;
    if (surface.is_skid_mark())
    {
        // tangent uint carries the ribbon fade, rebuild a lighting tangent from the normal
        float3 t = cross(input_normal, float3(0.0f, 0.0f, 1.0f));
        if (dot(t, t) < 0.001f)
        {
            t = cross(input_normal, float3(1.0f, 0.0f, 0.0f));
        }
        input_tangent = normalize(t);
    }
    else
    {
        input_tangent = unpack_vertex_oct(input.tangent_packed);
    }
#endif

    // uv state now lives on the per-renderable draw data, so multiple renderables can share a material
    float2 uv_tiling      = _draw.uv_tiling;
    float2 uv_offset      = _draw.uv_offset;
    float2 uv_invert      = _draw.uv_invert;
    float  uv_rotation    = _draw.uv_rotation;
    float  uv_world_space = _draw.uv_world_space;

    // forward to the pixel shader, ir.w carries the world_space_uv flag
    vertex.motion_blur_id = _draw.motion_blur_id;
    vertex.draw_flags = _draw.flags;
    vertex.decal_range = uint2(_draw.decal_offset, _draw.decal_count);
    vertex.uv_xform_ts = float4(uv_tiling, uv_offset);
    vertex.uv_xform_ir = float4(uv_invert, uv_rotation, uv_world_space);

    // compute uv with tiling and offset
    float2 uv = input_uv * uv_tiling + uv_offset;

    // apply uv inversion, mirror along axis if enabled
    float2 invert_mask = step(0.5f, uv_invert);
    uv                 = lerp(uv, 2.0f * floor(uv) + 1.0f - uv, invert_mask);

    // apply 90 degree rotation increments
    if (uv_rotation != 0.0f)
        uv = rotate_uv_90(uv, uv_rotation);

    vertex.uv_misc.xy  = uv;

#ifdef CACHE_MESH_TREE_WIND_CURRENT_ONLY
    vertex.uv_misc.z     = 0.0f;
    vertex.width_percent = 1.0f;
#else
    // compute width and height percent for grass blade positioning, or analytic volumetric crown cavity AO for 3D tree foliage
    float width_percent  = saturate((input.position.x + material.local_width * 0.5f) / material.local_width);
    float height_percent = saturate(input.position.y / max(material.local_height, 1e-4f));
    vertex.uv_misc.z     = surface.is_skid_mark() ? saturate(unpack_vertex_uv(input.tangent_packed).x) : height_percent;
    if (surface.is_foliage() && !surface.is_grass_blade() && !surface.is_flower())
    {
        if (_draw.geometry_bounds_diag > 0.25f)
        {
            float3 b_ext    = max(_draw.geometry_bounds_extent, float3(0.25f, 0.25f, 0.25f));
            float3 b_center = _draw.geometry_bounds_min + b_ext * float3(0.5f, 0.56f, 0.5f);
            float3 b_half   = max(b_ext * 0.5f, float3(0.25f, 0.25f, 0.25f));
            float3 norm_p   = (input.position.xyz - b_center) / b_half;
            float  r_ellip  = length(norm_p);
            float  h_frac   = saturate((input.position.y - _draw.geometry_bounds_min.y) / b_ext.y);
            float  radial_ao = smoothstep(0.18f, 1.04f, r_ellip);
            float  height_ao = lerp(0.46f, 1.0f, smoothstep(0.06f, 0.88f, h_frac));
            vertex.width_percent = clamp(lerp(0.18f, 1.0f, radial_ao) * height_ao, 0.16f, 1.0f);
        }
        else
        {
            vertex.width_percent = 1.0f;
        }
    }
    else
    {
        vertex.width_percent = width_percent;
    }
#endif
    
    // compose instance transform and apply to base transform
#ifdef CACHE_MESH_TREE_WIND
    transform = mesh_transform;
#ifdef CACHE_MESH_TREE_WIND_CURRENT_ONLY
    matrix transform_previous = transform;
#else
    matrix transform_previous = mesh_transform_previous;
#endif
#else
    matrix instance = input.instance_transform;
    transform = mul(instance, transform);
    matrix transform_previous = mul(instance, pass_get_transform_previous());
#endif

    float3 local_scale = float3(1.0f, 1.0f, 1.0f);
    float3 flower_scale_previous = 1.0f;
    if (surface.is_grass_blade())
    {
#if defined(GRASS_BEND_PRECOMPUTED)
        GrassBladeProfile profile = grass_profile_precomputed;
#else
        GrassBladeProfile profile = grass_blade_profile(transform);
#endif
        // Only the narrowing at the sheath varies along a blade.
        float sheath = lerp(0.24f, 1.0f, smoothstep(0.0f, 0.24f, input_uv.y));
        local_scale.x    = sheath * profile.near_width * profile.width_comp * profile.width_var * profile.oat_width * profile.dist_widen * profile.topdown_widen;
        local_scale.y    = profile.height;
        vertex.uv_misc.w = profile.tint;
    }
    else if (surface.is_flower())
    {
        // Smooth domain-warped meadow drifts with natural companion-species intermixing so flowers never form hard stripes.
        float2 root_xz    = transform[3].xz;
        float2 drift_warp = float2(
            foliage_value_noise(root_xz * 0.09f + float2(3.1f, 17.7f)) - 0.5f,
            foliage_value_noise(root_xz * 0.09f + float2(29.3f, 7.9f)) - 0.5f
        ) * 6.5f;
        float drift_a     = foliage_value_noise((root_xz + drift_warp) * 0.12f + float2(11.3f, 5.7f));
        float drift_b     = foliage_value_noise((root_xz - drift_warp * 0.6f) * 0.24f + float2(47.1f, 23.9f));
        float plant_hash  = hash(root_xz * 3.7f + float2(41.2f, 11.9f));
        float mix_hash    = hash(root_xz * 5.3f + float2(89.1f, 31.4f));
        float species_mix = saturate(drift_a * 0.68f + drift_b * 0.32f + (mix_hash - 0.5f) * 0.30f);
        float species_f   = floor(clamp(species_mix * 5.0f, 0.0f, 4.0f));
        // Natural companion species: occasional scarlet poppies and golden daisies dot neighbouring drifts.
        if (mix_hash > 0.78f)
        {
            species_f = floor(clamp(hash(root_xz * 7.1f + float2(19.7f, 67.3f)) * 5.0f, 0.0f, 4.0f));
        }
        int species      = (int)species_f;
        vertex.uv_misc.w = species_f + clamp(plant_hash, 0.0f, 0.999f);

        // Species-specific botanical proportions: smaller delicate chamomile cushions vs taller, airier poppies and daisies.
        float stem_mult = 1.0f;
        float head_mult = 0.82f;
        if (species == 0)
        {
            stem_mult = 1.08f;
            head_mult = 0.86f; // Field Poppy: slender proud stem
        }
        else if (species == 1)
        {
            stem_mult = 0.76f;
            head_mult = 0.66f; // Wild Chamomile: low delicate cushion
        }
        else if (species == 2)
        {
            stem_mult = 0.96f;
            head_mult = 0.74f; // Lavender / Wild Sage
        }
        else if (species == 3)
        {
            stem_mult = 1.02f;
            head_mult = 0.78f; // Crown Daisy
        }
        else
        {
            stem_mult = 0.84f;
            head_mult = 0.82f; // Pink Rockrose
        }
        float stem_jitter  = lerp(0.86f, 1.12f, hash(root_xz * 4.1f + float2(61.3f, 27.9f)));
        float3 proportions = float3(head_mult, stem_mult * stem_jitter, head_mult);
        float3 distant = proportions * float3(1.55f, 1.22f, 1.55f);
        float distance_now = length(root_xz - buffer_frame.camera_position.xz);
        local_scale = lerp(proportions, distant, smoothstep(22.0f, 140.0f, distance_now));
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
        float distance_prev = length(transform_previous[3].xz - buffer_frame.camera_position_previous.xz);
        flower_scale_previous = lerp(proportions, distant, smoothstep(22.0f, 140.0f, distance_prev));
#endif
    }

    // transform position to world space
    float4 position_local    = float4(input.position * local_scale, 1.0f);
    float3 position          = mul(position_local, transform).xyz;
#ifdef CACHE_MESH_TREE_WIND_CURRENT_ONLY
    float3 position_local_previous = input.position * local_scale;
    float3 position_previous       = position;
#else
    float3 position_local_previous = input.position;
    if (_draw.previous_vertex_offset != 0)
        position_local_previous = load_pulled_vertex(input.vertex_id + _draw.previous_vertex_offset).position;
    position_local_previous *= surface.is_flower() ? flower_scale_previous : local_scale;
    float3 position_previous = mul(float4(position_local_previous, 1.0f), transform_previous).xyz;
#endif

    // the same vertex relative to the camera, subtracting two nearby floats is exact so the translation
    // keeps full precision, while the world space result above is rounded to the float spacing at km scale
    matrix transform_relative          = transform;
    transform_relative[3].xyz          -= buffer_frame.camera_position;
    position_relative                  = mul(position_local, transform_relative).xyz;
#ifdef CACHE_MESH_TREE_WIND_CURRENT_ONLY
    position_relative_previous         = position_relative;
#else
    matrix transform_relative_previous = transform_previous;
    transform_relative_previous[3].xyz -= buffer_frame.camera_position_previous;
    position_relative_previous         = mul(float4(position_local_previous, 1.0f), transform_relative_previous).xyz;
#endif
    const float3 position_unmodified          = position;
    const float3 position_unmodified_previous = position_previous;

    // clipmap recentering is not water motion
    if (surface.is_water())
    {
        position_previous.xz = position.xz;
    }

    // terrain maps planar world xz with tiling as repeats per meter, the half precision vertex uv quantizes under heavy tiling and collapses into stripes of repeated texels
    if (surface.is_terrain())
    {
        vertex.uv_misc.xy = position.xz * uv_tiling;
        // the pages along a river carry its sediment and the height over the water in the unused uv
        vertex.uv_misc.z     = input_uv.x;
        vertex.width_percent = input_uv.y;
    }
    
    // transform normal and tangent to world space (extract 3x3 rotation/scale matrix)
    // Inverse transpose via cofactors handles nonuniform scale and parent shear.
#ifdef CACHE_MESH_TREE_WIND_CURRENT_ONLY
    vertex.normal  = 0.0f;
    vertex.tangent = 0.0f;
#else
    float3x3 cofactor = float3x3(cross(transform[1].xyz, transform[2].xyz),
        cross(transform[2].xyz, transform[0].xyz), cross(transform[0].xyz, transform[1].xyz));
    float orientation = dot(transform[0].xyz, cofactor[0]) < 0.0f ? -1.0f : 1.0f;
    vertex.normal = normalize(mul(input_normal, cofactor) * orientation);
    float3 tangent = mul(input_tangent, (float3x3)transform);
    vertex.tangent = normalize(tangent - vertex.normal * dot(tangent, vertex.normal));
#endif

    // capture the undisplaced world xz before the ocean displacement shifts it, the fft normal and foam are indexed in this domain
    // bounded water only moves up and down, its pixels need the calm level to know which wake field is theirs
    vertex.ocean_world_xz = material.is_water_body() ? float2(transform[3].y, 0.0f) : position.xz;

#ifdef RASTER_INTERIORS
    // The raster fallback has no triangle corners in the pixel shader.
    // Reuse the water and vegetation varyings for the first two moments of
    // each facade coordinate. Keep the coordinates near the mesh centre.
    if (material.texture_indices[material_texture_index_emission + 1] != 0u)
    {
        float3 offset = input.position - (_draw.geometry_bounds_min + _draw.geometry_bounds_extent * 0.5f);
        float3 local = mul(offset, (float3x3)transform);
        float2 xy = float2(dot(local, float3(-vertex.normal.z, 0, vertex.normal.x)), local.y);
        vertex.ocean_world_xz = xy;
        vertex.uv_misc.z = xy.x * xy.x;
        vertex.width_percent = xy.y * xy.y;
    }
#endif

    if (surface.is_flower() && (_draw.flags & draw_flag_impostor) == 0u)
    {
        // Keep the calyx, petals and pollen disc together at the tip. Form
        // both bent offsets before translating into camera space. Even a
        // small change to the root changes the seeded resting pose.
        float h = saturate(vertex.uv_misc.z * 1.25f);
        float3x3 rot;
        float3 local = mul(position_local.xyz, (float3x3)transform);
        float3 current = flower_stem(local, transform[3].xyz, normalize(transform[1].xyz), h, 0.0f, surface, rot);
        position_world = transform[3].xyz + current;
        position_relative = (transform[3].xyz - buffer_frame.camera_position) + current;
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
        vertex.normal = normalize(mul(rot, vertex.normal));
        vertex.tangent = normalize(mul(rot, vertex.tangent));
#ifdef GRASS_INSTANCED
        // A scatter instance has one stationary root for both evaluations.
        matrix prior_root = transform;
#else
        matrix prior_root = transform_previous;
#endif
        float3 prior_local = mul(position_local_previous, (float3x3)prior_root);
        float3 prior = flower_stem(prior_local, prior_root[3].xyz, normalize(prior_root[1].xyz), h, -buffer_frame.delta_time, surface, rot);
        position_world_previous = prior_root[3].xyz + prior;
        position_relative_previous = (prior_root[3].xyz - buffer_frame.camera_position_previous) + prior;
#endif
        return vertex;
    }

    // Impostors replace the animated position below; do not evaluate discarded wind.
    if ((_draw.flags & draw_flag_impostor) == 0u)
    {
        // apply wind animation and other world-space effects
        // note: we need to save and restore vertex.normal/tangent because process_world_space modifies them
        // the second call is only for computing position_previous, we don't want to double-transform normals
        vertex_processing::process_world_space(surface, position, vertex, transform, instance_id, 0.0f);

#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
        // save the correctly transformed normals before computing previous position
        float3 saved_normal  = vertex.normal;
        float3 saved_tangent = vertex.tangent;

        // compute previous position (this will incorrectly modify vertex.normal/tangent, but we'll restore them)
        vertex_processing::process_world_space(surface, position_previous, vertex, transform_previous, instance_id, -buffer_frame.delta_time);

        // restore the correct normals from the current frame
        vertex.normal  = saved_normal;
        vertex.tangent = saved_tangent;
#endif
    }

    // the impostor card turns to the baked frame nearest the camera, wind is baked out so the result replaces it
    if ((_draw.flags & draw_flag_impostor) != 0u)
    {
        uint frames         = _draw.impostor_layout & 0xFFu;
        float3x3 basis      = (float3x3)transform;
        float3 center_world = mul(float4(_draw.impostor_center, 1.0f), transform).xyz;
        float3 axis_scale   = float3(dot(basis[0], basis[0]), dot(basis[1], basis[1]), dot(basis[2], basis[2]));
        float3 view_local   = normalize(mul(basis, buffer_frame.camera_position - center_world) / max(axis_scale, 1e-8f));
        uint2 frame         = impostor_nearest_frame(view_local, frames);
        float3 direction    = impostor_frame_direction(frame, frames);
        float3 right;
        float3 up;
        impostor_frame_basis(direction, right, up);

        float4 uv_rect    = impostor_frame_bounds(_draw, frame, frames);
        float2 tight_uv   = lerp(uv_rect.xy, uv_rect.zw, input_uv);
        float card_radius = _draw.impostor_radius;
        float2 offset       = (tight_uv * 2.0f - 1.0f) * card_radius;
        float3 card_local   = _draw.impostor_center + right * offset.x + up * offset.y;
        position            = mul(float4(card_local, 1.0f), transform).xyz;
#ifndef CACHE_MESH_TREE_WIND_CURRENT_ONLY
        position_previous   = mul(float4(card_local, 1.0f), transform_previous).xyz;
        vertex.normal       = normalize(mul(direction, cofactor) * orientation);
        float3 card_tangent = mul(right, (float3x3)transform);
        vertex.tangent      = normalize(card_tangent - vertex.normal * dot(card_tangent, vertex.normal));
#endif
        vertex.uv_misc.xy   = float2(frame) + 0.002f + tight_uv * 0.996f;
        vertex.uv_misc.z    = -1.0f;
    }

#ifdef GRASS_INSTANCED
    if (!surface.is_grass_blade() && !surface.is_flower())
    {
        // pebbles and chips go down with the soil a tire presses, and the soil it pushes out buries them
        float rut = -abs(terrain_deformation_offset(transform[3].xz)) * terrain_deformation_visual_scale;
        position.y          += rut;
        position_previous.y += rut;
    }
#endif

    // wind and water displacement are small offsets, carry them over without touching the precise part
    position_relative          += position - position_unmodified;
    position_relative_previous += position_previous - position_unmodified_previous;

    position_world          = position;
    position_world_previous = position_previous;
    return vertex;
}

gbuffer_vertex transform_to_world_space(Vertex_PosUvNorTan input, uint instance_id, matrix transform, inout float3 position_world, inout float3 position_world_previous)
{
    float3 position_relative          = 0.0f;
    float3 position_relative_previous = 0.0f;
    return transform_to_world_space(input, instance_id, transform, position_world, position_world_previous, position_relative, position_relative_previous);
}

// positions are relative to camera_position and camera_position_previous, see transform_to_world_space
gbuffer_vertex transform_to_clip_space(gbuffer_vertex vertex, float3 position_relative, float3 position_relative_previous, uint view_id = 0)
{
    vertex.view_id = view_id;

    // select per-eye matrices when rendering in multiview stereo
    matrix vp      = (buffer_frame.is_multiview && view_id == 1) ? buffer_frame.view_projection_relative_right          : buffer_frame.view_projection_relative;
    vertex.position = mul(float4(position_relative, 1.0f), vp);
#ifdef CACHE_MESH_TREE_WIND_CURRENT_ONLY
    vertex.position_previous = 0.0f;
#else
    matrix vp_prev = (buffer_frame.is_multiview && view_id == 1) ? buffer_frame.view_projection_previous_relative_right : buffer_frame.view_projection_previous_relative;
    vertex.position_previous = mul(float4(position_relative_previous, 1.0f), vp_prev);
#endif

    return vertex;
}

// All camera passes use the same draw record and camera-relative projection.
// Mesh shaders also need the displaced world position for backface culling.
gbuffer_vertex transform_draw_vertex(Vertex_PosUvNorTan input, uint instance_id, uint view_id, out float3 position_world)
{
    position_world                    = 0.0f;
    float3 position_world_previous    = 0.0f;
    float3 position_relative          = 0.0f;
    float3 position_relative_previous = 0.0f;
    gbuffer_vertex vertex = transform_to_world_space(
        input, instance_id, _draw.transform, position_world, position_world_previous, position_relative, position_relative_previous
    );
    vertex.material_index = _draw.material_index;
    return transform_to_clip_space(vertex, position_relative, position_relative_previous, view_id);
}

gbuffer_vertex transform_draw_vertex(Vertex_PosUvNorTan input, uint instance_id, uint view_id)
{
    float3 position_world;
    return transform_draw_vertex(input, instance_id, view_id, position_world);
}

#endif
