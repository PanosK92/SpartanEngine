/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "../core/progress_tracker.h"
#include "../file_system/file_system.h"
#include "../world/components/light.h"
#include "../world/environment/weather.h"
#include "../world/world.h"
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
//=======================================

// loading, saving and describing the world, its resources and its environment
namespace spartan::mcp_world
{
    using namespace mcp_common;

    namespace
    {
        bool is_world_path_valid(const std::string& path)
        {
            std::filesystem::path file_path(path);
            return file_path.is_absolute() && file_path.extension() == ".world";
        }

        std::string command_world_load(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            const std::optional<std::string> path = get_argument(request, "path");
            if (!path)
            {
                return json_error("missing path");
            }

            if (!is_world_path_valid(*path))
            {
                return json_error("path must be an absolute .world file");
            }

            if (!World::LoadFromFile(*path))
            {
                return json_error("failed to queue world load");
            }

            return "{\"ok\":true,\"queued\":true}";
        }

        std::string command_world_save(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string path = World::GetFilePath();
            if (const std::optional<std::string> path_arg = get_argument(request, "path"))
            {
                path = *path_arg;
            }

            if (path.empty())
            {
                return json_error("missing path");
            }
            if (std::filesystem::path(path).is_relative())
            {
                path = std::filesystem::absolute(path)
                    .lexically_normal()
                    .string();
            }

            if (!is_world_path_valid(path))
            {
                return json_error("path must be an absolute .world file");
            }

            if (!World::SaveToFile(path))
            {
                return json_error("failed to save world");
            }

            std::string json = "{\"ok\":true,\"path\":" + json_string(path);
            json += ",\"resources_removed\":[";
            bool first = true;
            for (const std::string& file : World::GetLastResourceCleanup())
            {
                if (!first)
                {
                    json += ",";
                }
                first = false;
                json += json_string(file);
            }
            json += "]}";
            return json;
        }

        std::string command_world_resources_clean()
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("world resource cleanup requires edit mode");
            }

            std::string path = World::GetFilePath();
            if (path.empty())
            {
                return json_error("world has no file path");
            }
            if (std::filesystem::path(path).is_relative())
            {
                path = std::filesystem::absolute(path)
                    .lexically_normal()
                    .string();
            }
            if (!is_world_path_valid(path))
            {
                return json_error("world path must be an absolute .world file");
            }

