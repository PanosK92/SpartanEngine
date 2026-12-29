/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>

namespace project_creation
{
    namespace fs = std::filesystem;
    using std::string;

    inline fs::path path_from_utf8(const string& value)
    {
        return fs::path(std::u8string(value.begin(), value.end()));
    }

    inline string utf8(const fs::path& path)
    {
        const auto value = path.u8string();
        return string(value.begin(), value.end());
    }

    inline string validate_name(const string& name)
    {
        if (name.empty())
            return "Enter a project name.";
        if (name.size() > 120)
            return "Choose a shorter project name.";
        if (name.front() == ' ' || name.back() == ' ' || name.back() == '.')
            return "Remove leading or trailing spaces and trailing dots.";
        if (name.find_first_of("<>:\"/\\|?*") != string::npos ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; }))
            return "Use a folder name without slashes or reserved characters.";

        string stem = name.substr(0, name.find('.'));
        std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" ||
            (stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && std::isdigit(static_cast<unsigned char>(stem.back()))))
            return "This folder name is reserved. Choose another name.";
        return {};
    }

    inline string validate(const fs::path& directory, const string& name, bool existing)
    {
        if (!directory.is_absolute())
            return "Choose a folder or enter an absolute path.";
        std::error_code ec;
        if (existing)
        {
            const auto root = fs::canonical(directory, ec);
            if (ec || !fs::is_directory(root / "worlds", ec))
                return "Select a Spartan project folder containing worlds.";
            const auto worlds = fs::canonical(root / "worlds", ec);
            const auto relative = worlds.lexically_relative(root);
            if (ec || relative.empty() || *relative.begin() == "..")
                return "The worlds folder must be inside the project.";
            if (fs::is_regular_file(worlds / "game.world", ec))
            {
                const auto game = fs::canonical(worlds / "game.world", ec).lexically_relative(root);
                if (ec || game.empty() || *game.begin() == "..")
                    return "The starting world must be inside the project.";
            }
            return {};
        }

        if (string error = validate_name(name); !error.empty())
            return error;
        if (fs::exists(directory, ec) && !fs::is_directory(directory, ec))
            return "Choose a folder as the location.";
        if (fs::exists(directory / path_from_utf8(name), ec))
            return "That project folder already exists. Change the name or open it instead.";
        return ec ? "Cannot access this location. Choose another folder." : "";
    }

    // Only engine primitives and the default material are needed, even on a fresh install.
    inline string create(const fs::path& directory, const string& name, bool blank)
    {
        if (string error = validate(directory, name, false); !error.empty())
            return error;

        const auto root = directory / path_from_utf8(name);
        std::error_code ec;
        fs::create_directories(directory, ec);
        if (ec || !fs::create_directory(root, ec))
            return "Could not create a new folder here. Check permissions and the project name.";

        const auto world = root / "worlds" / "game.world";
        if (fs::create_directory(root / "worlds", ec) && fs::create_directory(root / "scripts", ec))
        {
            std::ofstream out(world, std::ios::binary);
            if (out)
            {
                string title = name;
                for (size_t i = 0; (i = title.find('&', i)) != string::npos; i += 5)
                    title.replace(i, 1, "&amp;");

                out << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<World name=\"" << title << "\">\n";
                out << R"xml(  <Entities>
    <Entity name="Camera" id="1001000000000000001" active="true" position="0 2 -6" rotation="0.08715574 0 0 0.9961947" scale="1 1 1">
      <camera flags="1" exposure_mode="1" near_plane="0.1" far_plane="10000" fov_horizontal="1.3962634" />
    </Entity>
)xml";
                if (!blank)
                {
                    out << R"xml(    <Entity name="Sun" id="1001000000000000002" active="true" position="0 5 0" rotation="-0.32619 -0.282571 0.102847 -0.896201" scale="1 1 1">
      <light light_type="0" flags="3" intensity="8" intensity_photometric="100000" color_r="1" color_g="0.97" color_b="0.92" />
    </Entity>
    <Entity name="Ground" id="1001000000000000003" active="true" position="0 -0.5 0" rotation="0 0 0 1" scale="100 1 100">
      <render mesh_name="standard_cube" material_default="true" flags="1" max_render_distance="10000" />
      <physics body_type="0" is_static="true" mass="1" friction="0.5" />
    </Entity>
)xml";
                }
                out << "  </Entities>\n</World>\n";
                out.close();
                if (out)
                    return {};
                fs::remove(world, ec);
            }
        }

        // Remove only empty directories created for this attempt.
        fs::remove(root / "scripts", ec);
        fs::remove(root / "worlds", ec);
        fs::remove(root, ec);
        return "Could not write the starting world. Check available space and permissions.";
    }
}
