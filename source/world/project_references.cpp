/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "project_references.h"
#include "resource/project_paths.h"
#include "../mcp/mcp_json.h"
#include <charconv>

namespace spartan::project_health::detail
{
    bool IsPackedTexture(std::string_view path)
    {
        return path.find(".tex_packed") != std::string_view::npos ||
            (path.ends_with(".texture") && path.find("_packed_slot") != std::string_view::npos);
    }

    namespace
    {
        using namespace std;
        namespace fs = filesystem;

        string utf8(const fs::path& path)
        {
            const auto bytes = path.generic_u8string();
            return string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        }

        string_view trim(string_view s)
        {
            constexpr string_view whitespace = " \t\r\n";
            size_t first = s.find_first_not_of(whitespace);
            return first == string_view::npos ? string_view{} : s.substr(first, s.find_last_not_of(whitespace) + 1 - first);
        }

        bool rooted(string_view s)
        {
            if (s.starts_with("./") || s.starts_with(".\\")) s.remove_prefix(2);
            return (s.find_first_of("/\\") != string_view::npos && project_paths::is_content(s)) ||
                   s.starts_with("data/") || s.starts_with("Data/") || s.starts_with("worlds/") ||
                   s.starts_with("/") || (s.size() > 2 && s[1] == ':' && s[2] == '/');
        }

        bool has_extension(string_view s)
        {
            const size_t dot = s.find_last_of("/.");
            return dot != string_view::npos && dot != 0 && s[dot] == '.' && dot + 1 < s.size() &&
                   isalpha(static_cast<unsigned char>(s[dot + 1])) && s.size() - dot <= 16;
        }

        bool native_file(string_view name)
        {
            return name.ends_with(".mesh") || name.ends_with(".xml") || name.ends_with(".texture");
        }

        // Repeated prefab instances and terrain scatter can reference the same asset thousands of times.
        struct Collector
        {
            References result;
            unordered_set<string> seen;

            void add(string target, const string& detail, Kind kind = Kind::path)
            {
                if (target.empty() || target == "N/A" || target.starts_with("builtin/") || target.starts_with("data:") ||
                    target.find("://") != string::npos || target.find('\0') != string::npos)
                    return;
                replace(target.begin(), target.end(), '\\', '/');
                if (kind != Kind::relative && target.starts_with("Data/")) target[0] = 'd';
                if (kind == Kind::path && !rooted(target)) kind = Kind::relative;
                if (seen.insert(target + static_cast<char>(kind)).second)
                    result.links.push_back({move(target), detail, kind});
            }
        };

        void xml_node_links(Collector& out, pugi::xml_node node, bool world)
        {
            const string_view tag = node.name();
            for (const auto attr : node.attributes())
            {
                const string_view key = attr.name();
                string_view value = trim(attr.value());
                if (value.empty()) continue;

                // Prefab override paths are hierarchy selectors. Packaging uses car filenames as keys.
                if ((tag == "prefab_override" && key == "path") ||
                    (key == "file" && string_view(node.parent().name()) == "vehicle_packaging"))
                    continue;

                if (key == "mesh_name" || key == "material_name" || key == "texture_name")
                {
                    if (key == "mesh_name" && (value == "standard_cube" || value == "standard_quad" ||
                        value == "standard_cone" || value == "standard_cylinder" || value == "standard_sphere" || value == "ocean"))
                        continue;
                    if (key == "material_name" && (value == "water_fft" || value.starts_with("water_body"))) continue; // created by Water
                    const char* path = key == "mesh_name" ? "mesh_path" : key == "texture_name" ? "texture_path" : "material_path";
                    // Render::Load retries by name when the path cannot be loaded. Only worlds
                    // have a native search scope for this fallback, unlike a shared prefab.
                    const bool fallback = *node.attribute(path).value() != '\0';
                    if ((!fallback || world) && !(key == "material_name" && node.attribute("material_default").as_bool()))
                    {
                        if (native_file(value))
                            value = value.substr(0, value.rfind('.'));
                        const string detail = fallback ? "fallback for " + string(tag) + "." + path : string(tag) + "." + string(key);
                        const char* extension = key == "mesh_name" ? ".mesh" : key == "texture_name" ? ".texture" : ".xml";
                        out.add(string(value) + extension, detail, fallback ? Kind::fallback : Kind::name);
                    }
                    continue;
                }

                if (key != "path" && key != "file" && !key.ends_with("_path") && !key.ends_with("_file") &&
                    key != "model" && key != "mesh_variants" && key != "car_prefab" && key != "ies_profile" &&
                    key != "material_folder" && key != "src" && !rooted(value))
                    continue;

                const string detail = string(tag) + "." + string(key);
                while (!value.empty())
                {
                    const size_t end = value.find(';');
                    const string_view item = trim(value.substr(0, end));
                    if (key == "material_folder" || item.ends_with('/'))
                        out.add(string(item) + (item.ends_with('/') ? "" : "/"), detail, Kind::prefix);
                    else if (has_extension(item))
                    {
                        out.add(string(item), detail, IsPackedTexture(item) ? Kind::optional : Kind::path);
                    }
                    if (end == string_view::npos) break;
                    value.remove_prefix(end + 1);
                }
            }
            if (const char* text = node.child_value(); *text)
            {
                const string_view value = trim(text);
                if ((rooted(value) || tag == "texture" || tag == "file" || tag == "path" || tag.ends_with("_path")) && has_extension(value))
                    out.add(string(value), string(tag));
            }
        }

