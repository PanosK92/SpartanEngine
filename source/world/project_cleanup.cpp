/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "project_health.h"
#include "world_resources.h"
#include "resource/project_paths.h"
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
    bool IsGeneratedCacheFile(const std::filesystem::path& relative)
    {
        // Restrict cleanup to world packs and hashed files one directory below a world cache.
        const std::filesystem::path generated = "cache/generated";
        const auto parent = relative.parent_path();
        if (parent.parent_path() == generated) return relative.extension() == ".pack" || relative.filename() == "usage.bin";
        const auto stem = relative.stem().generic_string();
        return parent.parent_path().parent_path() == generated &&
               (relative.extension() == ".bin" || relative.extension() == ".mesh") &&
               !stem.empty() && stem.find_first_not_of("0123456789") == std::string::npos;
    }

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

        void verify_repair(const Repair& repair)
        {
            const auto& file = repair.source;
            if (!exists_without_links(file) || !fs::is_regular_file(file) || fs::hard_link_count(file) != 1 ||
                fs::file_size(file) != repair.bytes || fs::last_write_time(file) != repair.modified)
                throw runtime_error("The recovery source changed. Scan again before restoring " + file.generic_string());
        }

        // Record only directories we actually created, for an empty-only rollback.
        void prepare_folder(const fs::path& folder, vector<fs::path>& created)
        {
            if (exists_without_links(folder))
                return;
            prepare_folder(folder.parent_path(), created);
            if (!fs::create_directory(folder))
                throw runtime_error("The target folder changed during recovery. Scan again.");
            created.push_back(folder);
        }

        bool same_contents(const fs::path& first, const fs::path& second)
        {
            ifstream a(first, ios::binary), b(second, ios::binary);
            array<char, 32768> left, right;
            while (a && b)
            {
                a.read(left.data(), left.size());
                b.read(right.data(), right.size());
                if (a.gcount() != b.gcount() || memcmp(left.data(), right.data(), static_cast<size_t>(a.gcount())) != 0)
                    return false;
            }
            return a.eof() && b.eof() && !a.bad() && !b.bad();
        }

        string read_document(const fs::path& path)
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

        fs::path recovery_directory(const fs::path& project)
        {
            const auto parent = project / "project_recovery";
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

        struct Restoration
        {
            const Asset* target;
            fs::file_time_type written{};
        };
    }

    CleanupResult ApplyCleanup(const Report& verified)
    {
        CleanupResult result;
        vector<Change> changes;
        vector<Restoration> restores;
        vector<fs::path> created;
        size_t copied = 0;
        size_t committed = 0;
        try
        {
            if (!verified.errors.empty())
                throw runtime_error("Cannot clean an incomplete scan.");
            const Roots& roots = verified.roots;
            map<size_t, set<string>> edits;
            size_t documents = 0;
            for (const auto& asset : verified.assets)
            {
                if (!asset.replacement.empty())
                {
                    const auto relative = relative_to(asset.absolute_path, roots.project);
                    const auto extension = relative.extension();
                    if (!asset.exists || !project_paths::is_content(relative.generic_string()) ||
                        (extension != ".gltf" && extension != ".xml"))
                        throw runtime_error("Unsupported document repair for " + asset.path);
                    verify(asset);
                    changes.push_back({&asset, relative, "repair_" + to_string(documents) + ".pending", asset.replacement});
                    ++documents;
                    continue;
                }
                if (!asset.cleanable)
                    continue;
                const auto relative = relative_to(asset.absolute_path, roots.project);
                const bool cache = IsGeneratedCacheFile(relative) && asset.exists && asset.status == Status::unused;
                if (!cache && !project_paths::is_content(relative.generic_string()))
                    throw runtime_error("Outside the content folders: " + asset.path);
                verify(asset);
                if (!asset.exists && asset.status == Status::missing)
                {
                    if (asset.restore.has_value() == asset.relinked)
                        throw runtime_error("No unambiguous repair for " + asset.path);
                    if (asset.restore)
                    {
                        verify_repair(*asset.restore);
                        restores.push_back({&asset});
                    }
                    // Recovered files and corrected links keep their ownership records.
                    continue;
                }
                if (asset.exists && asset.status == Status::unused && (cache || !asset.owners.empty()))
                    changes.push_back({&asset, relative, {}, {}});
                else if (asset.exists || asset.status != Status::stale || asset.owners.empty())
                    throw runtime_error("Invalid cleanup candidate: " + asset.path);

                for (const auto& owner : asset.owners)
                {
                    const auto& world = verified.assets.at(owner.world);
                    const auto stem = world.absolute_path.stem().generic_u8string();
                    const auto directory = project_paths::resources(string(stem.begin(), stem.end()));
                    const fs::path expected = fs::path(u8string(directory.begin(), directory.end())) / u8string(owner.name.begin(), owner.name.end());
                    if (!world.exists || world.absolute_path.extension() != ".world" ||
                        !world_resources::IsOwnedFileName(owner.name) || expected.lexically_normal() != relative)
                        throw runtime_error("Ownership does not match " + asset.path);
                    edits[owner.world].insert(owner.name);
                }
            }
            const size_t files = changes.size() - documents;
            for (const auto& [index, names] : edits)
            {
                const auto& world = verified.assets.at(index);
                const auto backup = "worlds" / relative_to(world.absolute_path, roots.worlds);
                verify(world);
                changes.push_back({&world, backup, to_string(index) + ".pending",
                                   without_retired_entries(read_document(world.absolute_path), names)});
            }
            if (changes.empty() && restores.empty())
                return {true, "Nothing to repair or clean.", {}};

            // Finish all preparation before touching any original. The recovery
            // tree mirrors the checkout so the user can copy individual files back.
            if (!changes.empty())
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

            // copy_options::none refuses to replace an existing file, even if
            // one appeared between the last check and the actual copy.
            for (auto& restore : restores)
            {
                const auto& target = *restore.target;
                const auto& repair = *target.restore;
                prepare_folder(target.absolute_path.parent_path(), created);
                verify(target);
                verify_repair(repair);
                if (!fs::copy_file(repair.source, target.absolute_path, fs::copy_options::none))
                    throw runtime_error("Could not restore " + target.path);
                ++copied;
                restore.written = fs::last_write_time(target.absolute_path);
                verify_repair(repair);
                if (!exists_without_links(target.absolute_path) || fs::file_size(target.absolute_path) != repair.bytes ||
                    !same_contents(target.absolute_path, repair.source))
                    throw runtime_error("Could not verify the restored file " + target.path);
            }

            // A stale or relinked target can reappear while copying large assets.
            for (const auto& asset : verified.assets)
                if (asset.cleanable && !asset.exists && !asset.restore)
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
                        read_document(change.staged) != change.replacement || read_document(path) != read_document(change.backup))
                        throw runtime_error("Document changed during cleanup: " + change.source->path);
                    fs::rename(change.staged, path);
                }
                ++committed;
            }
            for (const auto& restore : restores)
                verify_repair(*restore.target->restore);
            auto count = [&](const char* verb, size_t amount, const char* item, const char* suffix = "")
            {
                if (!amount) return;
                if (!result.message.empty()) result.message += " ";
                result.message += string(verb) + " " + to_string(amount) + " " + item + (amount == 1 ? "" : "s") + suffix + ".";
            };
            count("Restored", copied, "file");
            count("Repaired", documents, "document");
            count("Moved", files, "file", " to recovery");
            count("Updated", edits.size(), "world");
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
                        !present || read_document(path) != change.replacement))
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
            while (copied)
            {
                const auto& restore = restores[--copied];
                const auto& path = restore.target->absolute_path;
                const auto& repair = *restore.target->restore;
                try
                {
                    if (!exists_without_links(path)) continue;
                    verify_repair(repair);
                    if (!fs::is_regular_file(path) || fs::hard_link_count(path) != 1 ||
                        fs::last_write_time(path) != restore.written || fs::file_size(path) != repair.bytes ||
                        !same_contents(path, repair.source) || !fs::remove(path))
                        restored = false;
                }
                catch (const exception&)
                {
                    restored = false;
                }
            }
            for (auto it = created.rbegin(); it != created.rend(); ++it)
            {
                try
                {
                    if (exists_without_links(*it) && fs::is_directory(*it) && fs::is_empty(*it))
                        fs::remove(*it);
                }
                catch (const exception&)
                {
                    restored = false;
                }
            }
            result.message = string(error.what()) + (restored ? " No project changes were kept." :
                " Rollback was incomplete. Review the affected files before retrying.");
        }
        return result;
    }
}
