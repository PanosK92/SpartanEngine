/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "ProjectHealth.h"
#include "ProjectReferences.h"
#include "WorldResources.h"
#include "../resource/ResourceCache.h"

namespace spartan::project_health
{
    using namespace std;
    namespace fs = std::filesystem;

    namespace
    {
        using detail::Kind;

        string text(const fs::path& path)
        {
            const auto utf8 = path.generic_u8string();
            return string(utf8.begin(), utf8.end());
        }

        fs::path from_utf8(const string& value)
        {
            return fs::path(u8string(value.begin(), value.end()));
        }

        string key(const fs::path& path)
        {
            string value = text(path.lexically_normal());
#ifdef _WIN32
            for (char& c : value)
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
#endif
            return value;
        }

        fs::path trim_directory(const fs::path& path)
        {
            fs::path absolute = fs::absolute(path).lexically_normal();
            if (!absolute.has_filename()) absolute = absolute.parent_path();
            return absolute;
        }

        fs::path resource_directory(const Roots& roots, const fs::path& world)
        {
            const auto local = world.lexically_relative(roots.project);
            const bool embedded = !local.empty() && *local.begin() != "..";
            return (embedded ? world.parent_path() : roots.project) / (world.stem() += "_resources");
        }

        // Old worlds stored only the resource name. Prefer the current type folder,
        // but respect legacy flat files, including missing entries still in the ledger.
        fs::path native_path(const fs::path& dir, const string& name, const auto& known)
        {
            const auto file = from_utf8(name).filename();
            const auto typed = dir / world_resources::GetTypeDirectory(name) / file;
            if (!known(typed) && known(dir / file)) return dir / file;
            return typed;
        }

        fs::path resolve(const Roots& roots, const fs::path& source, const detail::Reference& reference)
        {
            string target = reference.target;
            replace(target.begin(), target.end(), '\\', '/');
            if (target.starts_with("//")) return {};
            fs::path path = from_utf8(target).lexically_normal();
            if (path.is_absolute()) return path;
            if (path.empty() || path.has_root_name()) return {};
            if (reference.kind == Kind::relative)
                return (source.parent_path() / path).lexically_normal();
            const auto first = *path.begin();
            if (key(first) == "project")
                return (roots.project / path.lexically_relative(first)).lexically_normal();
            if (key(first) == "data")
                return (roots.project.parent_path() / path).lexically_normal();
            if (key(first) == "worlds")
                return (roots.worlds.parent_path() / path).lexically_normal();
            return (source.parent_path() / path).lexically_normal();
        }

        // Ownership is a record of a previous save. Only a real dependency should keep an asset alive.
        struct Index
        {
            Report report;
            map<string, size_t> files;
            unordered_multimap<string, size_t> stems;
            vector<size_t> worlds;
            unordered_set<size_t> managed;
            unordered_set<size_t> orphan_cache;
            unordered_set<size_t> loaded;
            unordered_set<size_t> unsafe;
            unordered_set<string> world_names;

            size_t add(const fs::path& file, const string& label, bool exists = true)
            {
                auto [it, inserted] = files.emplace(key(file), report.assets.size());
                if (!inserted) return it->second;

                Asset& asset = report.assets.emplace_back();
                asset.path = label;
                asset.absolute_path = file;
                asset.exists = exists;
                if (exists)
                {
                    asset.bytes = fs::file_size(file);
                    asset.modified = fs::last_write_time(file);
                    if (label.starts_with("project/")) report.total_bytes += asset.bytes;
                    if (key(file.extension()) == ".world")
                    {
                        worlds.push_back(it->second);
                        world_names.insert(key(file.stem()));
                    }
                    if (label.starts_with("project/") && world_resources::IsOwnedFileName(text(file.filename())))
                        stems.emplace(key(file.stem()), it->second);
                }
                return it->second;
            }

            void edge(size_t from, size_t to, const string& detail)
            {
                if (from == to) return;
                report.assets[from].outgoing.push_back({to, detail});
                report.assets[to].incoming.push_back({from, detail});
            }

