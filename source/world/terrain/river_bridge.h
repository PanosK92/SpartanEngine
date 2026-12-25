/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =================
#include <cstdint>
#include <functional>
#include <vector>
#include "../../math/vector2.h"
#include "../../math/vector3.h"
#include "../../rhi/vertex.h"
//============================

namespace spartan
{
    // The masonry under a road where it passes over a river: arches between two abutments, parapets and
    // wing walls. The road mesh stays the deck, this only fills what the river took away.
    struct RiverBridge
    {
        struct Frame
        {
            math::Vector3 position; // road surface at the centre line
            math::Vector2 direction;
            float half_width = 0.0f; // everything the road carries, up to the inner face of the parapet
        };

        std::vector<Frame> frames; // one per step, centred on the river
        float step      = 0.5f;
        float skew      = 0.0f;    // metres along the road per metre across it, keeps the piers in the current
        float opening   = 4.0f;    // half the length of the opening, along the road
        float level     = 0.0f;    // water
        float bed_drop  = 0.15f;   // road surface to the ground that used to carry it
        std::function<bool(float, float)> blocked; // where another road joins and a parapet would stand in the way

        // vertices are relative to origin
        bool Build(const math::Vector3& origin, std::vector<RHI_Vertex_PosTexNorTan>& vertices, std::vector<uint32_t>& indices) const;
    };
}
