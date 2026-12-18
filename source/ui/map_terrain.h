/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../math/vector2.h"

namespace spartan
{
    class RHI_Texture;

    namespace map_terrain
    {
        void Update();
        void Clear();

        // Both map views share this image. UV (0, 0) is the minimum world XZ.
        RHI_Texture* GetTexture();
        math::Vector2 GetMin();
        math::Vector2 GetMax();
    }
}