            // Refuse to make a cleanup plan from a partial or redirected tree.
            template<class Visit>
            void walk(const fs::path& folder, Visit visit)
            {
                if (!fs::exists(folder)) return;
                if (detail::IsLink(folder)) throw runtime_error("Linked root: " + text(folder));
                for (fs::recursive_directory_iterator it(folder), end; it != end; ++it)
                {
                    const fs::path& path = it->path();
                    const auto name = path.filename();
                    if (name == ".git" || name == "__pycache__" || name == "thumbnails" ||
                        name == "node_modules" || name == "project.7z")
                    {
                        it.disable_recursion_pending();
                        continue;
                    }
                    if (detail::IsLink(path))
                    {
                        it.disable_recursion_pending();
                        report.errors.push_back("Skipped link: " + text(path));
                        continue;
                    }
                    if (it->is_directory())
                    {
                        if (name == "generated_cache") it.disable_recursion_pending();
                        continue;
                    }
                    if (it->is_regular_file()) visit(path);
                }
            }

            void inventory()
            {
                const Roots& roots = report.roots;
                if (!fs::is_directory(roots.project)) throw runtime_error("The project directory is missing.");
                auto gather_worlds = [&](const fs::path& folder, const string& base)
                {
                    walk(folder, [&](const fs::path& file)
                    {
                        if (key(file.extension()) == ".world") add(file, base + text(file.lexically_relative(folder)));
                    });
                };
                gather_worlds(roots.worlds, "worlds/");
                const auto local = roots.project.parent_path() / "worlds";
                if (local != roots.worlds) gather_worlds(local, "binaries/worlds/");
                walk(roots.project, [&](const fs::path& file)
                {
                    add(file, "project/" + text(file.lexically_relative(roots.project)));
                });
                if (worlds.empty()) report.errors.emplace_back("No saved worlds were found.");

                // A cache key is not a path reference. Never infer that individual entries in
                // a live world's cache are unused. Only retire known outputs of removed worlds.
                for (const auto& entry : fs::directory_iterator(roots.project))
                {
                    const auto folder = entry.path();
                    const string name = key(folder.filename());
                    constexpr string_view suffix = "_resources";
                    if (!name.ends_with(suffix) || world_names.contains(name.substr(0, name.size() - suffix.size())) ||
                        detail::IsLink(folder) || !entry.is_directory())
                        continue;
                    const auto cache = folder / "generated_cache";
                    walk(cache, [&](const fs::path& file)
                    {
                        const string stem = text(file.stem());
                        const bool hashed = file.parent_path().parent_path() == cache &&
                            (file.extension() == ".bin" || file.extension() == ".mesh") && !stem.empty() &&
                            stem.find_first_not_of("0123456789") == string::npos;
                        if (hashed || file == cache / "world.pack")
                        {
                            const size_t id = add(file, "project/" + text(file.lexically_relative(roots.project)));
                            orphan_cache.insert(id);
                            managed.insert(id);
                        }
                    });
                }
            }

            void ownership(size_t index, const vector<string>& names)
            {
                const Roots& roots = report.roots;
                const auto world = report.assets[index].absolute_path;
                const bool editable = !report.assets[index].path.starts_with("binaries/worlds/");
                const auto parent = resource_directory(roots, world);
                for (const auto& name : names)
                {
                    if (!world_resources::IsOwnedFileName(name))
                    {
                        report.errors.push_back("Invalid ownership in " + text(world.filename()) + ": " + name);
                        continue;
                    }
                    const auto file = parent / from_utf8(name);
                    const auto id = add(file, "project/" + text(file.lexically_relative(roots.project)), false);
                    report.assets[id].owners.push_back({index, name});
                    report.assets[index].owned_files.push_back(id);
                    if (!editable) unsafe.insert(id);
                    managed.insert(id);
                }
            }

