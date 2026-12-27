/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===================
#include "mcp_commands_common.h"
#include <string>
//==============================

// setting one named property on a component
namespace spartan::mcp_components
{
    bool set_component_property(ComponentType type, Component* component, const std::string& property, const std::string& value, std::string& error);
}
