/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

namespace spartan::physics_step
{
    // One vehicle force update per scene step, also used by the standalone fixtures.
    inline constexpr unsigned hz = 1000;
    inline constexpr float seconds = 1.0f / hz;
}
