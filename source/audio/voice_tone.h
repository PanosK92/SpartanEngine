/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ==============
#include <algorithm>
#include <cmath>
#include <cstdint>
#include "voice_filter.h"
//=========================

namespace spartan
{
    // A microphone that stands far away, off to the side or on a desk makes a voice boxy and dull. This compares the
    // voice with the balance of a close microphone and corrects the honk, the clarity, the air and the warmth. It learns only from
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
            filters[2].high_shelf(6000.0f, gain_db[2]);
            filters[3].low_shelf(190.0f, gain_db[3]);
            filters[4].high_shelf(10000.0f, gain_db[4]);

            const float target = speech && enabled ? 1.0f : 0.0f;
            for (uint32_t i = 0; i < frames; i++)
            {
                amount += (target - amount) * (target > amount ? 0.0021f : 0.0003f); // 10 ms, 70 ms
                for (uint32_t c = 0; c < channels; c++)
                {
                    float& sample = voice[i * channels + c];
                    float shaped  = sample;
                    for (VoiceFilter& filter : filters)
                    {
                        shaped = filter.run(shaped, c);
                    }
                    sample += (shaped - sample) * amount;
                }
            }
        }

    private:
        static constexpr uint32_t bands = 5;

        // a close voice against its own 300 to 900 hz, in db
        static constexpr float balance[bands] = { -11.0f, -11.0f, -9.0f, 3.0f, -14.0f };
        static constexpr float lowest[bands]  = { -10.0f, -4.0f, -6.0f, -4.0f, -4.0f };
        static constexpr float highest[bands] = { 1.0f, 9.0f, 12.0f, 6.0f, 9.0f };
        static constexpr float strength       = 1.1f; // the filters overlap less than the bands they are measured in

        void learn(const float* voice, uint32_t frames, bool speech)
        {
            if (!ready)
            {
                ears[0].band_pass(520.0f, 0.87f);
                ears[1].band_pass(1400.0f, 2.3f);
                ears[2].band_pass(3600.0f, 2.1f);
                ears[3].band_pass(6700.0f, 1.7f);
                ears[4].band_pass(140.0f, 0.9f);
                ears[5].high_pass(9500.0f, 0.71f);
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

        VoiceFilter filters[bands];
        VoiceFilter ears[bands + 1];
        float average[bands + 1] = {};
        float gain_db[bands]     = {};
        float loudest            = 0.0f;
        float heard              = 0.0f;
        float amount             = 0.0f;
        bool ready               = false;
    };
}
