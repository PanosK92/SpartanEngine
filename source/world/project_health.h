/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace pugi { class xml_node; }

namespace spartan::project_health
{
    struct Roots
    {
        std::filesystem::path project;
        std::filesystem::path worlds;
        std::filesystem::path repository;
    };

    enum class Status { referenced, missing, unused, protected_asset, stale };

    struct Link
    {
        size_t asset = 0; // index in Report::assets
        std::string detail;
    };

    struct Ownership
    {
        size_t world = 0; // index in Report::assets
        std::string name; // original relative OwnedResources file attribute
    };

    struct Repair
    {
        std::filesystem::path source;
        uint64_t bytes;
        std::filesystem::file_time_type modified;
        bool operator==(const Repair&) const = default;
    };

    struct Asset
    {
        std::string path; // display path relative to the checkout, e.g. models/...
        std::filesystem::path absolute_path;
        uint64_t bytes = 0;
        std::filesystem::file_time_type modified{};
        bool exists = false;
        bool cleanable = false;
        bool relinked = false;
        std::optional<Repair> restore;
        std::string replacement;
        Status status = Status::referenced;
        std::string reason;
        std::vector<Link> incoming;
        std::vector<Link> outgoing;
        std::vector<Ownership> owners;
        std::vector<size_t> owned_files;
    };

    struct Report
    {
        Roots roots;
        std::vector<Asset> assets;
        std::vector<std::string> errors; // incomplete discovery blocks cleanup
        size_t cleanup_count = 0;
        uint64_t cleanup_bytes = 0;
        uint64_t total_bytes = 0;
        double seconds = 0;
    };

    struct CleanupResult
    {
        bool success = false;
        std::string message;
        std::filesystem::path recovery;
    };

    Roots GetRoots();
    Report Scan(const Roots& roots);
    CleanupResult Clean(const Report& report);
    void ReportWorld(const std::string& path, const pugi::xml_node& world, const std::vector<std::string>& native,
                     const std::map<std::string, std::string>& missing_material_inputs);

    namespace detail
    {
        bool IsLink(const std::filesystem::path& path);
        bool IsGeneratedCacheFile(const std::filesystem::path& relative);
        CleanupResult ApplyCleanup(const Report& verified);
    }
}
