/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "../math/vector4.h"
#include <string>
#include <tuple>

namespace spartan { class Entity; }
namespace spartan::math { class Vector2; class Vector3; }

namespace spartan::world_map
{
    // Overlay sections are zero-based, measured from the start of the spline.
    void SetRoadOverlay(bool enabled, float section_metres);
    void SetRoadHighlight(const std::string& road_id, int section, bool highlighted);
    // Decimal spline ID (empty if unavailable), arc length, distance to centreline and road width in metres.
    std::tuple<std::string, float, float, float> GetNearestRoad(const math::Vector3& position);

    struct Palette
    {
        math::Vector4 ocean, building, outline, main, road, muted, highlight;
        math::Vector4 terrain = {1.0f, 1.0f, 1.0f, 1.0f}; // tints the relief
        math::Vector4 river   = {0.25f, 0.68f, 1.0f, 1.0f};
    };

    bool IsOpen();
    void SetOpen(bool enabled, bool pause = true);
    std::tuple<Entity*, bool> GetFocus();
    std::tuple<float, float, float, float> GetBounds();

    // A HUD-relative rectangle (x, y, width, height), centre in world XZ, unit up direction and pixels per metre.
    // Project, Unproject and DrawRoute use the most recent surface in the same frame.
    // A fade above zero makes the map a disc that dissolves over that fraction of its radius, routes included.
    bool DrawSurface(const math::Vector4& rect, const math::Vector2& center, const math::Vector2& direction,
                     float scale, float ui_scale, const Palette& colors, float fade = 0.0f);
    std::tuple<float, float> Project(float x, float z);
    std::tuple<float, float> Unproject(float x, float y);
    std::tuple<float, bool> DrawRoute(const math::Vector2& position, const math::Vector2& destination,
                                     float arrival_radius, float ui_scale, const math::Vector4& color);
    void Clear();
}
