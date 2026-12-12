/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// fft ocean spectrum, INIT seeds h0(k), UPDATE evolves it to the current time and packs the ifft inputs

#include "ocean_common.hlsl"

// wave vector for a texel, centered so k spans [-pi*N/L, pi*N/L]
float2 ocean_wave_vector(uint2 id, float length_m)
{
    int n = (int)id.x - (int)(OCEAN_N / 2);
    int m = (int)id.y - (int)(OCEAN_N / 2);
    return 2.0 * OCEAN_PI * float2(n, m) / length_m;
}

#if defined(INIT)
[numthreads(8, 8, 1)]
void main_cs(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= OCEAN_N || id.y >= OCEAN_N)
    {
        return;
    }

    uint cascade        = id.z;
    float length_m      = ocean_cascade_length(cascade);
    float2 wind_dir     = ocean_wind_dir();
    float wind_speed    = ocean_wind_speed();
    float amplitude     = ocean_amplitude();

    float2 k    = ocean_wave_vector(id.xy, length_m);
    float k_len = length(k);

    // band window, each cascade owns its own wave-number range so detail spreads across scales instead of piling onto one
    // the boundary between a cascade and the next finer one sits at ~1/10 of the coarser patch length
    // adjacent cascades crossfade over the same octave so they sum to one across the seam instead of leaving an energy hole
    uint cascade_count = buffer_frame.ocean_cascade_count;
    float window       = 1.0;
    if (cascade > 0)
    {
        float k_low = 2.0 * OCEAN_PI * 10.0 / ocean_cascade_length(cascade - 1);
        window     *= smoothstep(k_low, 2.0 * k_low, k_len);
    }
    if (cascade + 1 < cascade_count)
    {
        float k_high = 2.0 * OCEAN_PI * 10.0 / length_m;
        window      *= 1.0 - smoothstep(k_high, 2.0 * k_high, k_len);
    }
    // The Nyquist axes mirror onto themselves. Dropping these sub-pixel modes
    // avoids an asymmetric directional spectrum violating Hermitian symmetry.
    // Use a circular passband. Diagonal modes outside the axial Nyquist
    // frequency otherwise add grid-aligned sparkle to the shortest ripples.
    float nyquist = OCEAN_PI * OCEAN_N / length_m;
    window *= 1.0 - smoothstep(0.65 * nyquist, nyquist, k_len);

    if (window <= 0.0 || id.x == 0u || id.y == 0u)
    {
        tex_ocean_spectrum_uav[id] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    // the window is an energy weight, the spectrum is an amplitude so it is applied as a square root
    float w_amp = sqrt(window);

    // per-mode amplitude is sqrt(p(k) * dk^2) = sqrt(p(k)) * dk, the k-space cell area a cascade sample covers
    // without this factor a band's energy scales with the patch length squared, starving the fine cascades and leaving only coarse blobs
    float delta_k = 2.0 * OCEAN_PI / length_m;
    // Keep swell height linear. Short wind waves saturate as they steepen
    // and retain some texture on low swells. Zero amplitude stays flat.
    float ripple = smoothstep(2.0, 12.0, k_len);
    // Concentrate wind chop on 0.5-1.6 m waves, resolved by four or more
    // cells on the inner grid. Keep the swell and capillary tail unchanged.
    float chop_band = smoothstep(1.1, 4.0, k_len) * (1.0 - smoothstep(12.0, 22.0, k_len));
    float chop_gain = smoothstep(1.0, 6.0, wind_speed) * chop_band;
    float scale = delta_k * w_amp * (lerp(amplitude, sqrt(amplitude), ripple) + 1.15 * chop_gain * sqrt(saturate(amplitude)));

    // h0(k) from the spectrum modulated by complex gaussian noise, the user amplitude scales the height linearly
    uint seed     = id.x + id.y * OCEAN_N + cascade * OCEAN_N * OCEAN_N + 0x9e3779b9u;
    float2 xi     = ocean_gauss(seed);
    float2 h0     = (1.0 / sqrt(2.0)) * xi * sqrt(ocean_phillips(k, wind_dir, wind_speed, OCEAN_PHILLIPS_A)) * scale;

    // conjugate of h0(-k), uses the mirrored texel so neighbouring cells stay consistent
    uint2 mirror   = uint2((OCEAN_N - id.x) % OCEAN_N, (OCEAN_N - id.y) % OCEAN_N);
    uint seed_m    = mirror.x + mirror.y * OCEAN_N + cascade * OCEAN_N * OCEAN_N + 0x9e3779b9u;
    float2 xi_m    = ocean_gauss(seed_m);
    float2 h0_minus = (1.0 / sqrt(2.0)) * xi_m * sqrt(ocean_phillips(-k, wind_dir, wind_speed, OCEAN_PHILLIPS_A)) * scale;
    float2 h0_minus_conj = float2(h0_minus.x, -h0_minus.y);

    tex_ocean_spectrum_uav[id] = float4(h0, h0_minus_conj);
}
#endif

