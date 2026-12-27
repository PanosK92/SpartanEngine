/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "mcp_commands_components.h"
#include "../animation/animation.h"
#include "../core/progress_tracker.h"
#include "../file_system/file_system.h"
#include "../geometry/mesh.h"
#include "../rendering/materials/material.h"
#include "../resource/resource_cache.h"
#include "../rhi/texture.h"
#include "../world/world.h"
#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
//==========================================

// the lifecycle of cached resources
namespace spartan::mcp_resources
{
    using namespace mcp_common;
    using namespace mcp_components;

    namespace
    {
        std::optional<ResourceType> resource_type_from_name(const std::string& name)
        {
            if (name == "all" || name == "max" || name.empty())
            {
                return ResourceType::Max;
            }
            if (name == "texture")
            {
                return ResourceType::Texture;
            }
            if (name == "audio")
            {
                return ResourceType::Audio;
            }
            if (name == "material")
            {
                return ResourceType::Material;
            }
            if (name == "mesh")
            {
                return ResourceType::Mesh;
            }
            if (name == "cubemap")
            {
                return ResourceType::Cubemap;
            }
            if (name == "animation")
            {
                return ResourceType::Animation;
            }
            if (name == "font")
            {
                return ResourceType::Font;
            }
            if (name == "shader")
            {
                return ResourceType::Shader;
            }
            if (name == "unknown")
            {
                return ResourceType::Unknown;
            }

            return std::nullopt;
        }

        std::string command_resource_list(const McpRequest& request)
        {
            ResourceType type = ResourceType::Max;
            if (const std::optional<std::string> type_arg = get_argument(request, "type"))
            {
                const std::optional<ResourceType> parsed = resource_type_from_name(to_lower_copy(*type_arg));
                if (!parsed)
                {
                    return json_error("invalid resource type");
                }
                type = *parsed;
            }

            uint32_t limit = 500;
            if (const std::optional<std::string> limit_arg = get_argument(request, "limit"))
            {
                uint64_t parsed = 0;
                if (!parse_uint64(*limit_arg, parsed) || parsed == 0 || parsed > 5000)
                {
                    return json_error("limit must be between 1 and 5000");
                }
                limit = static_cast<uint32_t>(parsed);
            }

            uint32_t offset = 0;
            if (const std::optional<std::string> offset_arg = get_argument(request, "offset"))
            {
                uint64_t parsed = 0;
                if (!parse_uint64(*offset_arg, parsed))
                {
                    return json_error("invalid offset");
                }
                offset = static_cast<uint32_t>(parsed);
            }

            uint32_t total = 0;
            uint32_t emitted = 0;
            std::string json = "{\"ok\":true";
            json += ",\"type\":" + json_string(resource_type_to_name(type));
            json += ",\"offset\":" + std::to_string(offset);
            json += ",\"resources\":[";
            bool first = true;
            for (const std::shared_ptr<IResource>& resource : ResourceCache::GetResourcesSnapshot())
            {
                if (!resource || (type != ResourceType::Max && resource->GetResourceType() != type))
                {
                    continue;
                }

                if (total++ < offset)
                {
                    continue;
                }

                if (emitted >= limit)
                {
                    continue;
                }

                if (!first)
                {
                    json += ",";
                }
                first = false;
                emitted++;
                json += resource_to_json(resource.get());
            }

            json += "],\"total\":" + std::to_string(total);
            json += ",\"count\":" + std::to_string(emitted);
            json += ",\"truncated\":" + json_bool(total > offset + emitted);
            json += "}";
            return json;
        }

