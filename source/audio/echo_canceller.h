/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ======
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
//=================

namespace spartan
{
    // With speakers the microphone also records the game, delayed and coloured by the room. This learns that path from
    // the clean game audio and takes it out of the microphone, what is left is the voice. One instance per recording,
    // it is over a megabyte so keep it on the heap. The output is one packet late.
    class EchoCanceller
    {
    public:
        static constexpr uint32_t packet_frames = 960; // 20 ms at 48 kHz
        static constexpr uint32_t channels      = 2;

        // interleaved stereo, a full packet of both. Returns the rms of the echo found in the microphone
        float Process(const float* game, float* microphone)
        {
            newest = (newest + partitions - 1) % partitions;
            for (uint32_t c = 0; c < channels; c++)
            {
                std::memmove(played[c], played[c] + packet_frames, (size - packet_frames) * sizeof(float));
                for (uint32_t i = 0; i < packet_frames; i++)
                {
                    played[c][size - packet_frames + i] = game[i * channels + c];
                }
                forward(played[c], history[c][newest]);
            }

            // what the game put into every frequency over the length of the room, and the louder recent part of it
            for (uint32_t k = 0; k < bins; k++)
            {
                float total = 0.0f, recent = 0.0f, weight = 1.0f;
                for (uint32_t p = 0; p < partitions; p++, weight *= 0.7f)
                {
                    const uint32_t at = (newest + p) % partitions;
                    const float power = history[0][at].power(k) + history[1][at].power(k);
                    total  += power;
                    recent += power * weight;
                }
                game_total[k]  = total;
                game_recent[k] = recent;
            }

            // most microphones are one capsule on two channels
            bool same = true;
            for (uint32_t i = 0; i < packet_frames && same; i++)
            {
                same = microphone[i * channels] == microphone[i * channels + 1];
            }

            float loudest = 0.0f;
            for (uint32_t m = 0; m < (same ? 1u : channels); m++)
            {
                loudest = std::max(loudest, clean(paths[m], microphone + m));
            }
            if (same)
            {
                for (uint32_t i = 0; i < packet_frames; i++)
                {
                    microphone[i * channels + 1] = microphone[i * channels];
                }
            }
            return loudest;
        }

    private:
        static constexpr uint32_t size       = 2048;
        static constexpr uint32_t bins       = size / 2 + 1;
        static constexpr uint32_t partitions = 18; // 360 ms, the device latency and the room

        struct Spectrum
        {
            float re[bins] = {};
            float im[bins] = {};

            float power(uint32_t k) const
            {
                return re[k] * re[k] + im[k] * im[k];
            }
        };

        // from both game channels to one microphone channel. The learning filter is always free to follow, the one in use
        // only takes over what proved better, so a voice cannot spoil it and a wrong start cannot last
        struct Path
        {
            Spectrum learning[channels][partitions];
            Spectrum used[channels][partitions];
            float leftover[bins] = {}; // echo power that survives the filter, per power of game audio
            float error_learning = 0.0f;
            float error_used     = 0.0f;
            float heard          = 0.0f;
            float voice          = 0.0f; // 1 while somebody speaks
            uint32_t better      = 0;
            uint32_t worse       = 0;
            uint32_t harmful     = 0;
            uint32_t constrained = 0;
            uint32_t packets     = 0;
            float previous[packet_frames] = {};
            float overlap[packet_frames]  = {};
        };

        struct Tables
        {
            float cosine[size / 2];
            float sine[size / 2];
            float window[packet_frames * 2];
            uint32_t reversed[size];

            Tables()
            {
                constexpr double pi = 3.14159265358979323846;
                for (uint32_t i = 0; i < size / 2; i++)
                {
                    cosine[i] = static_cast<float>(std::cos(2.0 * pi * i / size));
                    sine[i]   = static_cast<float>(-std::sin(2.0 * pi * i / size));
                }
                for (uint32_t i = 0; i < packet_frames * 2; i++)
                {
                    window[i] = static_cast<float>(std::sin(pi * (i + 0.5) / (packet_frames * 2)));
                }
                for (uint32_t i = 0, j = 0; i < size; i++)
                {
                    reversed[i] = j;
                    uint32_t bit = size >> 1;
                    for (; j & bit; bit >>= 1)
                    {
                        j ^= bit;
                    }
                    j |= bit;
                }
            }
        };

        static const Tables& tables()
        {
            static const Tables instance;
            return instance;
        }

