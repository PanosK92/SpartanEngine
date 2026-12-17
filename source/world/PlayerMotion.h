/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <cmath>

namespace spartan::player_motion
{
    // Rig offsets in metres, shared by the body controller and scripted
    // cameras and grips. Imported characters face -Z in model space.
    inline constexpr float eye_up        = 0.092f;
    inline constexpr float eye_forward   = 0.092f;
    inline constexpr float portrait_back = 0.105f;
    inline constexpr float palm_along    = 0.078f;
    inline constexpr float palm_depth    = 0.018f;

    // Clockwise from forward. Diagonals use rotated forward and backward captures.
    inline int direction(float right, float forward)
    {
        constexpr float octants_per_radian = 4.0f / 3.14159265f;
        return (static_cast<int>(std::round(std::atan2(right, forward) * octants_per_radian)) + 8) % 8;
    }

    // Ground travel per second in metres at the baked clip cadence.
    inline float speed(int octant, bool low, bool run)
    {
        const bool side = octant == 2 || octant == 6;
        const bool back = octant >= 3 && octant <= 5;
        if (low)
            return side ? 0.59f : back ? 0.70f : 0.96f;
        if (run)
            return side ? 1.52f : back ? 1.0f : 3.34f;
        return side ? 0.56f : back ? 0.64f : 1.55f;
    }
}
