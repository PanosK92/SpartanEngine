/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// groupshared radix-2 inverse fft, one thread group transforms one row or column
// two complex fields are packed per texture, so each pass transforms four complex channels at once

#include "ocean_common.hlsl"

groupshared float4 sh_a[2][OCEAN_N];
groupshared float4 sh_b[2][OCEAN_N];

// multiply a packed pair of complex numbers by the complex twiddle factor
float4 ocean_twiddle_mul(float2 w, float4 v)
{
    return float4(ocean_cmul(v.xy, w), ocean_cmul(v.zw, w));
}

// One lane computes both outputs of a butterfly. Fuse the first and last
// stages with texture access so only intermediate stages need shared storage.
[numthreads(OCEAN_N / 2, 1, 1)]
void main_cs(uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID)
{
    // The first stage loads i and i + N/2. The final stage writes the same
    // two locations, so the axis choice stays outside the butterfly loop.
    uint i = group_thread_id.x;
    uint2 first = uint2(i, group_id.y);
    uint2 second = uint2(i + OCEAN_N / 2u, group_id.y);
    bool vertical = pass_bool(pass_ocean::fft_vertical);
    uint3 lo = uint3(vertical ? first.yx : first, group_id.z);
    uint3 hi = uint3(vertical ? second.yx : second, group_id.z);

    // Stockham autosort keeps both input halves contiguous at every stage.
    float4 a0 = tex_ocean_fft_a_uav[lo];
    float4 b0 = tex_ocean_fft_b_uav[lo];
    float4 a1 = tex_ocean_fft_a_uav[hi];
    float4 b1 = tex_ocean_fft_b_uav[hi];
    sh_a[1][2u * i]      = a0 + a1;
    sh_b[1][2u * i]      = b0 + b1;
    sh_a[1][2u * i + 1u] = a0 - a1;
    sh_b[1][2u * i + 1u] = b0 - b1;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint s = 2; s <= OCEAN_LOG2N; ++s)
    {
        uint ping   = (s - 1u) & 1u;
        uint pong   = s & 1u;
        uint m      = 1u << s;
        uint half_m = m >> 1;
        uint k      = i & (half_m - 1u);
        uint a_idx  = 2u * i - k;
        uint b_idx  = a_idx + half_m;

        float angle = (2.0 * OCEAN_PI / (float)m) * (float)k;
        float2 w;
        sincos(angle, w.y, w.x);
        float4 ua = sh_a[ping][i];
        float4 ta = ocean_twiddle_mul(w, sh_a[ping][i + OCEAN_N / 2u]);
        float4 ub = sh_b[ping][i];
        float4 tb = ocean_twiddle_mul(w, sh_b[ping][i + OCEAN_N / 2u]);

        if (s == OCEAN_LOG2N)
        {
            // Physical scaling is already included in the spectrum.
            tex_ocean_fft_a_uav[lo] = ua + ta;
            tex_ocean_fft_b_uav[lo] = ub + tb;
            tex_ocean_fft_a_uav[hi] = ua - ta;
            tex_ocean_fft_b_uav[hi] = ub - tb;
        }
        else
        {
            sh_a[pong][a_idx] = ua + ta;
            sh_b[pong][a_idx] = ub + tb;
            sh_a[pong][b_idx] = ua - ta;
            sh_b[pong][b_idx] = ub - tb;
            GroupMemoryBarrierWithGroupSync();
        }
    }
}
