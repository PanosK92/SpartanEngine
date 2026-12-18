/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../rendering/renderer.h"

// Include after the platform XeSS header.
#ifdef _WIN32
namespace spartan::intel
{
    struct input_range_t
    {
        uint32_t width = 0, height = 0;
        uint32_t output_width = 0, output_height = 0;
        xess_2d_t minimum = {}, maximum = {};
        xess_quality_settings_t quality = XESS_QUALITY_SETTING_BALANCED;
        bool valid = false;
    };

    inline input_range_t input_range;

    // XeSS AA accepts only native input. Choose from the SDK's actual ranges
    // for the active fixed subrect. DRS keeps one quality across frames so
    // small fluctuations never cause a context rebuild.
    inline const input_range_t& query_input_range(xess_context_handle_t context, uint32_t render_width, uint32_t render_height, uint32_t output_width, uint32_t output_height)
    {
        const float scale = cvar_dynamic_resolution.GetValueAs<bool>() ? 1.0f : cvar_resolution_scale.GetValue();
        const uint32_t width  = Renderer::GetScaledDimension(render_width, scale);
        const uint32_t height = Renderer::GetScaledDimension(render_height, scale);
        if (input_range.width == width && input_range.height == height &&
            input_range.output_width == output_width && input_range.output_height == output_height)
            return input_range;

        input_range = {};
        if (!context || !render_width || !render_height || !output_width || !output_height)
            return input_range;

        input_range.width = width;
        input_range.height = height;
        input_range.output_width = output_width;
        input_range.output_height = output_height;
        const xess_2d_t output = { output_width, output_height };
        uint64_t best = std::numeric_limits<uint64_t>::max();
        for (auto quality : { XESS_QUALITY_SETTING_AA, XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS, XESS_QUALITY_SETTING_ULTRA_QUALITY,
                              XESS_QUALITY_SETTING_QUALITY, XESS_QUALITY_SETTING_BALANCED, XESS_QUALITY_SETTING_PERFORMANCE,
                              XESS_QUALITY_SETTING_ULTRA_PERFORMANCE })
        {
            xess_2d_t optimal = {}, minimum = {}, maximum = {};
            if (xessGetOptimalInputResolution(context, &output, quality, &optimal, &minimum, &maximum) != XESS_RESULT_SUCCESS)
                continue;

            // The renderer can clamp upwards to the minimum of an SDK mode.
            if (width > maximum.x || height > maximum.y || minimum.x > render_width || minimum.y > render_height)
                continue;
            const int64_t dx = static_cast<int64_t>(optimal.x) - width;
            const int64_t dy = static_cast<int64_t>(optimal.y) - height;
            const uint64_t distance = static_cast<uint64_t>(dx * dx + dy * dy);
            const uint64_t score = distance + ((width < minimum.x || height < minimum.y) ? (1ull << 62) : 0);
            if (score < best)
            {
                best = score;
                input_range.quality = quality;
                input_range.minimum = minimum;
                input_range.maximum = maximum;
                input_range.valid = true;
            }
        }
        if (input_range.valid)
        {
            SP_LOG_INFO("XeSS output %ux%u: quality %d for %ux%u, input range [%u,%u]x[%u,%u]",
                output_width, output_height, static_cast<int>(input_range.quality), width, height,
                input_range.minimum.x, input_range.maximum.x, input_range.minimum.y, input_range.maximum.y);
        }
        else
        {
            SP_LOG_WARNING("XeSS has no compatible mode for %ux%u -> %ux%u", width, height, output_width, output_height);
        }
        return input_range;
    }
}
#endif