            void parse(const fs::path& source, const string& label, bool external)
            {
                auto refs = detail::ExtractFile(source);
                if (!refs.error.empty()) report.errors.push_back(label + " - " + refs.error);
                if (refs.links.empty() && refs.owned.empty()) return;
                const auto& roots = report.roots;
                const string root = key(roots.project) + "/";
                const string data = key(roots.project.parent_path() / "data") + "/";
                const bool world = key(source.extension()) == ".world";
                const auto local = world ? resource_directory(roots, source) : source.parent_path();
                size_t from = SIZE_MAX;
                unordered_set<size_t> edges;
                auto connect = [&](size_t to, const string& why)
                {
                    if (!edges.insert(to).second) return;
                    if (from == SIZE_MAX) from = add(source, label);
                    edge(from, to, why);
                };
                if (world && !refs.owned.empty())
                {
                    from = add(source, label);
                    ownership(from, refs.owned);
                }

                for (const auto& ref : refs.links)
                {
                    if (ref.target.empty()) continue;
                    if (ref.kind == Kind::name || ref.kind == Kind::fallback)
                    {
                        const auto name = from_utf8(ref.target);
                        const auto [begin, end] = stems.equal_range(key(name.stem()));
                        bool found = false;
                        for (auto it = begin; it != end; ++it)
                        {
                            const auto& file = report.assets[it->second].absolute_path;
                            if (key(file.filename()) != key(name)) continue;
                            if (!world || file.parent_path() == local ||
                                key(file) == key(local / world_resources::GetTypeDirectory(ref.target) / name))
                            {
                                connect(it->second, ref.detail);
                                found = true;
                            }
                        }
                        if (!found && ref.kind == Kind::name && world)
                        {
                            const auto expected = native_path(local, ref.target, [&](const auto& p) { return files.contains(key(p)); });
                            const auto id = add(expected, "project/" + text(expected.lexically_relative(roots.project)), false);
                            connect(id, ref.detail);
                        }
                        continue;
                    }
                    const fs::path target = resolve(roots, source, ref);
                    const string lookup = key(target);
                    if (ref.kind == Kind::prefix)
                    {
                        if (!lookup.starts_with(root) || lookup == root) continue;
                        for (auto it = files.lower_bound(lookup); it != files.end() && it->first.starts_with(lookup); ++it)
                        {
                            if (report.assets[it->second].exists) connect(it->second, ref.detail);
                        }
                        continue;
                    }
                    const bool optional = external || ref.kind == Kind::optional;
                    auto it = files.find(lookup);
                    if (it == files.end())
                    {
                        if (optional || (!lookup.starts_with(root) && !lookup.starts_with(data))) continue;
                        const bool found = fs::is_regular_file(target);
                        const auto id = add(target, text(target.lexically_relative(roots.project.parent_path())), found);
                        connect(id, ref.detail);
                    }
                    else if (!optional || report.assets[it->second].exists)
                    {
                        connect(it->second, ref.detail);
                    }
                }
            }

            void scan_files()
            {
                static const unordered_set<string> documents = {
                    ".world", ".prefab", ".xml", ".lua", ".car", ".particle", ".gltf", ".glb", ".json",
                    ".obj", ".mtl", ".py", ".mjs", ".js", ".txt", ".md", ".ini", ".csv", ".bat", ".ps1"
                };
                // Adding unresolved paths can reallocate the asset array, so keep no references across parse().
                const size_t count = report.assets.size();
                for (size_t i = 0; i < count; ++i)
                {
                    const fs::path file = report.assets[i].absolute_path;
                    if (documents.contains(key(file.extension())))
                    {
                        const string label = report.assets[i].path;
                        parse(file, label, false);
                    }
                }
                const auto& repo = report.roots.repository;
                if (!repo.empty())
                {
                    for (const char* area : {"source", "tools", "data", "docs"})
                    {
                        walk(repo / area, [&](const fs::path& file)
                        {
                            // This extractor contains example filenames and fallback rules, not asset loads.
                            if (file == repo / "source/world/ProjectReferences.cpp") return;
                            const string extension = key(file.extension());
                            if (documents.contains(extension) || extension == ".h" || extension == ".cpp" ||
                                extension == ".hpp" || extension == ".inl" || extension == ".hlsl" || extension == ".hlsli")
                                parse(file, text(file.lexically_relative(repo)), true);
                        });
                    }
                }
            }

