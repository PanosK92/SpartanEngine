/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ======
#include <cmath>
#include <cstdint>
//=================

namespace spartan
{
    // a second order filter for a stereo voice at 48 kHz
    struct VoiceFilter
    {
        static constexpr uint32_t channels = 2;
        static constexpr float radians     = 6.2831853f / 48000.0f;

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

        void high_shelf(float hz, float db)
        {
            const float a = std::pow(10.0f, db / 40.0f), w = hz * radians, c = std::cos(w), r = std::sqrt(2.0f * a) * std::sin(w);
            set(a * (a + 1.0f + (a - 1.0f) * c + r), -2.0f * a * (a - 1.0f + (a + 1.0f) * c), a * (a + 1.0f + (a - 1.0f) * c - r),
                a + 1.0f - (a - 1.0f) * c + r, 2.0f * (a - 1.0f - (a + 1.0f) * c), a + 1.0f - (a - 1.0f) * c - r);
        }

        void low_shelf(float hz, float db)
        {
            const float a = std::pow(10.0f, db / 40.0f), w = hz * radians, c = std::cos(w), r = std::sqrt(2.0f * a) * std::sin(w);
            set(a * (a + 1.0f - (a - 1.0f) * c + r), 2.0f * a * (a - 1.0f - (a + 1.0f) * c), a * (a + 1.0f - (a - 1.0f) * c - r),
                a + 1.0f + (a - 1.0f) * c + r, -2.0f * (a - 1.0f + (a + 1.0f) * c), a + 1.0f + (a - 1.0f) * c - r);
        }

        void band_pass(float hz, float q)
        {
            const float w = hz * radians, alpha = std::sin(w) / (2.0f * q);
            set(alpha, 0.0f, -alpha, 1.0f + alpha, -2.0f * std::cos(w), 1.0f - alpha);
        }

        // changes when each frequency arrives and not how loud it is
        void all_pass(float hz, float q)
        {
            const float w = hz * radians, alpha = std::sin(w) / (2.0f * q), c = -2.0f * std::cos(w);
            set(1.0f - alpha, c, 1.0f + alpha, 1.0f + alpha, c, 1.0f - alpha);
        }

        void low_pass(float hz, float q)
        {
            const float w = hz * radians, alpha = std::sin(w) / (2.0f * q), c = std::cos(w);
            set((1.0f - c) * 0.5f, 1.0f - c, (1.0f - c) * 0.5f, 1.0f + alpha, -2.0f * c, 1.0f - alpha);
        }

        void high_pass(float hz, float q)
        {
            const float w = hz * radians, alpha = std::sin(w) / (2.0f * q), c = std::cos(w);
            set((1.0f + c) * 0.5f, -1.0f - c, (1.0f + c) * 0.5f, 1.0f + alpha, -2.0f * c, 1.0f - alpha);
        }
    };
}
