/*
Copyright(c) 2015-2027 Panos Karabelas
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
    // What a radio studio does to a voice that is already clean and level. It takes out the thumps of a close microphone
    // and the boxy part, softens sharp "s" sounds, and holds the peaks with a compressor so the limiter rarely has to.
    class VoiceFinish
    {
    public:
        static constexpr uint32_t channels = 2;

        // interleaved stereo
        void Process(float* voice, uint32_t frames, bool enabled)
        {
            if (!ready)
            {
                filters[0].high_pass(72.0f, 0.54f); // two in a row, a bump of the stand is louder than the voice
                filters[4].high_pass(72.0f, 1.31f);
                filters[1].peak(330.0f, 0.9f, -3.0f);
                filters[2].all_pass(180.0f, 0.5f); // a deep voice peaks to one side, this evens it out like a radio station does
                filters[3].all_pass(420.0f, 0.5f);
                // at this q the two halves add up to the whole voice, with one of them upside down
                body.low_pass(5200.0f, 0.5f);
                sharp.high_pass(5200.0f, 0.5f);
                ready = true;
            }

            for (uint32_t i = 0; i < frames; i++)
            {
                float* v = voice + i * channels;
                float shaped[channels], hiss[channels], power = 0.0f, power_hiss = 0.0f;
                for (uint32_t c = 0; c < channels; c++)
                {
                    shaped[c] = v[c];
                    for (VoiceFilter& filter : filters)
                    {
                        shaped[c] = filter.run(shaped[c], c);
                    }
                    power      = std::max(power, shaped[c] * shaped[c]);
                    hiss[c]    = -sharp.run(shaped[c], c);
                    shaped[c]  = body.run(shaped[c], c);
                    power_hiss = std::max(power_hiss, hiss[c] * hiss[c]);
                }

                // an "s" is sharp against the voice around it, not only loud
                level_hiss       += (power_hiss - level_hiss) * (power_hiss > level_hiss ? 0.12f : 0.0012f); // a hard "t" is over in 2 ms
                level_voice      += (power - level_voice) * 0.0001f;
                const float above = 10.0f * std::log10((level_hiss + 1e-9f) / (level_voice * 0.09f + 1e-6f));
                const float soft  = std::pow(10.0f, -std::clamp(above * 0.85f, 0.0f, 18.0f) / 20.0f);

                // gentle above the threshold, with a soft knee
                level             += (power - level) * (power > level ? 0.004f : 0.0006f); // 5 ms, 35 ms
                const float over   = 10.0f * std::log10(level + 1e-9f) - threshold;
                const float bend   = std::clamp(over + knee, 0.0f, 2.0f * knee);
                const float target = (over > knee ? over : bend * bend / (4.0f * knee)) * (1.0f / ratio - 1.0f);
                gain_db           += (target - gain_db) * (target < gain_db ? 0.003f : 0.0001f); // 7 ms, 200 ms
                const float gain   = std::pow(10.0f, (gain_db + makeup) / 20.0f);

                amount += ((enabled ? 1.0f : 0.0f) - amount) * 0.002f;
                for (uint32_t c = 0; c < channels; c++)
                {
                    const float finished = (shaped[c] + hiss[c] * soft) * gain;
                    v[c]                += (finished - v[c]) * amount;
                }
            }
        }

    private:
        static constexpr float threshold = -25.0f; // db
        static constexpr float knee      = 5.0f;
        static constexpr float ratio     = 3.0f;
        static constexpr float makeup    = 10.0f;

        VoiceFilter filters[5];
        VoiceFilter body;
        VoiceFilter sharp;
        float level       = 0.0f;
        float level_hiss  = 0.0f;
        float level_voice = 0.0f;
        float gain_db     = 0.0f;
        float amount      = 1.0f;
        bool ready        = false;
    };
}
