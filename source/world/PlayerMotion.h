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
    // Clockwise from forward. Diagonals use rotated forward and backward captures.
    inline int direction(float right, float forward)
    {
        constexpr float octants_per_radian = 4.0f / 3.14159265f;
        return (static_cast<int>(std::round(std::atan2(right, forward) * octants_per_radian)) + 8) % 8;
    }

    // Recorded travel per second in metres, after scaling to the player skeleton.
    inline float speed(int octant, bool low, bool run)
    {
        const bool side = octant == 2 || octant == 6;
        const bool back = octant >= 3 && octant <= 5;
        if (low)
            return side ? 0.59f : back ? 0.70f : 0.96f;
        if (run)
            return side ? 1.52f : back ? 1.0f : 3.34f;
        return side ? 0.56f : back ? 0.64f : 1.30f;
    }
}
