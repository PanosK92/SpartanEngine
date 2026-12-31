/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===========================
#include "pch.h"
#include "mcp_commands.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "../core/progress_tracker.h"
#include "../world/components/terrain.h"
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
//======================================

namespace spartan
{
    using namespace mcp_common;

    namespace
    {
        // every command the bridge answers, whichever layer it came from
        std::unordered_map<std::string, McpCommandHandler>& get_commands()
        {
            static std::unordered_map<std::string, McpCommandHandler> commands;
            return commands;
        }

        // placing or moving through the mcp is a drop, buildings that land near the ground cut a pad like an editor drag
        void conform_placed_entities(const std::string& command, const std::string& result)
        {
            static const std::unordered_set<std::string> placing =
            {
                "entity_set_transform",
                "entity_set_transform_batch",
                "entity_snap",
                "entity_clone",
                "entity_update",
                "prefab_load",
                "mesh_generate",
                "mesh_generate_batch",
                "mesh_raw_create",
                "render_set_mesh",
                "entity_create_primitive",
                "entity_create_primitive_batch"
            };
            if (!placing.count(command) || result.rfind("{\"ok\":true", 0) != 0)
            {
                return;
            }

            std::vector<uint64_t> ids;
            const std::string key = "\"id\":\"";
            for (size_t at = result.find(key); at != std::string::npos; at = result.find(key, at + key.size()))
            {
                const size_t start = at + key.size();
                const size_t end   = result.find('"', start);
                uint64_t id        = 0;
                if (end != std::string::npos && parse_uint64(result.substr(start, end - start), id) && id != 0)
                {
                    ids.push_back(id);
                }
            }

            if (!ids.empty())
            {
                Terrain::RequestConform(ids);
            }
        }
    }

    void RegisterMcpCommands()
    {
        mcp_engine::Register();
        mcp_diagnostics::Register();
        mcp_camera::Register();
        mcp_world::Register();
        mcp_splines::Register();
        mcp_roads::Register();
        mcp_districts::Register();
        mcp_terrain::Register();
        mcp_spatial::Register();
        mcp_entities::Register();
        mcp_components::Register();
        mcp_creation::Register();
        mcp_prefabs::Register();
        mcp_resources::Register();
        mcp_materials::Register();
        mcp_mesh::Register();
        mcp_mesh_raw::Register();
        mcp_car::Register();
    }

    void RegisterMcpCommand(const std::string& name, McpCommandHandler handler)
    {
        get_commands()[name] = std::move(handler);
    }

    void UnregisterMcpCommand(const std::string& name)
    {
        get_commands().erase(name);
    }

    std::string ExecuteMcpCommand(const McpRequest& request)
    {
        const auto command = get_commands().find(request.command);
        if (command == get_commands().end())
        {
            return json_error("unknown command");
        }

        const std::string result = command->second(request);
        conform_placed_entities(request.command, result);
        return result;
    }

    std::string GetMcpProgressSnapshot()
    {
        const auto display = ProgressTracker::GetDisplay();
        std::string json = "{\"ok\":true,\"loading\":" + json_bool(ProgressTracker::IsLoading());
        json += ",\"active_count\":" + std::to_string(display.active_count) + ",\"tasks\":[";
        constexpr const char* types[] = { "world", "download", "model", "terrain", "texture" };
        for (uint32_t i = 0; i < display.count; ++i)
        {
            const auto& task = display.tasks[i];
            if (i != 0)
            {
                json += ",";
            }
            json += "{\"id\":" + json_string(std::to_string(task.id));
            json += ",\"type\":" + json_string(types[static_cast<size_t>(task.type)]);
            json += ",\"title\":" + json_string(task.title);
            json += ",\"step\":" + json_string(task.step);
            json += ",\"detail\":" + json_string(task.detail);
            json += ",\"fraction\":" + (task.fraction < 0 ? std::string("null") : std::to_string(task.fraction));
            json += ",\"elapsed_seconds\":" + std::to_string(task.elapsed_seconds) + "}";
        }
        return json + "]}";
    }
}