        std::string command_resource_load(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            const std::optional<std::string> type_arg = get_argument(request, "type");
            const std::optional<std::string> path_arg = get_argument(request, "path");
            if (!type_arg || !path_arg || path_arg->empty())
            {
                return json_error("missing type or path");
            }

            const std::optional<ResourceType> type = resource_type_from_name(to_lower_copy(*type_arg));
            if (!type || *type == ResourceType::Max || *type == ResourceType::Unknown)
            {
                return json_error("invalid resource type");
            }

            uint32_t flags = 0;
            if (const std::optional<std::string> flags_arg = get_argument(request, "flags"))
            {
                if (!parse_uint32(*flags_arg, flags))
                {
                    return json_error("invalid flags");
                }
            }

            std::shared_ptr<IResource> resource;
            if (*type == ResourceType::Material)
            {
                resource = ResourceCache::Load<Material>(*path_arg, flags);
            }
            else if (*type == ResourceType::Texture)
            {
                resource = ResourceCache::Load<RHI_Texture>(*path_arg, flags != 0 ? flags : RHI_Texture_Srv);
            }
            else if (*type == ResourceType::Mesh)
            {
                resource = ResourceCache::Load<Mesh>(*path_arg, flags);
            }
            else if (*type == ResourceType::Animation)
            {
                resource = ResourceCache::Load<Animation>(*path_arg, flags);
            }
            else
            {
                return json_error("resource type is not loadable by MCP");
            }

            if (!resource)
            {
                return json_error("failed to load resource");
            }

            return "{\"ok\":true,\"resource\":" + resource_to_json(resource.get()) + "}";
        }

        std::string command_resource_reload(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            const std::optional<std::string> key_arg = get_argument(request, "name") ? get_argument(request, "name") : get_argument(request, "path");
            if (!key_arg || key_arg->empty())
            {
                return json_error("missing resource name or path");
            }

            ResourceType type = ResourceType::Max;
            if (const std::optional<std::string> type_arg = get_argument(request, "type"))
            {
                const std::optional<ResourceType> parsed = resource_type_from_name(to_lower_copy(*type_arg));
                if (!parsed)
                {
                    return json_error("invalid resource type");
                }
                type = *parsed;
            }

            std::shared_ptr<IResource> resource = get_resource_shared_by_name_or_path(*key_arg, type);
            if (!resource)
            {
                return json_error("resource not found");
            }
            if (resource->GetResourceFilePath().empty())
            {
                return json_error("resource has no file path");
            }

            if (!resource->LoadFromFile(resource->GetResourceFilePath()))
                return json_error("resource reload failed; see the engine log");
            return "{\"ok\":true,\"resource\":" + resource_to_json(resource.get()) + "}";
        }

        std::string command_resource_save(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("resource save requires edit mode");
            }

            const std::optional<std::string> key_arg = get_argument(request, "name") ? get_argument(request, "name") : get_argument(request, "path");
            if (!key_arg || key_arg->empty())
            {
                return json_error("missing resource name or path");
            }

            ResourceType type = ResourceType::Max;
            if (const std::optional<std::string> type_arg = get_argument(request, "type"))
            {
                const std::optional<ResourceType> parsed = resource_type_from_name(to_lower_copy(*type_arg));
                if (!parsed)
                {
                    return json_error("invalid resource type");
                }
                type = *parsed;
            }

            std::shared_ptr<IResource> resource = get_resource_shared_by_name_or_path(*key_arg, type);
            if (!resource)
            {
                return json_error("resource not found");
            }

            const std::optional<std::string> save_path = get_argument(request, "save_path");
            const std::string requested_path =
                save_path && !save_path->empty()
                ? *save_path
                : resource->GetResourceFilePath();
            if (requested_path.empty())
            {
                return json_error("resource has no save path");
            }