        void scan_xml(Collector& out, pugi::xml_node root)
        {
            if (root.type() == pugi::node_document)
            {
                root = root.first_child();
                while (root && root.type() != pugi::node_element) root = root.next_sibling();
            }
            if (string_view(root.name()) == "car" && !root.child("packaging"))
                out.add("../packaging.xml", "vehicle packaging", Kind::optional);
            const bool world = string_view(root.name()) == "World";

            // The ownership ledger grants the saver permission to prune files. It is never a load dependency.
            for (auto node = root; node; )
            {
                if (world && node.parent() == root && string_view(node.name()) == "OwnedResources")
                {
                    for (const auto resource : node.children("Resource"))
                        if (auto file = resource.attribute("file")) out.result.owned.emplace_back(file.value());
                }
                else if (node.type() == pugi::node_element)
                {
                    xml_node_links(out, node, world);
                    if (node.first_child())
                    {
                        node = node.first_child();
                        continue;
                    }
                }
                while (node != root && !node.next_sibling()) node = node.parent();
                if (node == root) break;
                node = node.next_sibling();
            }
            // When both lookups resolve to the same file, show the explicit path in the inspector.
            if (world)
                stable_partition(out.result.links.begin(), out.result.links.end(), [](const Reference& link) { return link.kind != Kind::fallback; });
        }

        // When a saved packed slot is absent, Material::LoadFromFile tries the material's directory
        // and, for managed materials, the neighbouring textures directory.
        void packed_slots(Collector& out, const fs::path& file)
        {
            const string base = utf8(file.stem()) + "_packed_slot";
            const bool managed = file.parent_path().filename() == "materials";
            for (int slot = 0; slot != 4; ++slot)
            {
                for (const char* suffix : { ".tex_packed.texture", ".texture" })
                {
                    const string name = base + to_string(slot) + suffix;
                    out.add(name, "packed texture fallback", Kind::optional);
                    if (managed) out.add("../textures/" + name, "packed texture fallback", Kind::optional);
                }
            }
        }

        string decode_uri(string_view uri)
        {
            string path;
            for (size_t i = 0; i < uri.size(); ++i)
            {
                if (uri[i] == '%' && i + 2 < uri.size())
                {
                    unsigned int byte = 0;
                    const auto end = uri.data() + i + 3;
                    if (from_chars(end - 2, end, byte, 16).ptr == end)
                    {
                        path.push_back(static_cast<char>(byte));
                        i += 2;
                        continue;
                    }
                }
                path.push_back(uri[i]);
            }
            return path;
        }

