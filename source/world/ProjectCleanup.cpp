/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "ProjectHealth.h"
#include <ctime>
#include <stdexcept>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace spartan::project_health::detail
{
    bool IsLink(const std::filesystem::path& path)
    {
#ifdef _WIN32
        const DWORD flags = GetFileAttributesW(path.c_str());
        return flags == INVALID_FILE_ATTRIBUTES || (flags & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
        std::error_code error;
        return std::filesystem::is_symlink(std::filesystem::symlink_status(path, error)) || error;
#endif
    }

    namespace
    {
        namespace fs = std::filesystem;
        using namespace std;

        // A junction can redirect a whole subtree even when the leaf is a regular file.
        // Check the recovery path too, before creating anything under it.
        bool exists_without_links(const fs::path& path)
        {
            if (!path.is_absolute() || path.lexically_normal() != path)
                throw runtime_error("Unexpected cleanup path: " + path.generic_string());

            fs::path current = path.root_path();
            for (const auto& part : path.relative_path())
            {
                current /= part;
                error_code ec;
                const auto status = fs::symlink_status(current, ec);
                if (status.type() == fs::file_type::not_found && (!ec || ec == errc::no_such_file_or_directory))
                    return false;
                if (ec || IsLink(current))
                    throw runtime_error("Cannot safely access " + current.generic_string());
            }
            return true;
        }

        fs::path relative_to(const fs::path& file, const fs::path& root)
        {
            const fs::path relative = file.lexically_relative(root);
            if (relative.empty() || relative == "." || *relative.begin() == "..")
                throw runtime_error("Outside the cleanup root: " + file.generic_string());
            return relative;
        }

        void verify(const Asset& asset)
        {
            const fs::path& path = asset.absolute_path;
            if (exists_without_links(path) != asset.exists ||
                (asset.exists && (!fs::is_regular_file(path) || fs::hard_link_count(path) != 1 ||
                                  fs::file_size(path) != asset.bytes || fs::last_write_time(path) != asset.modified)))
                throw runtime_error("Project changed since the scan. Check " + asset.path + " and scan again.");
        }

        string read_world(const fs::path& path)
        {
            ifstream input(path, ios::binary);
            string text(static_cast<size_t>(fs::file_size(path)), '\0');
            if (!input.read(text.data(), static_cast<streamsize>(text.size())) || input.peek() != EOF)
                throw runtime_error("Could not read " + path.generic_string());
            return text;
        }

        // Use the parser to identify real ownership entries, then splice the original
        // bytes. A save through the XML writer would change unrelated world content.
        string without_retired_entries(const string& text, const set<string>& names)
        {
            pugi::xml_document document;
            const auto parsed = document.load_buffer(text.data(), text.size(), pugi::parse_full);
            if (!parsed || parsed.encoding != pugi::encoding_utf8 || text.find('\0') != string::npos)
                throw runtime_error("Cleanup requires a valid UTF-8 world.");

            const auto owned = document.child("World").child("OwnedResources");
            string result;
            result.reserve(text.size());
            size_t cursor = 0;
            set<string> found;
            for (auto node : owned.children("Resource"))
            {
                const string name = node.attribute("file").value();
                if (!names.contains(name))
                    continue;

                const auto offset = node.offset_debug();
                if (offset <= 0 || node.first_child() || node.first_attribute().next_attribute())
                    throw runtime_error("Unexpected ownership entry for " + name);
                size_t start = static_cast<size_t>(offset - 1);
                size_t end = text.find('>', start);
                if (start < cursor || end == string::npos || text.compare(start, 9, "<Resource") != 0)
                    throw runtime_error("Cannot locate the ownership entry for " + name);
                if (text[end - 1] != '/')
                {
                    end = text.find_first_not_of(" \t\r\n", end + 1);
                    if (end == string::npos || text.compare(end, 11, "</Resource>") != 0)
                        throw runtime_error("Unexpected ownership markup for " + name);
                    end += 10;
                }
                ++end;

                // Drop the indentation and newline only for a line of its own.
                const size_t first = text.find_last_of("\r\n", start) + 1;
                const size_t next = text.find_first_not_of(" \t", end);
                if (first >= cursor && text.find_first_not_of(" \t", first) == start &&
                    next != string::npos && (text[next] == '\r' || text[next] == '\n'))
                {
                    start = first;
                    end = next + (text.compare(next, 2, "\r\n") == 0 ? 2 : 1);
                }
                result.append(text, cursor, start - cursor);
                cursor = end;
                found.insert(name);
            }
            if (found != names)
                throw runtime_error("The world ownership list changed. Scan again.");
            result.append(text, cursor);
            return result;
        }

        fs::path recovery_directory(fs::path project)
        {
            if (!project.has_filename())
                project = project.parent_path();
            const auto parent = project.parent_path() / "project_recovery";
            if (parent == project)
                throw runtime_error("The recovery directory must be outside the project.");
            if (!exists_without_links(parent))
                fs::create_directory(parent);
            const time_t now = time(nullptr);
            tm utc{};
#ifdef _WIN32
            gmtime_s(&utc, &now);
#else
            gmtime_r(&now, &utc);
#endif
            char stamp[32]{};
            strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &utc);
            for (int n = 0; n < 1000; ++n)
            {
                const fs::path folder = parent / (stamp + (n ? "_" + to_string(n) : string()));
                if (fs::create_directory(folder))
                    return folder;
            }
            throw runtime_error("Could not reserve a recovery directory.");
        }

        struct Change
        {
            const Asset* source;
            fs::path backup;
            fs::path staged;
            string replacement;
        };
    }

    CleanupResult ApplyCleanup(const Report& verified)
    {
        CleanupResult result;
        vector<Change> changes;
        size_t committed = 0;
        try
        {
            if (!verified.errors.empty())
                throw runtime_error("Cannot clean an incomplete scan.");
            const Roots& roots = verified.roots;
            map<size_t, set<string>> edits;
            for (const auto& asset : verified.assets)
            {
                if (!asset.cleanable)
                    continue;
                const auto relative = relative_to(asset.absolute_path, roots.project);
                verify(asset);
                if (asset.exists && asset.status == Status::unused)
                    changes.push_back({&asset, "project" / relative, {}, {}});
                else if (asset.exists || asset.status != Status::stale || asset.owners.empty())
                    throw runtime_error("Invalid cleanup candidate: " + asset.path);

                for (const auto& owner : asset.owners)
                {
                    const auto& world = verified.assets.at(owner.world);
                    const auto embedded = world.absolute_path.lexically_relative(roots.project);
                    const bool in_project = !embedded.empty() && *embedded.begin() != "..";
                    fs::path expected = in_project ? embedded.parent_path() / world.absolute_path.stem() : world.absolute_path.stem();
                    expected += "_resources";
                    expected /= u8string(owner.name.begin(), owner.name.end());
                    if (!world.exists || world.absolute_path.extension() != ".world" || expected != relative)
                        throw runtime_error("Ownership does not match " + asset.path);
                    edits[owner.world].insert(owner.name);
                }
            }
            const size_t files = changes.size();
            for (const auto& [index, names] : edits)
            {
                const auto& world = verified.assets.at(index);
                const auto backup = world.path.starts_with("project/")
                    ? "project" / relative_to(world.absolute_path, roots.project)
                    : "worlds" / relative_to(world.absolute_path, roots.worlds);
                verify(world);
                changes.push_back({&world, backup, to_string(index) + ".pending",
                                   without_retired_entries(read_world(world.absolute_path), names)});
            }
            if (changes.empty())
                return {true, "Nothing to clean.", {}};

            // Finish all preparation before touching any original. The recovery
            // tree mirrors both roots so the user can copy individual files back.
            result.recovery = recovery_directory(roots.project);
            for (Change& change : changes)
            {
                change.backup = result.recovery / change.backup;
                if (exists_without_links(change.backup))
                    throw runtime_error("Duplicate recovery path.");
                fs::create_directories(change.backup.parent_path());
                if (change.staged.empty())
                    continue;
                change.staged = result.recovery / change.staged;
                if (exists_without_links(change.staged))
                    throw runtime_error("Unexpected file in the recovery folder.");
                verify(*change.source);
                fs::copy_file(change.source->absolute_path, change.backup);
                ofstream output(change.staged, ios::binary);
                output.write(change.replacement.data(), static_cast<streamsize>(change.replacement.size()));
                output.close();
                if (!output)
                    throw runtime_error("Could not stage " + change.source->path);
            }

            for (const auto& asset : verified.assets)
                if (asset.cleanable && !asset.exists)
                    verify(asset);

            // Renames either transfer the complete original or fail without
            // deleting it. Replace each world atomically after retiring assets.
            for (const auto& change : changes)
            {
                const auto& path = change.source->absolute_path;
                verify(*change.source);
                if (change.staged.empty())
                {
                    if (exists_without_links(change.backup))
                        throw runtime_error("Recovery destination already exists.");
                    fs::rename(path, change.backup);
                }
                else
                {
                    if (!exists_without_links(change.backup) || !exists_without_links(change.staged) ||
                        read_world(change.staged) != change.replacement || read_world(path) != read_world(change.backup))
                        throw runtime_error("World changed during cleanup: " + change.source->path);
                    fs::rename(change.staged, path);
                }
                ++committed;
            }
            result.message = "Moved " + to_string(files) + (files == 1 ? " file" : " files") +
                             " to recovery and updated " + to_string(edits.size()) + (edits.size() == 1 ? " world." : " worlds.");
            result.success = true;
        }
        catch (const exception& error)
        {
            bool restored = true;
            while (committed)
            {
                const auto& change = changes[--committed];
                const auto& path = change.source->absolute_path;
                try
                {
                    const bool present = exists_without_links(path);
                    if (!exists_without_links(change.backup) || (change.staged.empty() ? present :
                        !present || read_world(path) != change.replacement))
                    {
                        restored = false; // Never overwrite an intervening user edit.
                        continue;
                    }
                    fs::rename(change.backup, path);
                }
                catch (const exception&)
                {
                    restored = false;
                }
            }
            result.message = string(error.what()) + (restored ? " No project changes were kept." :
                " Some files need manual restoration from the recovery folder.");
        }
        return result;
    }
}