        // in place, the input is already in bit reversed order
        static void transform(float* re, float* im)
        {
            const Tables& t = tables();
            for (uint32_t half = 1, stride = size / 2; half < size; half *= 2, stride /= 2)
            {
                for (uint32_t start = 0; start < size; start += half * 2)
                {
                    for (uint32_t i = 0; i < half; i++)
                    {
                        const float c  = t.cosine[i * stride], s = t.sine[i * stride];
                        const uint32_t a = start + i, b = a + half;
                        const float r  = re[b] * c - im[b] * s;
                        const float q  = re[b] * s + im[b] * c;
                        re[b] = re[a] - r;
                        im[b] = im[a] - q;
                        re[a] += r;
                        im[a] += q;
                    }
                }
            }
        }

        static void forward(const float* samples, Spectrum& out)
        {
            const Tables& t = tables();
            float re[size], im[size] = {};
            for (uint32_t i = 0; i < size; i++)
            {
                re[t.reversed[i]] = samples[i];
            }
            transform(re, im);
            std::copy(re, re + bins, out.re);
            std::copy(im, im + bins, out.im);
        }

        static void inverse(const Spectrum& in, float* samples)
        {
            const Tables& t = tables();
            float re[size], im[size];
            for (uint32_t k = 0; k < size; k++)
            {
                const bool mirrored = k >= bins;
                re[t.reversed[k]] = mirrored ? in.re[size - k] : in.re[k];
                im[t.reversed[k]] = mirrored ? in.im[size - k] : -in.im[k]; // conjugate in, so the forward transform inverts
            }
            transform(re, im);
            for (uint32_t i = 0; i < size; i++)
            {
                samples[i] = re[i] / size;
            }
        }

        void estimate(const Spectrum (&filter)[channels][partitions], float* echo) const
        {
            Spectrum sum;
            for (uint32_t c = 0; c < channels; c++)
            {
                for (uint32_t p = 0; p < partitions; p++)
                {
                    const Spectrum& x = history[c][(newest + p) % partitions];
                    const Spectrum& w = filter[c][p];
                    for (uint32_t k = 0; k < bins; k++)
                    {
                        sum.re[k] += x.re[k] * w.re[k] - x.im[k] * w.im[k];
                        sum.im[k] += x.re[k] * w.im[k] + x.im[k] * w.re[k];
                    }
                }
            }
            float samples[size];
            inverse(sum, samples);
            std::copy(samples + size - packet_frames, samples + size, echo);
        }

        float clean(Path& path, float* microphone)
        {
            float echo_used[packet_frames], echo_learning[packet_frames], error[size] = {}, residual[packet_frames];
            estimate(path.used, echo_used);
            estimate(path.learning, echo_learning);

            float power_heard = 0.0f, power_echo = 0.0f, power_used = 0.0f, power_learning = 0.0f;
            for (uint32_t i = 0; i < packet_frames; i++)
            {
                const float heard = microphone[i * channels];
                residual[i]       = heard - echo_used[i];
                float& e          = error[size - packet_frames + i];
                e                 = heard - echo_learning[i];
                power_heard      += heard * heard;
                power_echo       += echo_used[i] * echo_used[i];
                power_used       += residual[i] * residual[i];
                power_learning   += e * e;
            }

            // learn from what the learning filter still gets wrong, each frequency at its own pace
            Spectrum wrong;
            forward(error, wrong);
            for (uint32_t c = 0; c < channels; c++)
            {
                for (uint32_t p = 0; p < partitions; p++)
                {
                    const Spectrum& x = history[c][(newest + p) % partitions];
                    Spectrum& w       = path.learning[c][p];
                    for (uint32_t k = 0; k < bins; k++)
                    {
                        const float step = 0.7f / (game_total[k] + 0.02f);
                        w.re[k] += step * (x.re[k] * wrong.re[k] + x.im[k] * wrong.im[k]);
                        w.im[k] += step * (x.re[k] * wrong.im[k] - x.im[k] * wrong.re[k]);
                    }
                }

                // a partition covers one packet of delay, keep its tail from wrapping around. One per packet is enough
                Spectrum& w = path.learning[c][path.constrained];
                float response[size];
                inverse(w, response);
                std::fill(response + packet_frames, response + size, 0.0f);
                forward(response, w);
            }
            path.constrained = (path.constrained + 1) % partitions;

            path.error_used     += (power_used - path.error_used) * 0.25f;
            path.error_learning += (power_learning - path.error_learning) * 0.25f;
            path.heard          += (power_heard - path.heard) * 0.25f;
            path.better = path.error_learning < std::min(path.error_used, path.heard) * 0.85f ? path.better + 1 : 0;
            path.worse  = path.error_learning > path.error_used * 1.6f ? path.worse + 1 : 0;
            if (path.better >= 3)
            {
                std::memcpy(path.used, path.learning, sizeof(path.used));
                path.error_used = path.error_learning;
                path.better     = 0;
            }
            else if (path.worse >= 5)
            {
                std::memcpy(path.learning, path.used, sizeof(path.used));
                path.error_learning = path.error_used;
                path.worse          = 0;
            }

            // with headphones there is nothing to take out, a filter that adds sound has only learned from the voice
            path.harmful = path.error_used > path.heard * 1.05f ? path.harmful + 1 : 0;
            if (path.harmful >= 5)
            {
                std::memset(path.used, 0, sizeof(path.used));
                std::memset(path.learning, 0, sizeof(path.learning));
                for (uint32_t i = 0; i < packet_frames; i++)
                {
                    residual[i] = microphone[i * channels];
                }
                path.error_used = path.error_learning = path.heard;
                path.harmful    = 0;
                power_used      = power_heard;
                power_echo      = 0.0f;
            }

            // when the filter accounts for nearly everything there is no voice, what is left is the echo it cannot reach
            suppress(path, residual, microphone, power_used < power_heard * 0.35f);
            return std::sqrt(power_echo / packet_frames);
        }