        void scan_gltf(Collector& out, const fs::path& file, const string& text)
        {
            mcp_json::value model;
            if (!mcp_json::parse(text, model, out.result.error)) return;
            const string folder = utf8(file.parent_path().filename());
            for (const string channel : { "buffers", "images", "materials" })
            {
                const auto* values = model.find(channel);
                if (!values) continue;
                size_t index = 0;
                for (const auto& item : values->array_items)
                {
                    const string detail = channel + "[" + to_string(index) + "]";
                    if (channel == "materials")
                    {
                        // ModelImporter uses snake case, prefixing collisions with the model folder.
                        const string name = FileSystem::ToSnakeCase(item.member_string("name", ""));
                        const bool generic = name == "unnamed" || name == "empty" || name == "default" || name == "default_material" ||
                                             name == "defaultmaterial" || name == "material" || name == "none";
                        if (!generic) out.add(name + ".xml", detail, Kind::optional);
                        const string scoped = folder + "_" + (generic ? to_string(index) : name);
                        out.add(scoped + ".xml", detail, Kind::optional);
                        // Later collisions acquire a numeric suffix chosen at import time.
                        out.add(scoped + "_", detail + " numbered variants", Kind::prefix);
                    }
                    else if (const auto* uri = item.find("uri"); uri && !uri->string_value.starts_with("data:"))
                    {
                        out.add(decode_uri(uri->string_value), detail + ".uri", Kind::relative);
                    }
                    ++index;
                }
            }
        }

        // Geometry packets contain millions of coordinates and a few string fields. Scan just
        // those strings to avoid materialising their arrays and retain paths with spaces or commas.
        void scan_json(Collector& out, string_view text)
        {
            string key;
            for (size_t pos = 0; (pos = text.find('"', pos)) != string_view::npos; )
            {
                const size_t begin = pos++;
                while (pos < text.size() && text[pos] != '"') pos += text[pos] == '\\' ? 2 : 1;
                if (pos >= text.size()) break;
                string value(text.substr(begin + 1, pos - begin - 1));
                ++pos;
                if (value.find('\\') != string::npos)
                {
                    mcp_json::value decoded;
                    string error;
                    if (mcp_json::parse(string(text.substr(begin, pos - begin)), decoded, error))
                        value = move(decoded.string_value);
                }
                const size_t next = text.find_first_not_of(" \t\n\r", pos);
                if (next < text.size() && text[next] == ':')
                    key = move(value);
                else if (rooted(value) || key == "uri" || key == "file" || key.ends_with("path") || key == "source")
                    out.add(key == "uri" ? decode_uri(value) : value, key, Kind::optional);
            }
        }

        struct LuaToken
        {
            string value;
            bool literal;
        };