            void implicit_links()
            {
                for (size_t id : worlds)
                {
                    const auto& world = report.assets[id].absolute_path;
                    const auto dir = resource_directory(report.roots, world);
                    auto link = [&](const fs::path& path, const string& reason)
                    {
                        auto it = files.find(key(path));
                        if (it != files.end() && report.assets[it->second].exists) edge(id, it->second, reason);
                    };
                    const auto stem = text(world.stem());
                    link(dir / "scripts" / (world.stem() += ".lua"), "World companion script");
                    link(report.roots.project / "previews" / (world.stem() += ".png"), "World launcher preview");
                    link(report.roots.project / ("sequencer_" + stem + ".xml"), "World timeline");
                    for (const char* file : {"terrain_cache.bin", "terrain_maps_cache.bin", "terrain_sculpt.bin"})
                        link(dir / file, "Terrain data");
                    for (const char* area : {"wildlife", "guardrail", "brushes"})
                    {
                        const string prefix = key(dir / area) + "/";
                        for (auto it = files.lower_bound(prefix); it != files.end() && it->first.starts_with(prefix); ++it)
                        {
                            const Asset& asset = report.assets[it->second];
                            if (asset.exists && asset.absolute_path.parent_path() == dir / area)
                                edge(id, it->second, string("Loaded by convention from ") + area + "/");
                        }
                    }
                }
                for (size_t id = 0; id < report.assets.size(); ++id)
                {
                    const auto& file = report.assets[id].absolute_path;
                    const string ext = key(file.extension());
                    if (ext != ".gltf" && ext != ".glb" && ext != ".fbx") continue;
                    auto companion = files.find(key(fs::path(file).replace_extension(".groom")));
                    if (companion != files.end() && report.assets[companion->second].exists)
                        edge(id, companion->second, "Strand hair companion");
                }
                for (const auto& resource : ResourceCache::GetResourcesSnapshot())
                {
                    if (!resource || resource->GetResourceFilePath().empty()) continue;
                    auto it = files.find(key(fs::absolute(resource->GetResourceFilePath())));
                    if (it != files.end()) loaded.insert(it->second);
                }
            }

            void plan_repairs()
            {
                if (!report.errors.empty()) return;
                const fs::path recovery = report.roots.project.parent_path() / "project_recovery";
                vector<fs::path> backups;
                if (fs::is_directory(recovery) && !detail::IsLink(recovery))
                {
                    for (const auto& run : fs::directory_iterator(recovery))
                        if (run.is_directory() && !detail::IsLink(run.path()))
                            backups.push_back(run.path() / "project");
                }
                map<size_t, vector<size_t>> images;
                for (size_t i = 0; i < report.assets.size(); ++i)
                {
                    auto& asset = report.assets[i];
                    if (asset.exists || asset.incoming.empty() || !asset.path.starts_with("project/") || unsafe.contains(i))
                        continue;
                    const auto& path = asset.absolute_path;
                    // Only restore a native file at its exact previous path. Two versions
                    // require a choice, and generic names such as normal.texture collide.
                    if (world_resources::IsOwnedFileName(text(path.filename())))
                    {
                        const auto relative = path.lexically_relative(report.roots.project);
                        if (relative.empty() || *relative.begin() == "..") continue;
                        for (const auto& folder : backups)
                        {
                            const auto source = folder / relative;
                            if (!fs::is_regular_file(source) || detail::IsLink(source) || !fs::file_size(source)) continue;
                            if (asset.restore) { asset.restore.reset(); break; }
                            asset.restore = Repair{source, fs::file_size(source), fs::last_write_time(source)};
                        }
                    }
                    if (asset.restore || asset.incoming.size() != 1) continue;
                    const Link& link = asset.incoming.front();
                    const auto& doc = report.assets[link.asset];
                    if (doc.path.starts_with("project/") && doc.absolute_path.extension() == ".gltf" &&
                        link.detail.starts_with("images[") && path.parent_path() == doc.absolute_path.parent_path() / "textures" &&
                        files.contains(key(doc.absolute_path.parent_path() / path.filename())))
                        images[link.asset].push_back(i);
                }
                for (const auto& [index, ids] : images)
                {
                    auto& doc = report.assets[index];
                    vector<string> filenames;
                    for (size_t id : ids) filenames.push_back(text(report.assets[id].absolute_path.filename()));
                    doc.replacement = detail::RepairImageUris(doc.absolute_path, filenames);
                    if (!doc.replacement.empty())
                        for (size_t id : ids) report.assets[id].relinked = true;
                }
            }

