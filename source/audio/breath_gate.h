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
#include <cstdlib>
//=================

namespace spartan
{
    // Takes the breathing between words out of the microphone. A voice has a pitch and a breath is only noise, so the
    // microphone stays open around pitched sound. Everywhere else it fades down to the level of the room and no further,
    // silence there would sound chopped. An "s" is noise too, but it is brighter than a breath and sits next to a vowel.
    // Everything comes out look_ahead late, so a word can open the
    // microphone before its first consonant.
    class BreathGate
    {
    public:
        static constexpr uint32_t channels   = 2;
        static constexpr uint32_t look_ahead = 7680; // 160 ms at 48 kHz

        // interleaved stereo. The game and the echo level only pass through, to stay in step with the voice. It listens to the
        // voice before the noise was taken out, and goes further below that room when it was. Returns false when there is no
        // voice in it
        bool Process(float* game, float* voice, const float* original, float& echo_rms, uint32_t frames, bool enabled, bool noise_removed)
        {
            const float echo_in = echo_rms;
            bool heard          = !enabled;
            for (uint32_t i = 0; i < frames; i++)
            {
                analyse(original + i * channels);

                // two steps in decibels, so a fade has no corner at either end
                const float target = enabled ? target_db - (noise_removed && !open ? beyond : 0.0f) : 0.0f;
                const float speed  = target > gain_db ? opening : closing;
                fade_db           += (target - fade_db) * speed;
                gain_db           += (fade_db - gain_db) * speed;
                const float gain   = std::exp(gain_db * 0.11513f);
                heard              = heard || open;

                Delayed& slot     = line[position];
                const Delayed out = slot;
                for (uint32_t c = 0; c < channels; c++)
                {
                    slot.game[c]            = game[i * channels + c];
                    slot.voice[c]           = voice[i * channels + c];
                    game[i * channels + c]  = out.game[c];
                    voice[i * channels + c] = out.voice[c] * gain;
                }
                slot.echo_rms = echo_in;
                echo_rms      = out.echo_rms;
                position      = (position + 1) % look_ahead;
            }
            return heard;
        }

    private:
        static constexpr uint32_t hop        = 480; // 10 ms
        static constexpr uint32_t decimation = 6;   // pitch is measured at 8 kHz
        static constexpr uint32_t window     = 320; // 40 ms
        static constexpr uint32_t lag_min    = 20;  // 400 Hz
        static constexpr uint32_t lag_max    = 123; // 65 Hz
        static constexpr uint32_t history    = 48;  // hops

        static constexpr uint32_t room_block  = 50; // hops
        static constexpr uint32_t room_blocks = 16; // the quietest moment of the last 8 seconds is the room

        static constexpr float deepest = 32.0f;     // db
        static constexpr float beyond  = 18.0f;     // db, with a clean voice the room is not heard next to it anyway
        static constexpr float opening = 0.00174f;  // 12 ms, twice
        static constexpr float closing = 0.00083f;  // 25 ms, twice

        struct Delayed
        {
            float game[channels]  = {};
            float voice[channels] = {};
            float echo_rms        = 0.0f;
        };

        struct Hop
        {
            bool voiced = false;
            bool bright = false;
            float power = 0.0f;
        };

        void analyse(const float* sample)
        {
            // one capsule on two channels adds up, a single connected input still gets through
            const float mono = (sample[0] + sample[1]) * 0.5f;

            low_cut    += 0.0129f * (mono - low_cut); // 100 Hz
            const float v = mono - low_cut;

            // two poles at 900 Hz, the pitch and its first harmonics
            low[0] += 0.111f * (v - low[0]);
            low[1] += 0.111f * (low[0] - low[1]);

            // butterworth high pass at 4 kHz, where an "s" lives and a breath fades out
            const float high = 0.6893f * (v - 2.0f * bright_in[0] + bright_in[1]) + 1.2796f * bright_out[0] - 0.4776f * bright_out[1];
            bright_in[1]  = bright_in[0];
            bright_in[0]  = v;
            bright_out[1] = bright_out[0];
            bright_out[0] = high;

            energy        += v * v;
            energy_bright += high * high;

            if (++phase % decimation == 0)
            {
                std::copy(pitch + 1, pitch + window + lag_max, pitch);
                pitch[window + lag_max - 1] = low[1];
            }
            if (phase == hop)
            {
                phase = 0;
                decide();
                energy = energy_bright = 0.0f;
            }
        }