        // Only fold quoted strings and simple assignments. Never run scripts during discovery.
        void lua_line(Collector& out, string_view line, const string& detail, bool& comment, unordered_map<string, string>& constants)
        {
            vector<LuaToken> tokens;
            while (!(line = trim(line)).empty())
            {
                if (comment)
                {
                    const size_t end = line.find("]]");
                    if (end == string_view::npos) break;
                    line.remove_prefix(end + 2);
                    comment = false;
                    continue;
                }
                if (line.starts_with("--[["))
                {
                    comment = true;
                    line.remove_prefix(4);
                    continue;
                }
                if (line.starts_with("--")) break;
                const char c = line.front();
                if (c == '"' || c == '\'' || line.starts_with("[["))
                {
                    const size_t begin = c == '[' ? 2 : 1;
                    size_t end = begin;
                    while (end < line.size() && (c == '[' ? !line.substr(end).starts_with("]]") : line[end] != c))
                        end += c != '[' && line[end] == '\\' ? 2 : 1;
                    tokens.push_back({string(line.substr(begin, end - begin)), true});
                    line.remove_prefix(min(line.size(), end + begin));
                    continue;
                }
                size_t size = line.starts_with("..") ? 2 : 1;
                if (isalpha(static_cast<unsigned char>(c)) || c == '_')
                {
                    while (size < line.size() && (isalnum(static_cast<unsigned char>(line[size])) || line[size] == '_')) ++size;
                }
                tokens.push_back({string(line.substr(0, size)), false});
                line.remove_prefix(size);
            }

            for (size_t i = 0; i < tokens.size(); ++i)
            {
                if (i && tokens[i - 1].value == "..") continue;
                string value;
                size_t end = i;
                bool dynamic = false;
                for (;;)
                {
                    if (end < tokens.size() && tokens[end].literal)
                        value += tokens[end].value;
                    else if (end < tokens.size() && constants.contains(tokens[end].value))
                        value += constants.at(tokens[end].value);
                    else
                    {
                        dynamic = true;
                        break;
                    }
                    if (end + 1 == tokens.size() || tokens[end + 1].value != "..") break;
                    end += 2;
                }
                if (value.empty()) continue;
                // An escaped byte or newline in a UI label is not a path separator.
                if (value.find('\\') != string::npos && value.find("\\\\") == string::npos && !rooted(value))
                    continue;
                replace(value.begin(), value.end(), '\\', '/');
                const bool assigned = (i == 2 || (i == 3 && tokens[0].value == "local")) && tokens[i - 1].value == "=";
                const bool load = (i >= 2 && (tokens[i - 2].value == "dofile" || tokens[i - 2].value == "loadfile")) ||
                                  (i && tokens[i - 1].value == "dofile");
                if (!tokens[i].literal && i == end && !load && !assigned) continue;
                if (assigned && !dynamic && (rooted(value) || value.find('/') != string::npos))
                    constants[tokens[i - 2].value] = value;

                if (const size_t marker = value.find_first_of("%*"); marker != string::npos)
                {
                    value.resize(marker);
                    dynamic = true;
                }
                if (dynamic || !has_extension(value))
                {
                    // An assigned directory alone is not a wildcard. Expand at its use sites instead.
                    const bool relative = dynamic && value.find('/') != string::npos && value.find(' ') == string::npos;
                    if (value != "/" && (dynamic || !assigned || !value.ends_with('/')) && (rooted(value) || relative))
                        out.add(value, detail, Kind::prefix);
                }
                else if (rooted(value) || load)
                    out.add(value, detail);
                else if (native_file(value))
                {
                    out.add(value, detail, Kind::optional);
                    out.add(value.substr(value.find_last_of('/') + 1), detail, Kind::fallback);
                }
                else if (value.find('/') != string::npos || FileSystem::IsEngineLuaFile(value) || value.ends_with(".prefab") || value.ends_with(".car"))
                    out.add(value, detail, Kind::optional);
            }
        }

        void source_line(Collector& out, string_view line, const string& detail)
        {
            // The engine also appends native filenames to World::GetResourceDirectory()
            // and retrieves loaded resources by name. Protect all matching files.
            for (size_t begin = 0; (begin = line.find('"', begin)) != string_view::npos; )
            {
                const size_t end = line.find('"', ++begin);
                if (end == string_view::npos) break;
                const auto value = line.substr(begin, end - begin);
                const auto before = trim(line.substr(0, begin - 1));
                begin = end + 1;
                if (value.empty() || rooted(value)) continue;
                if (native_file(value))
                    out.add(string(value.substr(value.find_last_of("/\\") + 1)), detail, Kind::fallback);
                else if (before.ends_with("GetByName<Material>(")) out.add(string(value) + ".xml", detail, Kind::fallback);
                else if (before.ends_with("GetByName<Mesh>(")) out.add(string(value) + ".mesh", detail, Kind::fallback);
                else if (before.ends_with("GetByName<RHI_Texture>(")) out.add(string(value) + ".texture", detail, Kind::fallback);
            }
            // Find a complete content folder before the first slash, including in
            // single-quoted scripts and documentation outside a string literal.
            for (size_t pos = 0; (pos = line.find_first_of("/\\", pos)) != string_view::npos; )
            {
                const size_t slash = pos++;
                size_t start = slash;
                while (start && (isalnum(static_cast<unsigned char>(line[start - 1])) || line[start - 1] == '_')) --start;
                if (start == slash || !project_paths::is_content(line.substr(start, slash - start))) continue;
                size_t prefix = start;
                if (prefix >= 2 && line.substr(prefix - 2, 2) == "./") prefix -= 2;
                const char before = prefix ? line[prefix - 1] : ' ';
                if (before == '/' || before == '\\') continue;
                const bool quoted = before == '"' || before == '\'';
                size_t end = line.find_first_of(quoted ? "\"'\r\n" : " \t\r\n'\"<>;()[]", pos);
                if (end == string_view::npos) end = line.size();
                string path(line.substr(start, end - start));
                pos = end;
                if (const size_t marker = path.find_first_of("*%{"); marker != string::npos) path.resize(marker);
                if (path.size() <= slash - start + 1) continue;
                if (has_extension(path)) out.add(path, detail, Kind::optional);
                // Code mentions top-level roots (including this scanner's own rules) frequently.
                // A partial string must identify something inside the root to protect a subtree.
                else if (quoted)
                    out.add(path, detail, Kind::prefix);
            }
        }

