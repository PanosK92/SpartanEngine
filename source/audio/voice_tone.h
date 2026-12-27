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
//=================

namespace spartan
{
    // A microphone that stands far away, off to the side or on a desk makes a voice boxy and dull. This compares the
    // voice with the balance of a close microphone and corrects the honk, the clarity and the air. It learns only from
    // speech, and lets go between words so the hiss of the room is not raised.
    class VoiceTone
    {
    public:
        static constexpr uint32_t channels = 2;

        // interleaved stereo, speech is false when there is no voice in it
        void Process(float* voice, uint32_t frames, bool speech, bool enabled)
        {
            learn(voice, frames, speech);

            for (uint32_t b = 0; b < bands; b++)
            {
                const float measured = 10.0f * std::log10((average[b + 1] + 1e-12f) / (average[0] + 1e-12f));
                const float wanted   = heard > 0.0f ? (balance[b] - measured) * strength : 0.0f;
                const float goal     = std::clamp(wanted, lowest[b], highest[b]);
                // trust it more with every second of speech
                const float trusted  = goal * heard / (heard + 0.5f);
                gain_db[b]          += (trusted - gain_db[b]) * 0.08f;
            }
            filters[0].peak(1420.0f, 1.0f, gain_db[0]);
            filters[1].peak(4100.0f, 0.8f, gain_db[1]);
            filters[2].shelf(6000.0f, gain_db[2]);

            const float target = speech && enabled ? 1.0f : 0.0f;
            for (uint32_t i = 0; i < frames; i++)
            {
                amount += (target - amount) * (target > amount ? 0.0021f : 0.0003f); // 10 ms, 70 ms
                for (uint32_t c = 0; c < channels; c++)
                {
                    float& sample = voice[i * channels + c];
                    float shaped  = sample;
                    for (Filter& filter : filters)
                    {
                        shaped = filter.run(shaped, c);
                    }
                    sample += (shaped - sample) * amount;
                }
            }
        }

    private:
        static constexpr uint32_t bands = 3;

        // a close voice against its own 300 to 900 hz, in db
        static constexpr float balance[bands] = { -10.5f, -10.5f, -9.5f };
        static constexpr float lowest[bands]  = { -10.0f, -3.0f, -3.0f };
        static constexpr float highest[bands] = { 1.0f, 9.0f, 12.0f };
        static constexpr float strength       = 1.1f; // the filters overlap less than the bands they are measured in

        struct Filter
        {
            float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
            float z1[channels] = {};
            float z2[channels] = {};

            float run(float x, uint32_t c)
            {
                const float y = b0 * x + z1[c];
                z1[c]         = b1 * x - a1 * y + z2[c];
                z2[c]         = b2 * x - a2 * y;
                return y;
            }

            void set(float n0, float n1, float n2, float d0, float d1, float d2)
            {
                b0 = n0 / d0;
                b1 = n1 / d0;
                b2 = n2 / d0;
                a1 = d1 / d0;
                a2 = d2 / d0;
            }

            void peak(float hz, float q, float db)
            {
                const float a = std::pow(10.0f, db / 40.0f), w = hz * radians, alpha = std::sin(w) / (2.0f * q), c = -2.0f * std::cos(w);
                set(1.0f + alpha * a, c, 1.0f - alpha * a, 1.0f + alpha / a, c, 1.0f - alpha / a);
            }

            void shelf(float hz, float db)
            {
                const float a = std::pow(10.0f, db / 40.0f), w = hz * radians, c = std::cos(w), r = std::sqrt(2.0f * a) * std::sin(w);
                set(a * (a + 1.0f + (a - 1.0f) * c + r), -2.0f * a * (a - 1.0f + (a + 1.0f) * c), a * (a + 1.0f + (a - 1.0f) * c - r),
                    a + 1.0f - (a - 1.0f) * c + r, 2.0f * (a - 1.0f - (a + 1.0f) * c), a + 1.0f - (a - 1.0f) * c - r);
            }

            void pass(float hz, float q)
            {
                const float w = hz * radians, alpha = std::sin(w) / (2.0f * q);
                set(alpha, 0.0f, -alpha, 1.0f + alpha, -2.0f * std::cos(w), 1.0f - alpha);
            }
        };

        void learn(const float* voice, uint32_t frames, bool speech)
        {
            if (!ready)
            {
                ears[0].pass(520.0f, 0.87f);
                ears[1].pass(1400.0f, 2.3f);
                ears[2].pass(3600.0f, 2.1f);
                ears[3].pass(6700.0f, 1.7f);
                ready = true;
            }

            float power[bands + 1] = {};
            for (uint32_t i = 0; i < frames; i++)
            {
                const float mono = (voice[i * channels] + voice[i * channels + 1]) * 0.5f;
                for (uint32_t b = 0; b <= bands; b++)
                {
                    const float v = ears[b].run(mono, 0);
                    power[b]     += v * v / frames;
                }
            }

            // only what is about as loud as the voice usually is
            const float loudness = power[0] + power[1] + power[2] + power[3];
            loudest              = std::max(loudness, loudest * 0.998f);
            if (!speech || loudness < loudest * 0.01f || loudness < 1e-8f)
            {
                return;
            }

            // a plain average at first, then the last ten seconds of speech
            const float seconds = frames / 48000.0f;
            heard               = std::min(heard + seconds, 10.0f);
            for (uint32_t b = 0; b <= bands; b++)
            {
                average[b] += (power[b] - average[b]) * seconds / heard;
            }
        }

        static constexpr float radians = 6.2831853f / 48000.0f;

        Filter filters[bands];
        Filter ears[bands + 1];
        float average[bands + 1] = {};
        float gain_db[bands]     = {};
        float loudest            = 0.0f;
        float heard              = 0.0f;
        float amount             = 0.0f;
        bool ready               = false;
    };
}
