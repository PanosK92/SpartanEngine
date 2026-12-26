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
#include <vector>
//=================

namespace spartan
{
    // feedback delay network, 6 long taps for large-space character (tunnels, halls)
    class AudioReverb
    {
    public:
        // main thread, before the audio thread can process
        void Allocate()
        {
            m_left.assign(buffer_size, 0.0f);
            m_right.assign(buffer_size, 0.0f);
            m_write_pos = 0;
            m_wet       = -1.0f;
        }

        bool IsAllocated() const { return !m_left.empty(); }

        // audio thread, the wet mix glides so entering and leaving a space never clicks
        void Process(float* samples, int frames, bool enabled, float room_size, float decay, float wet, float sample_rate)
        {
            const float target = enabled ? wet : 0.0f;
            if (m_wet < 0.0f)
            {
                m_wet = target;
            }
            if (!enabled && m_wet < 1e-4f)
            {
                // the next space must not start with the echo of the last one
                if (m_dirty)
                {
                    std::fill(m_left.begin(), m_left.end(), 0.0f);
                    std::fill(m_right.begin(), m_right.end(), 0.0f);
                    m_dirty = false;
                }
                m_wet = 0.0f;
                return;
            }
            m_dirty = true;

            uint32_t delays[tap_count];
            const float room_scale = 0.3f + room_size * 0.7f;
            for (uint32_t d = 0; d < tap_count; ++d)
            {
                delays[d] = static_cast<uint32_t>(base_delays[d] * room_scale);
            }
            const float tap_gain = 1.0f / static_cast<float>(tap_count);
            const float feedback = decay * 0.85f;
            const float slew     = 1.0f - std::exp(-1.0f / (0.05f * std::max(sample_rate, 8000.0f)));

            for (int i = 0; i < frames; ++i)
            {
                m_wet += (target - m_wet) * slew;
                const float dry   = 1.0f - m_wet * 0.4f;
                const float dry_l = samples[2 * i];
                const float dry_r = samples[2 * i + 1];

                float reverb_l = 0.0f;
                float reverb_r = 0.0f;
                for (uint32_t d = 0; d < tap_count; ++d)
                {
                    reverb_l += m_left[(m_write_pos + buffer_size - delays[d]) % buffer_size] * tap_gain;
                    reverb_r += m_right[(m_write_pos + buffer_size - delays[d] - stereo_offset) % buffer_size] * tap_gain;
                }

                m_left[m_write_pos]  = dry_l + reverb_l * feedback;
                m_right[m_write_pos] = dry_r + reverb_r * feedback;
                m_write_pos          = (m_write_pos + 1) % buffer_size;

                samples[2 * i]     = dry_l * dry + reverb_l * m_wet;
                samples[2 * i + 1] = dry_r * dry + reverb_r * m_wet;
            }
        }

        // true while the network still holds sound
        bool IsActive() const { return m_dirty; }

        // silence has to last this long before the tail is over
        static constexpr uint32_t longest_delay = 13313 + 181;

    private:
        static constexpr uint32_t tap_count              = 6;
        static constexpr uint32_t base_delays[tap_count] = { 4799, 6907, 8893, 10007, 11903, 13313 };
        static constexpr uint32_t stereo_offset          = 181;
        static constexpr uint32_t buffer_size            = 48000; // ~1 second at 48khz

        std::vector<float> m_left;
        std::vector<float> m_right;
        uint32_t m_write_pos = 0;
        float m_wet          = -1.0f; // negative until the first block, which starts at the target
        bool m_dirty         = false;
    };
}