        void scan_text(Collector& out, string_view text, const string& extension)
        {
            bool comment = false;
            unordered_map<string, string> constants;
            for (unsigned number = 1; !text.empty(); ++number)
            {
                const size_t end = text.find('\n');
                const string_view line = trim(text.substr(0, end));
                text.remove_prefix(end == string_view::npos ? text.size() : end + 1);
                if (line.empty()) continue;
                if (extension == EXTENSION_LUA || extension == EXTENSION_LUAU)
                    lua_line(out, line, "line " + to_string(number), comment, constants);
                else if (extension == ".obj" || extension == ".mtl")
                {
                    const auto split = line.find_first_of(" \t");
                    if (split == string_view::npos) continue;
                    const auto command = line.substr(0, split);
                    string_view value = trim(line.substr(split));
                    if (command == "mtllib" || command.starts_with("map_") || command == "bump" || command == "disp" || command == "norm")
                    {
                        if (value.starts_with('-')) value = value.substr(value.find_last_of(" \t") + 1);
                        out.add(string(value), "line " + to_string(number), Kind::relative);
                    }
                    else if (command == "newmtl")
                        out.add(FileSystem::ToSnakeCase(string(value)) + ".xml", "material", Kind::optional);
                }
                else if (line.find_first_of("/\\") != string_view::npos || line.find("GetByName<") != string_view::npos ||
                         line.find(".xml") != string_view::npos || line.find(".mesh") != string_view::npos ||
                         line.find(".texture") != string_view::npos)
                    source_line(out, line, "line " + to_string(number));
            }
        }

        bool read_text(const fs::path& path, bool glb, string& text)
        {
            ifstream file(path, ios::binary | ios::ate);
            if (!file) return false;
            const auto size = file.tellg();
            if (size < 0) return false;
            uint64_t length = static_cast<uint64_t>(size);
            file.seekg(0);
            if (glb)
            {
                // GLB 2.0 begins with a 12-byte header then the JSON chunk. Skip the binary buffer.
                uint32_t header[5] = {};
                if (!file.read(reinterpret_cast<char*>(header), sizeof(header)) || header[0] != 0x46546c67 ||
                    header[1] != 2 || header[4] != 0x4e4f534a || header[3] > length - sizeof(header))
                    return false;
                length = header[3];
            }
            if (length > 128ull * 1024 * 1024) return false;
            text.resize(static_cast<size_t>(length));
            return static_cast<bool>(file.read(text.data(), static_cast<streamsize>(length)));
        }
    }

