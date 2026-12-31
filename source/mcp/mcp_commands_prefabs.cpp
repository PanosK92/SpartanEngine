/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==========================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "../core/progress_tracker.h"
#include "../file_system/file_system.h"
#include "../world/entity.h"
#include "../world/game_ready.h"
#include "../world/prefab.h"
#include "../world/world.h"
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
//=====================================

// prefab files and making an entity game ready
namespace spartan::mcp_prefabs
{
    using namespace mcp_common;

    namespace
    {
        std::string command_prefab_types()
        {
            std::vector<std::string> types = Prefab::GetRegisteredTypes();
            std::string json = "{\"ok\":true,\"types\":[";
            bool first = true;
            for (const std::string& type : types)
            {
                if (!first)
                {
                    json += ",";
                }
                first = false;
                json += json_string(type);
            }
            json += "]}";
            return json;
        }

        std::string command_entity_make_game_ready(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("making an entity game ready requires edit mode");
            }

            std::string error;
            Entity* entity = get_entity_from_request(request, error);
            if (entity == nullptr)
            {
                return json_error(error);
            }

            // one mesh file for the whole hierarchy, named after what it came from unless asked otherwise
            const std::optional<std::string> requested_path = get_argument(request, "path");
            std::string path_error;
            const std::optional<std::string> resolved_path =
                resolve_mcp_output_path(
                    requested_path && !requested_path->empty()
                        ? *requested_path
                        : entity->GetObjectName() + "_merged",
                    "meshes",
                    EXTENSION_MESH,
                    path_error
                );
            if (!resolved_path)
            {
                return json_error(path_error);
            }

            const game_ready::MergeReport report = game_ready::MergeRenderersByMaterial(entity, *resolved_path);
            if (!report.ok)
            {
                return json_error(report.error);
            }

            std::string json = "{\"ok\":true";
            json += ",\"mesh_path\":" + json_string(report.mesh_path);
            json += ",\"renderers_before\":" + std::to_string(report.renderers_before);
            json += ",\"renderers_after\":" + std::to_string(report.renderers_after);
            json += ",\"entities_removed\":" + std::to_string(report.entities_removed);
            json += ",\"vertices_before\":" + std::to_string(report.vertices_before);
            json += ",\"vertices_after\":" + std::to_string(report.vertices_after);
            json += ",\"indices_before\":" + std::to_string(report.indices_before);
            json += ",\"indices_after\":" + std::to_string(report.indices_after);

            json += ",\"merged\":[";
            for (size_t index = 0; index < report.groups.size(); index++)
            {
                if (index != 0)
                {
                    json += ",";
                }
                const game_ready::MergeGroup& group = report.groups[index];
                json += "{\"material\":" + json_string(group.material_name);
                json += ",\"entity\":" + json_string(group.entity_name);
                json += ",\"sub_mesh_index\":" + std::to_string(group.sub_mesh_index);
                json += ",\"parts\":" + std::to_string(group.source_count);
                json += ",\"vertex_count\":" + std::to_string(group.vertex_count);
                json += ",\"index_count\":" + std::to_string(group.index_count);
                json += "}";
            }
            json += "]";

            // naming what was left alone is the whole value of the reply, a hierarchy that did not
            // collapse as far as expected always has a reason and it is usually fixable
            json += ",\"skipped\":[";
            for (size_t index = 0; index < report.skipped.size(); index++)
            {
                if (index != 0)
                {
                    json += ",";
                }
                json += "{\"entity\":" + json_string(report.skipped[index].entity_name);
                json += ",\"reason\":" + json_string(report.skipped[index].reason);
                json += "}";
            }
            json += "]";
            json += ",\"entity\":" + entity_to_json_compact(entity);
            json += "}";
            return json;
        }

        std::string command_prefab_save(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("prefab save requires edit mode");
            }

            std::string error;
            Entity* entity = get_entity_from_request(request, error);
            if (entity == nullptr)
            {
                return json_error(error);
            }

            const std::optional<std::string> path = get_argument(request, "path");
            if (!path || path->empty())
            {
                return json_error("missing path");
            }
            std::string path_error;
            const std::optional<std::string> resolved_path =
                resolve_mcp_output_path(*path, "prefabs", EXTENSION_PREFAB, path_error);
            if (!resolved_path)
            {
                return json_error(path_error);
            }
            std::filesystem::create_directories(std::filesystem::path(*resolved_path).parent_path());

            const bool saved = Prefab::SaveToFile(entity, *resolved_path);
            if (!saved)
            {
                return json_error("failed to save prefab");
            }

            // a save that reports success without leaving a file is worse than a failure, because the run
            // carries on believing the asset exists. the whole point of the prefab is the file
            if (!FileSystem::IsFile(*resolved_path))
            {
                return json_error("prefab reported saved but no file was written to " + *resolved_path);
            }

            return
                "{\"ok\":true,\"path\":" +
                json_string(*resolved_path) + ",\"entity\":" + entity_to_json_compact(entity) + "}";
        }

        std::string command_prefab_load(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("prefab load requires edit mode");
            }

            const std::optional<std::string> path = get_argument(request, "path");
            if (!path || path->empty())
            {
                return json_error("missing path");
            }

            Entity* parent = nullptr;
            if (const std::optional<std::string> parent_id = get_argument(request, "parent_id"))
            {
                uint64_t parsed_parent_id = 0;
                if (!parse_uint64(*parent_id, parsed_parent_id))
                {
                    return json_error("invalid parent_id");
                }

                parent = World::GetEntityById(parsed_parent_id);
                if (parent == nullptr)
                {
                    return json_error("parent entity not found");
                }
            }

            if (parent == nullptr)
            {
                parent = World::CreateEntity();
                if (parent == nullptr)
                {
                    return json_error("failed to create prefab root");
                }
                parent->SetObjectName("prefab");
            }

            if (const std::optional<std::string> name = get_argument(request, "name"))
            {
                parent->SetObjectName(*name);
            }

            const bool loaded = Prefab::LoadFromFile(*path, parent);
            if (!loaded)
            {
                return json_error("failed to load prefab");
            }

            parent->SetPrefabFilePath(*path);
            parent->MarkPrefabBaseline();
            return "{\"ok\":true,\"path\":" + json_string(*path) + ",\"entity\":" + entity_to_json(parent, true) + "}";
        }
    }

    void Register()
    {
        RegisterMcpCommand("prefab_types", [](const McpRequest&) { return command_prefab_types(); });
        RegisterMcpCommand("entity_make_game_ready", command_entity_make_game_ready);
        RegisterMcpCommand("prefab_save", command_prefab_save);
        RegisterMcpCommand("prefab_load", command_prefab_load);
    }
}