            void classify()
            {
                // Start at every retained file, including scripts, prefabs and library imports.
                // Only engine-owned assets in an unreachable component can be retired as a group.
                vector<bool> live(report.assets.size(), false);
                vector<size_t> queue;
                auto keep = [&](size_t id)
                {
                    if (!live[id])
                    {
                        live[id] = true;
                        queue.push_back(id);
                    }
                };
                for (size_t id = 0; id < report.assets.size(); ++id)
                {
                    const Asset& asset = report.assets[id];
                    if (!managed.contains(id) || unsafe.contains(id) || loaded.contains(id) || !asset.exists) keep(id);
                }
                for (size_t next = 0; next < queue.size(); ++next)
                    for (const Link& link : report.assets[queue[next]].outgoing) keep(link.asset);

                for (size_t id = 0; id < report.assets.size(); ++id)
                {
                    Asset& asset = report.assets[id];
                    auto mark = [&](Status status, string reason, bool cleanable = false)
                    {
                        asset.status = status;
                        asset.reason = move(reason);
                        asset.cleanable = cleanable && report.errors.empty() && !unsafe.contains(id);
                        if (asset.cleanable)
                        {
                            ++report.cleanup_count;
                            report.cleanup_bytes += asset.bytes;
                        }
                    };

                    if (!asset.exists)
                    {
                        if (asset.restore)
                            mark(Status::missing, "Restore the original file from " + text(asset.restore->source), true);
                        else if (asset.relinked)
                            mark(Status::missing, "Reconnect the model to the texture beside it and back up the original model.", true);
                        else if (!asset.incoming.empty())
                            mark(Status::missing, "A saved reference points to a missing file. Restore it or fix the path.");
                        else
                            mark(Status::stale, "Only an ownership record remains. Cleanup removes that record.", true);
                    }
                    else if (!live[id])
                    {
                        mark(Status::unused, orphan_cache.contains(id)
                            ? "Generated cache for a world that no longer exists. Cleanup moves it to recovery."
                            : "World-owned file with no path from a retained asset. Cleanup moves it to recovery.", true);
                    }
                    else if (loaded.contains(id) && asset.incoming.empty())
                        mark(Status::protected_asset, "Loaded by the running engine.");
                    else if (!asset.incoming.empty())
                        mark(Status::referenced, "Used by the files listed below.");
                    else if (asset.absolute_path.extension() == ".world")
                        mark(Status::referenced, "Saved world.");
                    else if (!asset.path.starts_with("project/"))
                        mark(Status::referenced, "Engine or tool source.");
                    else if (unsafe.contains(id))
                        mark(Status::protected_asset, "Ownership is outside the main worlds folder.");
                    else if (asset.path.starts_with("project/previews/") || asset.path.starts_with("project/models/") ||
                             asset.path.starts_with("project/materials/") || asset.path.starts_with("project/audio/") ||
                             asset.path.starts_with("project/sequencer_") || asset.path.find("/sources/") != string::npos ||
                             asset.path.find("/concept/") != string::npos || asset.path.ends_with(".car") ||
                             asset.path.ends_with(".blend") || asset.path.ends_with(".md") || asset.path.ends_with(".py") ||
                             asset.path.ends_with(".txt") || asset.path.ends_with(".json") || asset.path.ends_with(".lua"))
                        mark(Status::protected_asset, "Source, script or library asset. It may be loaded by convention.");
                    else
                        mark(Status::unused, "No static reference found. Review manually because the world does not own this file.");
                }
            }
        };
    }

