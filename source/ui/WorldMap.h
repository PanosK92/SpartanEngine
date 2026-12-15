/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include <string>
#include <tuple>

namespace spartan::math { class Vector3; }

namespace spartan::world_map
{
    // Overlay sections are zero-based, measured from the start of the spline.
    void SetRoadOverlay(bool enabled, float section_metres);
    void SetRoadHighlight(const std::string& road_id, int section, bool highlighted);
    // Decimal spline ID (empty if unavailable), arc length, distance to centreline and road width in metres.
    std::tuple<std::string, float, float, float> GetNearestRoad(const math::Vector3& position);
    // First matching tag wins. A negative priority reserves an interactive destination badge at island scale.
    void SetPlaceTagStyle(const std::string& tag, const std::string& style, int priority);
    void SetPlaceVisible(const std::string& entity_name, bool visible);
    bool SetWaypoint(const std::string& entity_name);

    bool IsOpen();
    void HandleInput();
    void Tick(const std::string& title);
    void Clear();
}
