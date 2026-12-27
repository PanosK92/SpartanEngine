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

// component members through the engine's own attributes
namespace spartan::mcp_components
{
    std::string component_member_names_json(Component* component);
    std::string component_members_to_json(Component* component);
    std::string component_member_metadata_json(Component* component);
    std::string component_member_properties_to_json(Component* component);
    bool set_component_member(Component* component, const std::string& property, const std::string& value, std::string& error);
}