    Roots GetRoots()
    {
        const fs::path project = trim_directory(ResourceCache::GetProjectDirectory());
        const fs::path repo = project.parent_path().parent_path();
        fs::path worlds = repo / "worlds";
        if (!fs::is_directory(worlds)) worlds = project.parent_path() / "worlds";
        return {project, worlds, repo};
    }

    Report Scan(const Roots& roots)
    {
        Index index;
        auto start = chrono::steady_clock::now();
        try
        {
            index.report.roots = roots;
            index.inventory();
            index.scan_files();
            index.implicit_links();
            index.plan_repairs();
            index.classify();
        }
        catch (const exception& error)
        {
            index.report.errors.emplace_back(error.what());
        }
        index.report.seconds = chrono::duration<double>(chrono::steady_clock::now() - start).count();
        return move(index.report);
    }

    // The loader already resolved native assets, including legacy names and material dependencies.
    // Check the direct links against that set without crawling the rest of the project on every load.
    void ReportWorld(const string& path, const pugi::xml_node& world, const vector<string>& native,
                     const map<string, string>& missing_material_inputs)
    {
        try
        {
            const Roots roots = GetRoots();
            const auto file = fs::absolute(path).lexically_normal();
            const auto dir = resource_directory(roots, file);
            const auto references = detail::ExtractXml(world);
            unordered_set<string> in_use;
            for (const string& name : native) in_use.insert(key(fs::absolute(name)));
            set<string> missing, stale, indirect;
            unordered_set<string> ledger(references.owned.begin(), references.owned.end());
            for (const auto& ref : references.links)
            {
                if (ref.kind != Kind::path && ref.kind != Kind::relative && ref.kind != Kind::name) continue;
                const auto target = ref.kind == Kind::name
                    ? native_path(dir, ref.target, [&](const auto& p) {
                        return in_use.contains(key(p)) || ledger.contains(text(p.lexically_relative(dir)));
                    })
                    : resolve(roots, file, ref);
                if (target.empty() || !in_use.insert(key(target)).second) continue;
                error_code ec;
                if (!fs::is_regular_file(target, ec))
                    missing.insert(ref.target + " (" + ref.detail + ")");
            }
            for (const auto& [input, material] : missing_material_inputs)
            {
                if (detail::IsPackedTexture(input) || !in_use.insert(key(fs::absolute(from_utf8(input)))).second) continue;
                missing.insert(input + " (" + text(from_utf8(material).filename()) + ")");
            }
            for (const auto& name : references.owned)
            {
                if (!world_resources::IsOwnedFileName(name))
                {
                    stale.insert(name);
                    continue;
                }
                const fs::path target = dir / from_utf8(name);
                if (in_use.contains(key(target))) continue;
                error_code ec;
                if (!fs::is_regular_file(target, ec)) stale.insert(name);
                else indirect.insert(name);
            }

            auto list = [](const set<string>& paths)
            {
                string result;
                size_t count = 0;
                for (const string& value : paths)
                {
                    if (count++ == 4) { result += ", ..."; break; }
                    result += (result.empty() ? "" : ", ") + value;
                }
                return result;
            };
            const string name = text(file.filename());
            if (!missing.empty())
                SP_LOG_ERROR("Project Health | %s | %zu missing %s | %s", name.c_str(), missing.size(),
                    missing.size() == 1 ? "dependency" : "dependencies", list(missing).c_str());
            if (!stale.empty())
                SP_LOG_WARNING("Project Health | %s | %zu stale ownership %s | %s", name.c_str(), stale.size(),
                    stale.size() == 1 ? "record" : "records", list(stale).c_str());
            if (!indirect.empty())
                SP_LOG_INFO("Project Health | %s | %zu owned files without direct references. Check indirect uses in Project Health. %s",
                    name.c_str(), indirect.size(), list(indirect).c_str());
        }
        catch (const exception& error)
        {
            SP_LOG_WARNING("Project Health could not check %s: %s", path.c_str(), error.what());
        }
    }
}
