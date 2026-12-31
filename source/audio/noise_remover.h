/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ================
#include <algorithm>
#include <cmath>
#include <cstdint>
#include "voice_spectrum.h"
//===========================

namespace spartan
{
    // Takes the steady noise of the room, like fans and hiss, out from under the voice. The quietest moment of every
    // frequency in the last two seconds is the noise, a voice never holds a frequency that long. Everything comes out
    // latency late.
    class NoiseRemover
    {
    public:
        static constexpr uint32_t channels = 2;
        static constexpr uint32_t hop      = 240; // 5 ms at 48 kHz
        static constexpr uint32_t window   = 960; // 20 ms
        static constexpr uint32_t latency  = window - hop;

        // Interleaved stereo, frames is a multiple of hop. The game only passes through, to stay in step with the voice.
        // original receives the voice as it was, for whoever needs to know how loud the room is
        void Process(float* game, float* voice, float* original, uint32_t frames, bool enabled)
        {
            // most microphones are one capsule on two channels
            bool same = true;
            for (uint32_t i = 0; i < frames && same; i++)
            {
                same = voice[i * channels] == voice[i * channels + 1];
            }

            for (uint32_t at = 0; at + hop <= frames; at += hop)
            {
                float* out = voice + at * channels;
                for (uint32_t c = 0; c < channels; c++)
                {
                    float* in = sides[c].input;
                    std::copy(in + hop, in + window, in);
                    for (uint32_t i = 0; i < hop; i++)
                    {
                        in[latency + i] = out[i * channels + c];
                    }
                }
                clean(sides[0], out, enabled);
                if (same)
                {
                    sides[1] = sides[0];
                    for (uint32_t i = 0; i < hop; i++)
                    {
                        out[i * channels + 1] = out[i * channels];
                    }
                }
                else
                {
                    clean(sides[1], out + 1, enabled);
                }
                for (uint32_t i = 0; i < hop; i++)
                {
                    for (uint32_t c = 0; c < channels; c++)
                    {
                        original[(at + i) * channels + c] = sides[c].input[i];
                        std::swap(game[(at + i) * channels + c], waiting[position][c]);
                    }
                    position = (position + 1) % latency;
                }
            }
        }

    private:
        static constexpr uint32_t size = 1024;
        using Spectrum                 = VoiceSpectrum<size>;
        static constexpr uint32_t bins = Spectrum::bins;

        static constexpr uint32_t blocks     = 10;
        static constexpr uint32_t block_hops = 40;    // 200 ms
        static constexpr float bias          = 2.1f;  // the quietest moment of a noise is below its average
        static constexpr float over          = 1.6f;  // take out a little more than the average, noise wanders
        static constexpr float lowest        = 0.08f; // -22 db, what is left sounds like air and not like a machine
        static constexpr float loudest       = 0.01f; // rms, anything above is not a room

        struct Side
        {
            float input[window]   = {};
            float overlap[window] = {};
            float smooth[bins]    = {};
            float quietest[blocks][bins];
            float before[bins]    = {}; // voice against noise in the last hop, after cleaning
            float gain[bins];
            uint32_t block        = 0;
            uint32_t hops         = 0;

            Side()
            {
                std::fill(&quietest[0][0], &quietest[0][0] + blocks * bins, 1e9f);
                std::fill(gain, gain + bins, 1.0f);
            }
        };

        struct Window
        {
            float value[window];

            Window()
            {
                // squared and overlapped four times it adds up to one
                for (uint32_t i = 0; i < window; i++)
                {
                    value[i] = static_cast<float>(std::sin(3.14159265358979 * (i + 0.5) / window) * std::sqrt(0.5));
                }
            }
        };

        // exponential integral, the part of the estimate that keeps single frequencies from chirping
        static float expint(float v)
        {
            if (v < 0.1f)
            {
                return -2.31f * std::log10(std::max(v, 1e-6f)) - 0.6f;
            }
            return v <= 1.0f ? -1.544f * std::log10(v) + 0.166f : std::pow(10.0f, -0.52f * v - 0.26f);
        }

        void clean(Side& side, float* out, bool enabled) const
        {
            static const Window shape;
            float frame[size] = {};
            for (uint32_t i = 0; i < window; i++)
            {
                frame[i] = side.input[i] * shape.value[i];
            }
            Spectrum s;
            s.forward(frame);

            // a gap in the stream is not a quiet room
            float total = 0.0f;
            for (uint32_t k = 1; k < bins; k++)
            {
                total += s.power(k);
            }
            const bool sound = total > 1e-6f;
            if (sound)
            {
                if (++side.hops % block_hops == 0)
                {
                    side.block = (side.block + 1) % blocks;
                    std::fill(side.quietest[side.block], side.quietest[side.block] + bins, 1e9f);
                }
                for (uint32_t k = 0; k < bins; k++)
                {
                    side.smooth[k] += (s.power(k) - side.smooth[k]) * (side.hops < 8 ? 1.0f / side.hops : 0.12f);
                    float& quiet    = side.quietest[side.block][k];
                    quiet           = std::min(quiet, side.smooth[k]);
                }
            }

            float noise[bins];
            float noise_total = 0.0f;
            for (uint32_t k = 0; k < bins; k++)
            {
                float quiet = 1e9f;
                for (uint32_t b = 0; b < blocks; b++)
                {
                    quiet = std::min(quiet, side.quietest[b][k]);
                }
                noise[k]     = quiet < 1e9f ? quiet * bias : 0.0f;
                noise_total += noise[k];
            }
            // the window keeps a quarter of the power, and the spectrum counts it size / 2 times
            constexpr float most = loudest * loudest * window * 0.25f * size * 0.5f;
            const float scale    = noise_total > most ? most / noise_total : 1.0f;

            // a recording can start in the middle of a word, trust the noise as the first second goes by
            const float trust = std::clamp((static_cast<float>(side.hops) - 40.0f) / 160.0f, 0.0f, 1.0f);

            float wanted[bins];
            for (uint32_t k = 0; k < bins; k++)
            {
                const float n     = noise[k] * scale * over + 1e-12f;
                const float after = std::min(s.power(k) / n, 1e4f);
                const float prior = std::max(0.96f * side.before[k] + 0.04f * std::max(after - 1.0f, 0.0f), 0.003f);
                const float share = prior / (1.0f + prior);
                const float g     = std::min(share * std::exp(0.5f * expint(share * after)), 1.0f);
                side.before[k]    = g * g * after;
                wanted[k]         = std::max(g, lowest);
            }
            for (uint32_t k = 0; k < bins; k++)
            {
                const float left  = wanted[k > 0 ? k - 1 : 0], right = wanted[std::min(k + 1, bins - 1)];
                const float g     = std::max(wanted[k] * 0.5f + (left + right) * 0.25f, wanted[k] * 0.8f);
                side.gain[k]      = enabled ? 1.0f + (g - 1.0f) * trust : 1.0f;
                s.re[k]          *= side.gain[k];
                s.im[k]          *= side.gain[k];
            }

            s.inverse(frame);
            for (uint32_t i = 0; i < window; i++)
            {
                side.overlap[i] += frame[i] * shape.value[i];
            }
            for (uint32_t i = 0; i < hop; i++)
            {
                out[i * channels] = side.overlap[i];
            }
            std::copy(side.overlap + hop, side.overlap + window, side.overlap);
            std::fill(side.overlap + latency, side.overlap + window, 0.0f);
        }

        Side sides[channels];
        float waiting[latency][channels] = {};
        uint32_t position                = 0;
    };
}
