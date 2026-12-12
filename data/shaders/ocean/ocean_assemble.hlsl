/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// turns the spatial-domain ifft output into a displacement map plus a slope and foam map

#define OCEAN_WAVE_BOUNDS_WRITE
#include "ocean_common.hlsl"

// tessendorf permutation sign, undoes the fft frequency shift
float ocean_sign(uint2 c)
{
    return ((c.x + c.y) & 1u) ? -1.0 : 1.0;
}

float2 ocean_horizontal(uint2 p, uint cascade)
{
    uint3 uv = uint3(p & (OCEAN_N - 1u), cascade);
    return ocean_sign(p) * float2(tex_ocean_fft_a_uav[uv].z, tex_ocean_fft_b_uav[uv].x);
}

// Differentiate the bilinear displacement at the centre of four fine texels.
float3 ocean_fine_strain(uint2 coarse, uint fine)
{
    uint2 p = coarse * 4u + 1u;
    float2 a = ocean_horizontal(p, fine);
    float2 b = ocean_horizontal(p + uint2(1, 0), fine);
    float2 c = ocean_horizontal(p + uint2(0, 1), fine);
    float2 d = ocean_horizontal(p + 1u, fine);
    float2 dx = (b - a) + (d - c);
    float2 dz = (c - a) + (d - b);
    float scale = 0.5 * OCEAN_N * ocean_choppiness() * ocean_disp_scale() / ocean_cascade_length(fine);
    return float3(dx.x, dz.y, 0.5 * (dx.y + dz.x)) * scale;
}

// shared horizontal displacement tile (8x8 interior + 1-texel cross halo) replaces 8 global UAV reads/thread with shared-memory reads
groupshared float2 sh_dxz[10][10];

