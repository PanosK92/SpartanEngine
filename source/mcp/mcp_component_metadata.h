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
#include <vector>
//==============================

// what a component's properties are and what they accept
namespace spartan::mcp_components
{
    struct ComponentMetadata
    {
        std::string property;
        std::string member;
        std::string type;
        bool writable = true;
        std::string unit;
        std::string range;
        std::string enum_values;
        std::vector<std::string> side_effects;
        std::string read_only_reason;
        std::string recommended_default;
        std::string note;
    };

    std::string component_types_json();
    std::string component_metadata_to_json(const ComponentMetadata& metadata);
    void apply_common_member_metadata(ComponentMetadata& metadata);
    std::string component_properties_to_json(Component* component);
    std::string editable_properties_json(ComponentType type);
    std::string component_actions_json(const ComponentType type);
    std::string component_property_metadata_json(ComponentType type);
}
