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
    // a small fourier transform for real samples, the size is a power of two
    template <uint32_t size>
    struct VoiceSpectrum
    {
        static constexpr uint32_t bins = size / 2 + 1;

        float re[bins] = {};
        float im[bins] = {};

        float power(uint32_t k) const
        {
            return re[k] * re[k] + im[k] * im[k];
        }

        void forward(const float* samples)
        {
            const Tables& t = tables();
            float r[size], i[size] = {};
            for (uint32_t n = 0; n < size; n++)
            {
                r[t.reversed[n]] = samples[n];
            }
            transform(r, i);
            std::copy(r, r + bins, re);
            std::copy(i, i + bins, im);
        }

        void inverse(float* samples) const
        {
            const Tables& t = tables();
            float r[size], i[size];
            for (uint32_t k = 0; k < size; k++)
            {
                const bool mirrored = k >= bins;
                r[t.reversed[k]] = mirrored ? re[size - k] : re[k];
                i[t.reversed[k]] = mirrored ? im[size - k] : -im[k]; // conjugate in, so the forward transform inverts
            }
            transform(r, i);
            for (uint32_t n = 0; n < size; n++)
            {
                samples[n] = r[n] / size;
            }
        }

    private:
        struct Tables
        {
            float cosine[size / 2];
            float sine[size / 2];
            uint32_t reversed[size];

            Tables()
            {
                constexpr double pi = 3.14159265358979323846;
                for (uint32_t i = 0; i < size / 2; i++)
                {
                    cosine[i] = static_cast<float>(std::cos(2.0 * pi * i / size));
                    sine[i]   = static_cast<float>(-std::sin(2.0 * pi * i / size));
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
        static void transform(float* r, float* i)
        {
            const Tables& t = tables();
            for (uint32_t half = 1, stride = size / 2; half < size; half *= 2, stride /= 2)
            {
                for (uint32_t start = 0; start < size; start += half * 2)
                {
                    for (uint32_t n = 0; n < half; n++)
                    {
                        const float c    = t.cosine[n * stride], s = t.sine[n * stride];
                        const uint32_t a = start + n, b = a + half;
                        const float x    = r[b] * c - i[b] * s;
                        const float y    = r[b] * s + i[b] * c;
                        r[b] = r[a] - x;
                        i[b] = i[a] - y;
                        r[a] += x;
                        i[a] += y;
                    }
                }
            }
        }
    };
}
