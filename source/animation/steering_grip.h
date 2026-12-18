/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../math/vector3.h"
#include <algorithm>
#include <cmath>

namespace spartan::steering_grip
{
    // The palm rises from the wrist towards the knuckles at 49 degrees in the
    // column frame. Pivot at the grip so the fingers stay on the rotating rim.
    constexpr float cosine   = 0.65605903f;
    constexpr float sine     = 0.75470958f;
    constexpr float along    = 0.058f;
    constexpr float depth    = 0.022f;
    // Roll the entire grip about the local rim tangent, including the wrist
    // target. The pads stay on the tube as the nails turn behind it.
    constexpr float roll_cos = 0.89100652f;
    constexpr float roll_sin = 0.45399050f;

    inline math::Vector3 palm_up(const math::Vector3& axis, const math::Vector3& radial)
    {
        return radial * roll_cos + axis * roll_sin;
    }

    inline math::Vector3 palm_direction(const math::Vector3& axis, const math::Vector3& radial, float side)
    {
        const math::Vector3 tangent = math::Vector3::Cross(axis, radial) * side;
        return tangent * sine + (radial * roll_sin - axis * roll_cos) * cosine;
    }

    // Rim coordinates at contact: x away from the driver, y radially out,
    // z along the rim towards the thumb. In the bind pose the thumb is at -Z.
    inline math::Vector3 knuckle(const math::Vector3& from_wrist, float side, float tube)
    {
        const float x = side * from_wrist.x - along;
        const float u = x * cosine + from_wrist.z * sine;
        const float v = from_wrist.y + tube + depth;
        return { u * roll_cos - v * roll_sin, u * roll_sin + v * roll_cos, x * sine - from_wrist.z * cosine };
    }

    inline math::Vector3 bind_direction(const math::Vector3& d, float side)
    {
        const float x = d.x * roll_cos + d.y * roll_sin;
        return { side * (x * cosine + d.z * sine), d.y * roll_cos - d.x * roll_sin, x * sine - d.z * cosine };
    }

    // Inset from the tangent at the palm. Rationalise r - sqrt(r^2 - z^2)
    // so the nearly straight sides of a wheel retain small offsets.
    inline float rim_inset(float radius, float z)
    {
        if (std::abs(z) >= radius)
            return radius;
        const float z2 = z * z;
        return z2 / (radius + std::sqrt(std::max(0.0f, radius * radius - z2)));
    }

    inline math::Vector3 wrap(const math::Vector3& p, float radius, float tube, bool thumb, int joint)
    {
        // Each digit touches a different cross-section of the wheel. Take the
        // tangent from this joint to the tube expanded by the thickness of its pad.
        constexpr float pads[]       = { 0.0115f, 0.0095f, 0.007f };
        const float x = p.x;
        const float y = p.y + rim_inset(radius, p.z);
        const float r = tube + (thumb ? 0.014f : pads[joint]);
        const float h = std::sqrt(std::max(0.0f, x * x + y * y - r * r));
        const float turn = thumb ? -r : r;
        math::Vector3 direction(turn * y - h * x, -turn * x - h * y, 0.0f);
        direction.Normalize();
        if (thumb)
        {
            // Oppose the fingers on the driver's side, reaching up to the index.
            constexpr float reach[] = { 0.84f, 0.57f, 0.20f };
            const float z = reach[joint];
            direction *= std::sqrt(1.0f - z * z);
            direction.z = z;
        }
        if (joint == 2)
        {
            // The opposing thumb flexes 12 degrees into the rim and the
            // longer fingers curl 16 degrees in the other direction.
            const float c = thumb ? 0.97814760f : 0.96126170f;
            const float s = thumb ? -0.20791169f : 0.27563736f;
            direction = { c * direction.x + s * direction.y, c * direction.y - s * direction.x, direction.z };
        }
        return direction;
    }
}