        // how well the last 40 ms repeat themselves, 1 is a steady tone and noise stays below 0.4
        float periodicity(float& rms) const
        {
            const float* now = pitch + lag_max;
            float power      = 0.0f;
            for (uint32_t i = 0; i < window; i++)
            {
                power += now[i] * now[i];
            }
            rms = std::sqrt(power / window);

            float best = 0.0f;
            for (uint32_t lag = lag_min; lag < lag_max; lag++)
            {
                const float* before = now - lag;
                float cross = 0.0f, power_before = 0.0f;
                for (uint32_t i = 0; i < window; i++)
                {
                    cross        += now[i] * before[i];
                    power_before += before[i] * before[i];
                }
                best = std::max(best, cross / (std::sqrt(power * power_before) + 1e-9f));
            }
            return best;
        }

        void decide()
        {
            std::copy_backward(hops, hops + history - 1, hops + history);

            float rms_low       = 0.0f;
            const float pitched = periodicity(rms_low);
            const float rms     = std::sqrt(energy / hop);
            hops[0].power       = energy / hop;

            // a heavy breath can whistle, but it stays thin where a voice is full. A word can also start rough, before it
            // has a pitch, that is as loud down there as the voice itself. Far below the usual voice is only the room
            loudness += (rms * rms - loudness) * 0.4f;
            const bool full  = rms_low * rms_low > 0.25f * loudness;
            const bool tone  = pitched > 0.55f && rms_low > std::max(0.0006f, voice_level * 0.08f);
            const bool rough = voice_level > 0.0f && rms_low > voice_level * 0.6f;
            hops[0].voiced   = full && (tone || rough);
            hops[0].bright   = energy_bright > 0.4f * energy && rms > std::max(0.0006f, voice_level * 0.04f);
            if (full && tone)
            {
                voice_level += (rms_low - voice_level) * (rms_low > voice_level ? 0.2f : 0.004f);
            }

            // hop k was heard 10 * k ms ago, and its pitch is centred another 20 ms back. What comes out now was heard 160 ms ago
            const auto voiced_within = [this](int before_ms, int after_ms)
            {
                for (int k = 0; k + 1 < static_cast<int>(history); k++)
                {
                    const int ahead = 140 - 10 * k;
                    // one pitched hop alone is chance
                    if (ahead <= before_ms && ahead >= -after_ms && hops[k].voiced && (hops[k + 1].voiced || (k > 0 && hops[k - 1].voiced)))
                    {
                        return true;
                    }
                }
                return false;
            };
            // a gap this short is inside a word, like the "k" in "looks"
            int before = 1000, after = 1000;
            for (int k = 0; k < static_cast<int>(history); k++)
            {
                const int ahead = 140 - 10 * k;
                if (hops[k].voiced || hops[k].bright)
                {
                    (ahead >= 0 ? after : before) = std::min(ahead >= 0 ? after : before, std::abs(ahead));
                }
            }
            const bool consonant = hops[14].bright || hops[15].bright || hops[16].bright;
            open                 = voiced_within(80, 100) || (consonant && voiced_within(140, 300)) || before + after <= 180;

            // the loudest moment around what comes out now, or the fade would follow every ripple of the breath
            float loudest = 0.0f;
            for (uint32_t k = 11; k < 19; k++)
            {
                loudest = std::max(loudest, hops[k].power);
            }
            const float above_room = 10.0f * std::log10((loudest + 1e-10f) / (room() + 1e-10f)) - 4.0f;
            target_db              = open ? 0.0f : -std::clamp(above_room, 0.0f, deepest);
        }

        float room()
        {
            float now = 0.0f;
            for (uint32_t k = 0; k < 5; k++)
            {
                now += hops[k].power / 5;
            }
            // digital silence is a gap in the stream, not a quiet room
            if (++heard_hops > 5 && now > 1e-9f)
            {
                quietest[room_at] = std::min(quietest[room_at], now);
            }
            if (heard_hops % room_block == 0)
            {
                room_at           = (room_at + 1) % room_blocks;
                quietest[room_at] = 1.0f;
            }
            return *std::min_element(quietest, quietest + room_blocks);
        }

        Delayed line[look_ahead];
        uint32_t position = 0;

        float low_cut       = 0.0f;
        float low[2]        = {};
        float bright_in[2]  = {};
        float bright_out[2] = {};
        float energy        = 0.0f;
        float energy_bright = 0.0f;
        uint32_t phase      = 0;

        float pitch[window + lag_max] = {};
        Hop hops[history];
        float loudness    = 0.0f;
        float voice_level = 0.0f;
        float target_db   = 0.0f;
        float fade_db     = 0.0f;
        float gain_db     = 0.0f;
        bool open         = false;

        float quietest[room_blocks] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
        uint32_t room_at    = 0;
        uint32_t heard_hops = 0;
    };
}