            const std::string directory = World::GetResourceDirectory(path);
            const std::vector<std::string> previous_cleanup = World::GetLastResourceCleanup();
            // owned resources live in the root (legacy) and in its type folders
            auto list_owned_locations = [&directory]()
            {
                std::vector<std::string> files = FileSystem::GetFilesInDirectory(directory);
                for (const char* type_directory : { "meshes/", "materials/", "textures/" })
                {
                    if (FileSystem::IsDirectory(directory + type_directory))
                    {
                        const std::vector<std::string> type_files = FileSystem::GetFilesInDirectory(directory + type_directory);
                        files.insert(files.end(), type_files.begin(), type_files.end());
                    }
                }
                return files;
            };
            const std::vector<std::string> before = list_owned_locations();
            if (!World::SaveToFile(path))
            {
                return json_error("failed to save world and clean resources");
            }
            const std::vector<std::string> after = list_owned_locations();
            const std::vector<std::string>& failures = World::GetLastResourceCleanupFailures();
            std::set<std::string> retained(after.begin(), after.end());
            std::set<std::string> removed(previous_cleanup.begin(), previous_cleanup.end());
            removed.insert(World::GetLastResourceCleanup().begin(), World::GetLastResourceCleanup().end());
            for (const std::string& file : before)
            {
                if (retained.find(file) == retained.end())
                {
                    removed.insert(file);
                }
            }
            std::string json = "{\"ok\":true";
            json += ",\"path\":" + json_string(path);
            json += ",\"directory\":" + json_string(directory);
            json += ",\"removed\":[";
            bool first = true;
            for (const std::string& file : removed)
            {
                if (!first)
                {
                    json += ",";
                }
                first = false;
                json += json_string(file);
            }
            json += "]";
            json += ",\"failed\":[";
            first = true;
            for (const std::string& file : failures)
            {
                if (!first)
                {
                    json += ",";
                }
                first = false;
                json += json_string(file);
            }
            json += "]";
            json += ",\"orphan_count\":" + std::to_string(failures.size());
            json += ",\"retained_count\":" + std::to_string(after.size());
            json += "}";
            return json;
        }

        std::string command_world_resource_directory_get()
        {
            // generated assets live in a fixed directory that has nothing to do with the active world, so an
            // unsaved world only leaves the world specific fields blank, it does not make the answer unknown
            const std::string world_path = World::GetFilePath();
            const std::string resource_directory =
                world_path.empty()
                ? std::string()
                : World::GetResourceDirectory(world_path);
            const std::string mcp_blockout = World::GetGeneratedResourceDirectory();
            const std::string mcp_library = World::GetLibraryResourceDirectory();
            std::string json = "{\"ok\":true";
            json += ",\"world_saved\":" + std::string(world_path.empty() ? "false" : "true");
            json += ",\"world_path\":" + json_string(world_path);
            json += ",\"resource_directory\":" + json_string(resource_directory);
            json += ",\"mcp\":{";
            json += "\"blockout\":{";
            json += "\"root\":" + json_string(mcp_blockout);
            json += ",\"meshes\":" + json_string(mcp_blockout + "meshes/");
            json += ",\"materials\":" + json_string(mcp_blockout + "materials/");
            json += ",\"textures\":" + json_string(mcp_blockout + "textures/");
            json += ",\"prefabs\":" + json_string(mcp_blockout + "prefabs/");
            json += ",\"sources\":" + json_string(mcp_blockout + "sources/");
            json += ",\"thumbnails\":" + json_string(mcp_blockout + "thumbnails/");
            json += ",\"catalog\":" + json_string(mcp_blockout + "catalog.json");
            json += "}";
            json += ",\"library\":{";
            json += "\"root\":" + json_string(mcp_library);
            json += ",\"meshes\":" + json_string(mcp_library + "meshes/");
            json += ",\"materials\":" + json_string(mcp_library + "materials/");
            json += ",\"textures\":" + json_string(mcp_library + "textures/");
            json += ",\"prefabs\":" + json_string(mcp_library + "prefabs/");
            json += ",\"sources\":" + json_string(mcp_library + "sources/");
            json += ",\"thumbnails\":" + json_string(mcp_library + "thumbnails/");
            json += ",\"catalog\":" + json_string(mcp_library + "catalog.json");
            json += "}";
            // legacy root alias points at mcp blockout output
            json += ",\"root\":" + json_string(mcp_blockout);
            json += "}}";
            return json;
        }

        std::string command_world_set_environment(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("world environment edits require edit mode");
            }

            bool changed = false;
            if (const std::optional<std::string> time_of_day = get_argument(request, "time_of_day"))
            {
                float parsed = 0.0f;
                if (!parse_float(*time_of_day, parsed) || parsed < 0.0f || parsed > 1.0f)
                {
                    return json_error("invalid time_of_day");
                }

                // the clock alone moves the sky, a sun without the day night cycle flag keeps its old rotation
                if (Light* sun = World::GetDirectionalLight())
                {
                    sun->SetTimeOfDay(parsed);
                }
                else
                {
                    World::SetTimeOfDay(parsed);
                }
                changed = true;
            }

            if (const std::optional<std::string> wind = get_argument(request, "wind"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*wind, parsed))
                {
                    return json_error("invalid wind");
                }

                World::SetWind(parsed);
                changed = true;
            }

            if (const std::optional<std::string> puddliness = get_argument(request, "puddliness"))
            {
                float parsed = 0.0f;
                if (!parse_float(*puddliness, parsed) || parsed < 0.0f || parsed > 1.0f)
                {
                    return json_error("invalid puddliness");
                }

                World::SetPuddliness(parsed);
                changed = true;
            }

            if (const std::optional<std::string> rain = get_argument(request, "rain"))
            {
                float parsed = 0.0f;
                if (!parse_float(*rain, parsed) || parsed < 0.0f || parsed > 1.0f)
                {
                    return json_error("invalid rain");
                }

                Light* light = World::GetDirectionalLight();
                if (!light)
                {
                    return json_error("rain needs a directional light");
                }

                light->SetRain(parsed);
                changed = true;
            }

            if (const std::optional<std::string> description = get_argument(request, "description"))
            {
                World::SetDescription(*description);
                changed = true;
            }

            if (!changed)
            {
                return json_error("no environment values provided");
            }

            return command_world_summary();
        }
    }

    std::string command_world_summary()
    {
        if (ProgressTracker::IsLoading())
        {
            return json_error("world is loading");
        }

        const math::Vector3& wind = World::GetWind();
        std::string json = "{\"ok\":true";
        json += ",\"name\":" + json_string(World::GetName());
        json += ",\"file_path\":" + json_string(World::GetFilePath());
        json += ",\"description\":" + json_string(World::GetDescription());
        json += ",\"entity_count\":" + std::to_string(World::GetEntities().size());
        json += ",\"light_count\":" + std::to_string(World::GetLightCount());
        json += ",\"audio_source_count\":" + std::to_string(World::GetAudioSourceCount());
        json += ",\"time_of_day\":" + std::to_string(World::GetTimeOfDay(false));
        json += ",\"wind\":" + json_vector3(wind);
        json += ",\"puddliness\":" + std::to_string(World::GetPuddliness());
        json += ",\"rain\":" + std::to_string(Weather::GetRain());
        json += ",\"wetness\":" + std::to_string(Weather::GetWetness());
        json += ",\"rain_puddliness\":" + std::to_string(Weather::GetRainPuddliness());
        json += ",\"bounding_box\":" + json_bounding_box(World::GetBoundingBox());
        json += "}";
        return json;
    }

    void Register()
    {
        RegisterMcpCommand("world_summary", [](const McpRequest&) { return command_world_summary(); });
        RegisterMcpCommand("world_load", command_world_load);
        RegisterMcpCommand("world_save", command_world_save);
        RegisterMcpCommand("world_resources_clean", [](const McpRequest&) { return command_world_resources_clean(); });
        RegisterMcpCommand("world_resource_directory_get", [](const McpRequest&) { return command_world_resource_directory_get(); });
        RegisterMcpCommand("world_set_environment", command_world_set_environment);
    }
}
