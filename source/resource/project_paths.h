/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace spartan::project_paths
{
    // The working directory is a checkout. Only these folders contain game assets.
    inline constexpr const char* content_folders[] = {
        "atmosphere", "audio", "cars", "environment", "guardrail", "height_maps",
        "library", "locations", "materials", "meshes", "models", "music", "particles", "prefabs",
        "previews", "resources", "scripts", "surfaces", "terrain", "textures", "timelines",
        "trees", "wildlife"
    };

    inline constexpr const char* example_folders[] = {
        "audio", "models", "previews", "resources", "scripts", "surfaces", "timelines"
    };

    inline bool is_content(std::string_view path)
    {
        const auto first = path.substr(0, path.find_first_of("/\\"));
        for (const auto* folder : content_folders)
            if (first == folder) return true;
        return false;
    }

    // The primary world uses the project's folders. Additional worlds have
    // private assets so two examples can both own e.g. materials/floor.xml.
    inline std::string resources(std::string_view stem)
    {
        return stem == "game" ? "./" : "resources/" + std::string(stem) + "/";
    }

    // Existing projects use .lua. Older packages stored companions beside the world.
    inline std::filesystem::path companion_script(const std::filesystem::path& world, const std::filesystem::path& resource_directory)
    {
        std::error_code error;
        for (const auto& directory : {resource_directory / "scripts", world.parent_path()})
        {
            for (const char* extension : {".lua", ".luau"})
            {
                auto path = directory / world.stem();
                path += extension;
                if (std::filesystem::is_regular_file(path, error))
                    return path;
            }
        }
        return {};
    }

    inline std::string timeline(const std::string& name)
    {
        return "timelines/" + name + ".xml";
    }
}
