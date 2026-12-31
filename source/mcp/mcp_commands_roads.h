/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===================
#include "mcp_commands_common.h"
#include <string>
//==============================

// city blockouts connect their districts with the road command itself
namespace spartan::mcp_roads
{
    std::string command_spline_connect(const McpRequest& request);
}