            const char* directory_name = "resources";
            std::string extension = std::filesystem::path(requested_path).extension().string();
            switch (resource->GetResourceType())
            {
            case ResourceType::Texture:
            case ResourceType::Cubemap:
                directory_name = "textures";
                if (extension.empty())
                {
                    extension = EXTENSION_TEXTURE;
                }
                break;
            case ResourceType::Audio:
                directory_name = "audio";
                if (extension.empty())
                {
                    extension = EXTENSION_AUDIO;
                }
                break;
            case ResourceType::Material:
                directory_name = "materials";
                extension = EXTENSION_MATERIAL;
                break;
            case ResourceType::Mesh:
                directory_name = "meshes";
                extension = EXTENSION_MESH;
                break;
            case ResourceType::Font:
                directory_name = "fonts";
                if (extension.empty())
                {
                    extension = EXTENSION_FONT;
                }
                break;
            case ResourceType::Shader:
                directory_name = "shaders";
                if (extension.empty())
                {
                    extension = EXTENSION_SHADER;
                }
                break;
            case ResourceType::Animation:
                directory_name = "animations";
                if (extension.empty())
                {
                    extension = ".animation";
                }
                break;
            default:
                if (extension.empty())
                {
                    extension = ".resource";
                }
                break;
            }
            std::string path_error;
            const std::optional<std::string> resolved_path =
                resolve_mcp_output_path(requested_path, directory_name, extension, path_error);
            if (!resolved_path)
            {
                return json_error(path_error);
            }
            const std::string path = *resolved_path;
            const std::filesystem::path file_path(path);
            if (file_path.has_parent_path())
            {
                std::filesystem::create_directories(file_path.parent_path());
            }
            resource->SetResourceFilePath(path);
            resource->SaveToFile(path);
            // SaveToFile cannot report a full disk or a denied write, so the file itself is the receipt,
            // reporting a save that did not happen sends the catalog off to register a missing file
            if (!FileSystem::IsFile(path))
            {
                return json_error("the resource did not reach " + path);
            }
            return "{\"ok\":true,\"path\":" + json_string(path) + ",\"resource\":" + resource_to_json(resource.get()) + "}";
        }

        std::string command_resource_remove(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("resource removal requires edit mode");
            }

            const std::optional<std::string> key_arg = get_argument(request, "name") ? get_argument(request, "name") : get_argument(request, "path");
            if (!key_arg || key_arg->empty())
            {
                return json_error("missing resource name or path");
            }

            bool delete_file = false;
            if (const std::optional<std::string> value = get_argument(request, "delete_file"))
            {
                if (!parse_bool(*value, delete_file))
                {
                    return json_error("delete_file must be boolean");
                }
            }

            ResourceType type = ResourceType::Max;
            if (const std::optional<std::string> type_arg = get_argument(request, "type"))
            {
                const std::optional<ResourceType> parsed = resource_type_from_name(to_lower_copy(*type_arg));
                if (!parsed)
                {
                    return json_error("invalid resource type");
                }
                type = *parsed;
            }

            std::vector<std::shared_ptr<IResource>> resources = ResourceCache::GetResourcesSnapshot();
            const auto it = std::find_if(resources.begin(), resources.end(), [&](const std::shared_ptr<IResource>& resource)
            {
                return resource && (type == ResourceType::Max || resource->GetResourceType() == type) && (resource->GetObjectName() == *key_arg || resource->GetResourceFilePath() == *key_arg);
            });

            if (it == resources.end())
            {
                return json_error("resource not found");
            }

            const std::string file_path = (*it)->GetResourceFilePath();
            if (delete_file)
            {
                if (file_path.empty() || !path_is_within(file_path, World::GetGeneratedResourceDirectory()))
                {
                    return json_error("only shared MCP resource files can be deleted");
                }

                std::error_code error;
                const bool removed_file = std::filesystem::remove(file_path, error);
                error.clear();
                const bool file_still_exists = std::filesystem::exists(file_path, error);
                if (!removed_file && file_still_exists)
                {
                    return json_error("resource file could not be deleted");
                }
            }

            const std::string removed = resource_to_json(it->get());
            ResourceCache::Remove(*it);
            return
                "{\"ok\":true,\"file_deleted\":" +
                std::string(delete_file ? "true" : "false") + ",\"removed\":" + removed + "}";
        }
    }

    void Register()
    {
        RegisterMcpCommand("resource_list", command_resource_list);
        RegisterMcpCommand("resource_load", command_resource_load);
        RegisterMcpCommand("resource_reload", command_resource_reload);
        RegisterMcpCommand("resource_save", command_resource_save);
        RegisterMcpCommand("resource_remove", command_resource_remove);
    }
}