#if defined(UPDATE)
[numthreads(8, 8, 1)]
void main_cs(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= OCEAN_N || id.y >= OCEAN_N)
    {
        return;
    }

    uint cascade   = id.z;
    float length_m = ocean_cascade_length(cascade);

    float2 k    = ocean_wave_vector(id.xy, length_m);
    float k_len = length(k);

    // deep water dispersion relation, quantized to a loop period so the phase stays bounded over long runtimes and the animation repeats seamlessly
    const float loop_period = 200.0;
    float w0 = 2.0 * OCEAN_PI / loop_period;
    // Deep-water gravity-capillary dispersion, surface tension / seawater
    // density in m^3/s^2. Nearest harmonic avoids slowing every swell.
    float omega = sqrt(k_len * (OCEAN_G + 7.2e-5 * k_len * k_len));
    float w = round(omega / w0) * w0;
    float t  = fmod((float)buffer_frame.time, loop_period);

    float4 seed       = tex_ocean_spectrum_uav[id];
    float2 h0         = seed.xy;
    float2 h0_minus_c = seed.zw;

    float2 e      = float2(cos(w * t), -sin(w * t));  // exp(-i w t), travels with the wind
    float2 e_conj = float2(e.x, -e.y);                // exp(+i w t)

    // time-evolved height spectrum, conjugate-symmetric so the ifft is real
    float2 h_tilde = ocean_cmul(h0, e) + ocean_cmul(h0_minus_c, e_conj);

    // positive choppiness must pull particles towards crests: with our positive-sign
    // inverse FFT, i*k/|k| turns cos(k*x) into -sin(k*x), compressing the crest.
    float2 k_dir       = k_len > 1e-6 ? k / k_len : float2(0.0, 0.0);
    // odd derivatives must vanish on the self-mirrored Nyquist axes to stay real.
    k_dir.x = id.x == 0u ? 0.0 : k_dir.x;
    k_dir.y = id.y == 0u ? 0.0 : k_dir.y;
    float2 disp_x      = -ocean_mul_neg_i(h_tilde) * k_dir.x;
    float2 disp_z      = -ocean_mul_neg_i(h_tilde) * k_dir.y;

    // analytic slope spectrum, slope_x = i*kx*h and slope_z = i*kz*h are both conjugate-symmetric
    // so packing them as slope_x + i*slope_z lets one ifft recover (slope_x, slope_z) in the real and imaginary parts
    float2 ih    = float2(-h_tilde.y, h_tilde.x); // i * h
    float2 derivative_k = float2(id.x == 0u ? 0.0 : k.x, id.y == 0u ? 0.0 : k.y);
    float2 slope = derivative_k.x * ih - derivative_k.y * h_tilde;

    // pack two complex fields per texture so a single ifft transforms them together
    tex_ocean_fft_a_uav[id] = float4(h_tilde, disp_x);
    tex_ocean_fft_b_uav[id] = float4(disp_z, slope);
}
#endif