    std::string RepairImageUris(const std::filesystem::path& document, const std::vector<std::string>& filenames)
    {
        using namespace std;
        namespace fs = filesystem;
        if (document.extension() != ".gltf" || filenames.empty()) return {};
        error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(document, ec)) || ec) return {};

        // The importer probes alternate extensions under textures/ before checking the model
        // directory. Require the exact sibling to be the only possible hit in either location.
        static constexpr string_view extensions[] = { ".png", ".jpg", ".jpeg", ".tga", ".bmp", ".dds" };
        auto lower = [](string name)
        {
            for (char& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            return name;
        };
        unordered_map<string, string> requested;
        for (const string& name : filenames)
        {
            const auto dot = name.rfind('.');
            if (dot == string::npos || name.front() == '.' || name.find("..") != string::npos ||
                name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != string::npos ||
                find(begin(extensions), end(extensions), lower(name.substr(dot))) == end(extensions) ||
                !requested.emplace(lower(name.substr(0, dot)), name).second)
                return {};
        }
        const fs::path directory = document.has_parent_path() ? document.parent_path() : fs::path(".");
        fs::path textures;
        size_t found = 0;
        for (const bool nested : {false, true})
        {
            if (nested && textures.empty()) break;
            for (fs::directory_iterator it(nested ? textures : directory, ec), last; !ec && it != last; it.increment(ec))
            {
                const auto& path = it->path();
                const string name = utf8(path.filename());
                if (!nested && lower(name) == "textures")
                {
                    if (!textures.empty() || !fs::is_directory(it->symlink_status(ec)) || ec) return {};
                    textures = path;
                    continue;
                }
                const auto match = requested.find(lower(utf8(path.stem())));
                if (match == requested.end()) continue;
                if (find(begin(extensions), end(extensions), lower(utf8(path.extension()))) == end(extensions)) continue;
                if (nested || name != match->second || !fs::is_regular_file(it->symlink_status(ec)) || ec) return {};
                ++found;
            }
            if (ec) return {};
        }
        if (found != filenames.size()) return {};

        string text, error;
        if (!read_text(document, false, text)) return {};
        const size_t bom = text.starts_with("\xef\xbb\xbf") ? 3 : 0;
        mcp_json::value model;
        if (!mcp_json::parse(text.substr(bom), model, error)) return {};
        const auto* images = model.find("images");
        if (!images || !images->is_array() ||
            count_if(model.object_items.begin(), model.object_items.end(), [](const auto& p) { return p.first == "images"; }) != 1)
            return {};

        // Only erase a prefix if the literal is unique in the whole document and the parsed
        // images array identifies its owner. This rules out buffers, extras and escaped spellings.
        constexpr string_view prefix = "textures/";
        vector<pair<size_t, string>> edits;
        for (size_t index = 0; index < images->array_items.size(); ++index)
        {
            const auto& image = images->array_items[index];
            const auto* uri = image.find("uri");
            if (!uri || !uri->string_value.starts_with(prefix)) continue;
            const string name = uri->string_value.substr(prefix.size());
            const auto match = requested.find(lower(name.substr(0, name.rfind('.'))));
            if (match == requested.end() || match->second != name) continue;
            if (image.find("bufferView") ||
                count_if(image.object_items.begin(), image.object_items.end(), [](const auto& p) { return p.first == "uri"; }) != 1)
                return {};
            const string token = '"' + uri->string_value + '"';
            const size_t offset = text.find(token);
            if (offset == string::npos || text.find(token, offset + 1) != string::npos) return {};
            text.erase(offset + 1, prefix.size());
            edits.emplace_back(index, name);
            requested.erase(match);
        }
        if (!requested.empty()) return {};
        mcp_json::value validated;
        if (!mcp_json::parse(text.substr(bom), validated, error)) return {};
        const auto* repaired = validated.find("images");
        if (!repaired || repaired->array_items.size() != images->array_items.size()) return {};
        for (const auto& [index, name] : edits)
            if (repaired->array_items[index].member_string("uri", "") != name) return {};
        return text;
    }

    References ExtractXml(const pugi::xml_node& root)
    {
        Collector out;
        scan_xml(out, root);
        return move(out.result);
    }

    References ExtractFile(const std::filesystem::path& path)
    {
        Collector out;
        string extension = utf8(path.extension());
        transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
        string text;
        if (!read_text(path, extension == ".glb", text))
            out.result.error = "Cannot read asset text or model header";
        else if (extension == ".world" || extension == ".prefab" || extension == ".xml" ||
                 extension == ".car" || extension == ".particle")
        {
            pugi::xml_document document;
            auto parsed = document.load_buffer_inplace(text.data(), text.size());
            if (!parsed)
                out.result.error = string(parsed.description()) + " at byte " + to_string(parsed.offset);
            else if (extension == ".world" && !document.child("World"))
                out.result.error = "Missing World element";
            else
            {
                scan_xml(out, document.document_element());
                if (document.child("Material")) packed_slots(out, path);
                if (path.parent_path().filename() == "timelines")
                {
                    for (auto take : document.document_element().children("race_take"))
                    {
                        const string name = take.attribute("name").value();
                        if (!name.empty())
                            out.add("race_" + name + ".take", "race_take.name", Kind::relative);
                    }
                }
            }
        }
        else
        {
            if (text.starts_with("\xef\xbb\xbf")) text.erase(0, 3);
            if (extension == ".gltf" || extension == ".glb") scan_gltf(out, path, text);
            else if (extension == ".json") scan_json(out, text);
            else scan_text(out, text, extension);
        }
        return move(out.result);
    }
}
