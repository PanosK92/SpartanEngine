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
#include <vector>

namespace pugi { class xml_node; }

namespace spartan::project_health::detail
{
    enum class Kind
    {
        path,       // explicit runtime path (project/..., data/... or absolute)
        relative,   // resolved against the referring file
        name,       // legacy name-only lookup, with the expected native extension
        fallback,   // alternate name used only if the explicit path fails
        prefix,     // partial project path computed at runtime, protects matches
        optional    // possible asset such as imported sidecar or code string, no missing warning
    };

    struct Reference
    {
        std::string target;
        std::string detail; // attribute, script line or import channel
        Kind kind = Kind::path;
    };

    struct References
    {
        std::vector<Reference> links;
        std::vector<std::string> owned;
        std::string error;
    };

    References ExtractXml(const pugi::xml_node& root);
    References ExtractFile(const std::filesystem::path& path);
    bool IsPackedTexture(std::string_view path);
    // Plans a byte-preserving glTF image URI repair. Empty means no unambiguous repair.
    std::string RepairImageUris(const std::filesystem::path& document, const std::vector<std::string>& filenames);
}