        // speakers distort and rooms move, so some echo survives the filter. Turn down the frequencies that hold no more than
        // the game usually leaves behind. Only while nobody speaks, a voice with frequencies missing sounds like a bad phone
        // line and it covers the trace of echo anyway
        void suppress(Path& path, const float* residual, float* out, bool explained)
        {
            const Tables& t = tables();
            float frame[size] = {};
            for (uint32_t i = 0; i < packet_frames; i++)
            {
                frame[i]                 = path.previous[i] * t.window[i];
                frame[i + packet_frames] = residual[i] * t.window[i + packet_frames];
                path.previous[i]         = residual[i];
            }
            Spectrum s;
            forward(frame, s);

            const bool first = path.packets < 10;
            path.packets     = std::min(path.packets + 1, 10u);
            float gain[bins];

            // a voice stands well above what the game leaves behind
            float total = 0.0f, expected = 0.0f;
            for (uint32_t k = 5; k < 340; k++) // 120 Hz to 8 kHz
            {
                total    += s.power(k);
                expected += path.leftover[k] * game_recent[k];
            }
            const float above = total > 0.002f ? total / (expected + 1e-9f) : 0.0f;
            path.voice        = std::max(std::clamp((above - 2.5f) / 3.5f, 0.0f, 1.0f), path.voice * 0.8f);
            for (uint32_t k = 0; k < bins; k++)
            {
                // neighbours together, one bin alone jumps around
                float power = 0.0f, game = 0.0f;
                for (uint32_t j = k > 2 ? k - 2 : 0; j <= std::min(k + 2, bins - 1); j++)
                {
                    power += s.power(j);
                    game  += game_recent[j];
                }
                const float ratio = power / (game + 0.05f);
                float& leftover   = path.leftover[k];
                if (game > 0.05f)
                {
                    // follows the peaks of the echo, and barely moves up during a voice so a long sentence does not count as one
                    const float rate = explained ? (ratio > leftover ? 0.15f : 0.02f) : (ratio > leftover ? (path.voice > 0.5f ? 0.0005f : 0.004f) : 0.05f);
                    leftover         = first ? std::max(leftover, ratio) : leftover + (ratio - leftover) * rate;
                }
                const float echo = leftover * game * over;
                gain[k] = std::sqrt(std::max(1.0f - echo / (power + 1e-9f), floor));
                gain[k] += (1.0f - gain[k]) * path.voice;
            }
            for (uint32_t k = 0; k < bins; k++)
            {
                s.re[k] *= gain[k];
                s.im[k] *= gain[k];
            }
            inverse(s, frame);
            for (uint32_t i = 0; i < packet_frames; i++)
            {
                out[i * channels] = path.overlap[i] + frame[i] * t.window[i];
                path.overlap[i]   = frame[i + packet_frames] * t.window[i + packet_frames];
            }
        }

        static constexpr float over  = 3.0f;    // music peaks above what the leftover has seen
        static constexpr float floor = 0.0025f; // -26 db

        float played[channels][size] = {};
        Spectrum history[channels][partitions];
        float game_total[bins]  = {};
        float game_recent[bins] = {};
        uint32_t newest         = 0;
        Path paths[channels];
    };
}
