/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ============
#include "mcp_commands.h"
#include <string>
//=======================

// every group of commands owns one file, mcp_commands_<group>.cpp, and its Register lists the names it answers to.
// a new command touches only its group, a new group is one line here and one in RegisterMcpCommands
namespace spartan
{
    namespace mcp_engine      { void Register(); }
    namespace mcp_diagnostics { void Register(); }
    namespace mcp_camera      { void Register(); }
    namespace mcp_world       { void Register(); }
    namespace mcp_splines     { void Register(); }
    namespace mcp_roads       { void Register(); }
    namespace mcp_districts   { void Register(); }
    namespace mcp_terrain     { void Register(); }
    namespace mcp_spatial     { void Register(); }
    namespace mcp_entities    { void Register(); }
    namespace mcp_components  { void Register(); }
    namespace mcp_creation    { void Register(); }
    namespace mcp_prefabs     { void Register(); }
    namespace mcp_resources   { void Register(); }
    namespace mcp_materials   { void Register(); }
    namespace mcp_mesh        { void Register(); }
    namespace mcp_mesh_raw    { void Register(); }
    namespace mcp_car         { void Register(); }

    // the parts context_snapshot puts together
    namespace mcp_camera   { std::string command_camera_snapshot(); }
    namespace mcp_world    { std::string command_world_summary(); }
    namespace mcp_entities { std::string command_selection_get(); }
}