[numthreads(8, 8, 1)]
void main_cs(uint3 id : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID)
{
    uint cascade     = id.z;
    float length_m   = ocean_cascade_length(cascade);
    float chop       = ocean_choppiness();
    float disp_scale = ocean_disp_scale();

    float s    = ocean_sign(id.xy);
    float4 a   = tex_ocean_fft_a_uav[id];
    float4 b   = tex_ocean_fft_b_uav[id];

    float height = a.x * s;
    float dx     = a.z * s;
    float dz     = b.x * s;

    uint lx = group_thread_id.x + 1u;
    uint ly = group_thread_id.y + 1u;
    sh_dxz[ly][lx] = float2(dx, dz);

    // first 32 threads load the 32 edge halo texels (top 8, bottom 8, left 8, right 8; corners are never read)
    uint linear_id = group_thread_id.y * 8u + group_thread_id.x;
    if (linear_id < 32u)
    {
        uint side = linear_id >> 3u;
        uint pos  = (linear_id & 7u) + 1u;
        uint hlx  = (side < 2u) ? pos : ((side == 2u) ? 0u : 9u);
        uint hly  = (side < 2u) ? ((side == 0u) ? 0u : 9u) : pos;

        uint2 base_xy = group_id.xy * 8u;
        uint2 hc      = uint2((base_xy.x + hlx + OCEAN_N - 1u) & (OCEAN_N - 1u), (base_xy.y + hly + OCEAN_N - 1u) & (OCEAN_N - 1u));
        float hs      = ocean_sign(hc);
        sh_dxz[hly][hlx] = float2(tex_ocean_fft_a_uav[uint3(hc, cascade)].z, tex_ocean_fft_b_uav[uint3(hc, cascade)].x) * hs;
    }

    float3 displacement            = float3(dx * chop, height, dz * chop) * disp_scale;
    tex_ocean_displacement_uav[id] = float4(displacement, 0.0);
    // Bound the actual fp16 texture values, including rounding. Bilinear
    // sampling and the shore multiplier (0.4..1) cannot exceed this magnitude.
    float stored_height = abs(f16tof32(f32tof16(displacement.y)));
    float wave_maximum = WaveActiveMax(stored_height);
    if (WaveIsFirstLane())
        InterlockedMax(ocean_wave_bounds[cascade], asuint(wave_maximum));

    // mirror displacement for cpu buoyancy
    if ((id.x & 3u) == 0u && (id.y & 3u) == 0u)
    {
        const uint hn = OCEAN_N / 4u;
        ocean_heights[
            cascade * hn * hn +
            (id.y >> 2u) * hn +
            (id.x >> 2u)
        ] = float4(displacement, 0.0f);
    }

    // analytic surface slope carried through the ifft, full spectral detail unlike a finite difference of the height
    float slope_x = b.z * s;
    float slope_z = b.w * s;

    GroupMemoryBarrierWithGroupSync();

    // horizontal displacement gradients from groupshared neighbours (bit-exact with wrapped UAV loads)
    float2 d_xp = sh_dxz[ly][lx + 1u];
    float2 d_xm = sh_dxz[ly][lx - 1u];
    float2 d_yp = sh_dxz[ly + 1u][lx];
    float2 d_ym = sh_dxz[ly - 1u][lx];

    float cell = length_m / (float)OCEAN_N; // world distance between neighbouring texels
    float inv2 = (1.0 / (2.0 * cell)) * chop * disp_scale;

    float dDx_dx = (d_xp.x - d_xm.x) * inv2;
    float dDz_dz = (d_yp.y - d_ym.y) * inv2;
    float dDx_dz = (d_yp.x - d_ym.x) * inv2;
    float dDz_dx = (d_xp.y - d_xm.y) * inv2;

    // jacobian of the horizontal mapping, 1 is undeformed, below 1 is a compressed crest, 0 is a fold
    float jacobian = (1.0 + dDx_dx) * (1.0 + dDz_dz) - dDx_dz * dDz_dx;

    // inverse-transpose of the full horizontal mapping. Ignoring the cross terms
    // gave incorrect normals for diagonal waves. Bound the slope at folded crests.
    float2 height_gradient = float2(slope_x, slope_z) * disp_scale;
    slope_x = ((1.0 + dDz_dz) * height_gradient.x - dDz_dx * height_gradient.y) / max(jacobian, 0.1);
    slope_z = ((1.0 + dDx_dx) * height_gradient.y - dDx_dz * height_gradient.x) / max(jacobian, 0.1);

    bool reset     = pass_bool(pass_ocean::reset_history);
    float2 history = reset ? float2(0.0, 0.0) : tex_ocean_normal_uav[id].zw;
    float dt       = max(pass_float(pass_ocean::elapsed), 0.0);

    // Each patch can include finer, periodically nested bands. Sampling a
    // longer wave into a shorter tile would repeat its crest in every copy.
    float foam = 0.0;
    uint cascade_count = clamp(buffer_frame.ocean_cascade_count, 1u, 4u);
    if (cascade < 2u)
    {
        float3 strain = float3(dDx_dx, dDz_dz, 0.5 * (dDx_dz + dDz_dx));
        // Exclude the ripple tail. Adjacent bands have a 4:1 grid ratio,
        // so our centre lies midway between four fine samples.
        if (cascade + 2u < cascade_count)
        {
            strain += ocean_fine_strain(id.xy, cascade + 1u);
        }

        // breaking follows the most compressed direction, the determinant alone can miss a crest compressed
        // in one axis and stretched in the other
        float stretch_min = 1.0 + 0.5 * (strain.x + strain.y) - sqrt(0.25 * (strain.x - strain.y) * (strain.x - strain.y) + strain.z * strain.z);
        // A converging ridge breaks first. Reject saddle points where
        // expansion across the crest cancels most of the compression.
        float compression = 1.0 - stretch_min;
        // Large artistic height multipliers also magnify every gradient.
        // Compensate partially so storm crests can still shed separate caps.
        float gain = ocean_amplitude() * ocean_disp_scale();
        float threshold = 0.25 + 0.19 * max(gain - 1.0, 0.0);
        float inject = smoothstep(threshold, threshold + 0.10, compression);
        inject *= smoothstep(0.04, 0.22, -strain.x - strain.y);
        inject *= smoothstep(3.0, 7.0, ocean_wind_speed());

        // exact integration of production and dissipation avoids frame rate dependent coverage, a crest whitens
        // within a fraction of a second and the foam it leaves rides the surface for seconds after it has passed
        float prev        = saturate(history.x);
        float production  = inject * (cascade == 0u ? 4.0 : 7.0);
        float rate        = production + 1.15;
        float equilibrium = production / rate;
        foam              = saturate(equilibrium + (prev - equilibrium) * exp(-rate * dt));
    }

    // A slow wave-energy envelope lets contact foam survive mean-level crossings,
    // while genuinely still water stays clean. w stores mean squared height.
    float h = height * disp_scale;
    float energy = lerp(h * h, max(history.y, 0.0), exp(-dt));
    tex_ocean_normal_uav[id] = float4(slope_x, slope_z, foam, energy);
}
