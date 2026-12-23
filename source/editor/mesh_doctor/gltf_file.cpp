/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ================
#include "pch.h"
#include "gltf_file.h"
#include "mcp/mcp_json.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
//===========================

//= NAMESPACES ===============
using namespace std;
using namespace spartan;
using json = mcp_json::value;
//============================

namespace mesh_doctor::gltf_file
{
    namespace
    {
        constexpr uint32_t glb_magic  = 0x46546c67;
        constexpr uint32_t chunk_json = 0x4e4f534a;
        constexpr uint32_t chunk_bin  = 0x004e4942;

        struct Document
        {
            json root;
            vector<vector<uint8_t>> buffers;
            bool binary = false;
        };

        //= JSON =================================================================================

        json* member(json& object, const string& key)
        {
            for (auto& [name, value] : object.object_items)
            {
                if (name == key)
                {
                    return &value;
                }
            }
            return nullptr;
        }

        json number(const double value)
        {
            json result;
            result.type         = mcp_json::kind::number;
            result.number_value = value;
            return result;
        }

        json text(const string& value)
        {
            json result;
            result.type         = mcp_json::kind::string;
            result.string_value = value;
            return result;
        }

        void set(json& object, const string& key, json value)
        {
            if (json* existing = member(object, key))
            {
                *existing = move(value);
                return;
            }
            object.object_items.emplace_back(key, move(value));
        }

        size_t index_of(const json& object, const string& key, const size_t fallback = SIZE_MAX)
        {
            const json* value = object.find(key);
            return value ? static_cast<size_t>(value->number_value) : fallback;
        }

        const json& item(const json& root, const string& list, const size_t index)
        {
            const json* items = root.find(list);
            if (!items || index >= items->array_items.size())
            {
                throw runtime_error("the model file refers to a missing entry in " + list);
            }
            return items->array_items[index];
        }

        void write_string(string& output, const string& value)
        {
            output += '"';
            for (const char character : value)
            {
                switch (character)
                {
                    case '"':  output += "\\\""; break;
                    case '\\': output += "\\\\"; break;
                    case '\n': output += "\\n";  break;
                    case '\r': output += "\\r";  break;
                    case '\t': output += "\\t";  break;
                    default:
                    {
                        if (static_cast<unsigned char>(character) < 0x20)
                        {
                            char escaped[8];
                            snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned int>(character));
                            output += escaped;
                        }
                        else
                        {
                            output += character;
                        }
                    }
                }
            }
            output += '"';
        }

        void write_json(string& output, const json& value)
        {
            switch (value.type)
            {
                case mcp_json::kind::null:    output += "null"; break;
                case mcp_json::kind::boolean: output += value.boolean_value ? "true" : "false"; break;
                case mcp_json::kind::string:  write_string(output, value.string_value); break;
                case mcp_json::kind::number:
                {
                    // the shortest text that reads back as the same number
                    char buffer[40];
                    if (value.number_value == floor(value.number_value) && fabs(value.number_value) < 9e15)
                    {
                        output.append(buffer, to_chars(buffer, buffer + sizeof(buffer), static_cast<int64_t>(value.number_value)).ptr);
                    }
                    else
                    {
                        output.append(buffer, to_chars(buffer, buffer + sizeof(buffer), value.number_value).ptr);
                    }
                    break;
                }
                case mcp_json::kind::array:
                {
                    output += '[';
                    for (size_t i = 0; i < value.array_items.size(); i++)
                    {
                        output += i ? "," : "";
                        write_json(output, value.array_items[i]);
                    }
                    output += ']';
                    break;
                }
                case mcp_json::kind::object:
                {
                    output += '{';
                    for (size_t i = 0; i < value.object_items.size(); i++)
                    {
                        output += i ? "," : "";
                        write_string(output, value.object_items[i].first);
                        output += ':';
                        write_json(output, value.object_items[i].second);
                    }
                    output += '}';
                    break;
                }
            }
        }

        //= FILES ================================================================================

        vector<uint8_t> read_file(const string& path)
        {
            ifstream stream(path, ios::binary | ios::ate);
            if (!stream)
            {
                throw runtime_error("could not open " + path);
            }
            vector<uint8_t> bytes(static_cast<size_t>(stream.tellg()));
            stream.seekg(0);
            stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
            return bytes;
        }

        // written beside the target and moved over it, a crash never leaves half a file
        void write_file(const string& path, const vector<uint8_t>& bytes)
        {
            const string pending = path + ".tmp";
            {
                ofstream stream(pending, ios::binary | ios::trunc);
                stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                if (!stream)
                {
                    throw runtime_error("could not write " + path);
                }
            }
            filesystem::rename(pending, path);
        }

        string decode_uri(const string& uri)
        {
            string result;
            for (size_t i = 0; i < uri.size(); i++)
            {
                if (uri[i] == '%' && i + 2 < uri.size())
                {
                    result += static_cast<char>(strtoul(uri.substr(i + 1, 2).c_str(), nullptr, 16));
                    i += 2;
                }
                else
                {
                    result += uri[i];
                }
            }
            return result;
        }

        string sibling(const string& path, const string& uri)
        {
            return (filesystem::path(path).parent_path() / decode_uri(uri)).generic_string();
        }

        json read_root(const string& path, vector<uint8_t>* binary_chunk, bool& binary)
        {
            const vector<uint8_t> bytes = read_file(path);
            string document;
            uint32_t header[3] = {};
            binary = false;
            if (bytes.size() >= 12)
            {
                memcpy(header, bytes.data(), 12);
                binary = header[0] == glb_magic;
            }
            if (binary)
            {
                size_t offset = 12;
                while (offset + 8 <= bytes.size())
                {
                    uint32_t chunk[2];
                    memcpy(chunk, &bytes[offset], 8);
                    offset += 8;
                    if (offset + chunk[0] > bytes.size())
                    {
                        throw runtime_error("the glb file is cut short");
                    }
                    if (chunk[1] == chunk_json)
                    {
                        document.assign(reinterpret_cast<const char*>(&bytes[offset]), chunk[0]);
                    }
                    else if (chunk[1] == chunk_bin && binary_chunk)
                    {
                        binary_chunk->assign(bytes.begin() + offset, bytes.begin() + offset + chunk[0]);
                    }
                    offset += chunk[0];
                }
            }
            else
            {
                document.assign(bytes.begin(), bytes.end());
            }
            json root;
            string error;
            if (!mcp_json::parse(document, root, error))
            {
                throw runtime_error("the model file is not valid: " + error);
            }
            return root;
        }

        Document read_document(const string& path)
        {
            Document document;
            vector<uint8_t> chunk;
            document.root       = read_root(path, &chunk, document.binary);
            const json* buffers = document.root.find("buffers");
            for (size_t i = 0; buffers && i < buffers->array_items.size(); i++)
            {
                const string uri = buffers->array_items[i].member_string("uri", "");
                if (uri.empty())
                {
                    document.buffers.push_back(move(chunk));
                }
                else if (uri.starts_with("data:"))
                {
                    throw runtime_error("The data is embedded as text, export it with a separate .bin or as .glb");
                }
                else
                {
                    document.buffers.push_back(read_file(sibling(path, uri)));
                }
            }
            return document;
        }

        //= ACCESSORS ============================================================================

        uint32_t component_size(const uint32_t type)
        {
            return type == 5120 || type == 5121 ? 1 : type == 5122 || type == 5123 ? 2 : 4;
        }

        uint32_t component_count(const string& type)
        {
            return type == "SCALAR" ? 1 : type == "VEC2" ? 2 : type == "VEC3" ? 3 : type == "VEC4" ? 4 : 0;
        }

        // the bytes of an accessor without any gaps
        vector<uint8_t> read_accessor(const Document& document, const size_t index, Part::Attribute& layout, size_t& count)
        {
            const json& accessor  = item(document.root, "accessors", index);
            layout.type           = accessor.member_string("type", "");
            layout.component_type = static_cast<uint32_t>(accessor.member_number("componentType", 0));
            layout.normalized     = accessor.member_boolean("normalized", false);
            layout.size           = component_size(layout.component_type) * component_count(layout.type);
            count                 = static_cast<size_t>(accessor.member_number("count", 0));
            if (!layout.size)
            {
                throw runtime_error("the model stores its geometry in a form that is not supported");
            }
            if (accessor.find("sparse"))
            {
                throw runtime_error("the model stores sparse data, export it without that option");
            }
            vector<uint8_t> bytes(count * layout.size, 0);
            const size_t view_index = index_of(accessor, "bufferView");
            if (view_index == SIZE_MAX)
            {
                return bytes;
            }
            const json& view             = item(document.root, "bufferViews", view_index);
            const vector<uint8_t>& data  = document.buffers.at(index_of(view, "buffer", 0));
            const size_t start           = index_of(view, "byteOffset", 0) + index_of(accessor, "byteOffset", 0);
            const size_t stride          = index_of(view, "byteStride", layout.size);
            if (count && start + (count - 1) * stride + layout.size > data.size())
            {
                throw runtime_error("the model data is cut short");
            }
            for (size_t i = 0; i < count; i++)
            {
                memcpy(&bytes[i * layout.size], &data[start + i * stride], layout.size);
            }
            return bytes;
        }

        vector<float> to_floats(const vector<uint8_t>& bytes, const Part::Attribute& layout, const uint32_t wanted)
        {
            const uint32_t available = component_count(layout.type);
            const uint32_t step      = component_size(layout.component_type);
            const size_t count       = bytes.size() / layout.size;
            vector<float> values(count * wanted, 0.0f);
            for (size_t i = 0; i < count; i++)
            {
                for (uint32_t c = 0; c < min(wanted, available); c++)
                {
                    const uint8_t* source = &bytes[i * layout.size + c * step];
                    float value           = 0.0f;
                    float scale           = 1.0f;
                    switch (layout.component_type)
                    {
                        case 5120: value = static_cast<float>(*reinterpret_cast<const int8_t*>(source)); scale = 127.0f; break;
                        case 5121: value = static_cast<float>(*source); scale = 255.0f; break;
                        case 5122: { int16_t v;  memcpy(&v, source, 2); value = static_cast<float>(v); scale = 32767.0f; break; }
                        case 5123: { uint16_t v; memcpy(&v, source, 2); value = static_cast<float>(v); scale = 65535.0f; break; }
                        default:   memcpy(&value, source, 4); break;
                    }
                    values[i * wanted + c] = layout.normalized && layout.component_type != 5126 ? max(-1.0f, value / scale) : value;
                }
            }
            return values;
        }

        struct Placement
        {
            array<double, 12> rows = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };

            double Determinant() const
            {
                return rows[0] * (rows[5] * rows[10] - rows[6] * rows[9]) - rows[1] * (rows[4] * rows[10] - rows[6] * rows[8]) + rows[2] * (rows[4] * rows[9] - rows[5] * rows[8]);
            }

            float Scale() const { return static_cast<float>(cbrt(fabs(Determinant()))); }

            Placement operator*(const Placement& child) const
            {
                Placement result;
                for (int row = 0; row < 3; row++)
                {
                    for (int column = 0; column < 4; column++)
                    {
                        double value = column == 3 ? rows[row * 4 + 3] : 0.0;
                        for (int i = 0; i < 3; i++)
                        {
                            value += rows[row * 4 + i] * child.rows[i * 4 + column];
                        }
                        result.rows[row * 4 + column] = value;
                    }
                }
                return result;
            }
        };

        Placement node_placement(const json& node)
        {
            Placement result;
            if (const json* matrix = node.find("matrix"); matrix && matrix->array_items.size() == 16)
            {
                for (int row = 0; row < 3; row++)
                {
                    for (int column = 0; column < 4; column++)
                    {
                        result.rows[row * 4 + column] = matrix->array_items[column * 4 + row].number_value;
                    }
                }
                return result;
            }
            double t[3] = { 0, 0, 0 }, r[4] = { 0, 0, 0, 1 }, s[3] = { 1, 1, 1 };
            auto read = [&](const char* key, double* values, const size_t count)
            {
                const json* list = node.find(key);
                for (size_t i = 0; list && list->array_items.size() == count && i < count; i++)
                {
                    values[i] = list->array_items[i].number_value;
                }
            };
            read("translation", t, 3);
            read("rotation", r, 4);
            read("scale", s, 3);
            const double x = r[0], y = r[1], z = r[2], w = r[3];
            result.rows =
            {
                (1 - 2 * (y * y + z * z)) * s[0], 2 * (x * y - z * w) * s[1], 2 * (x * z + y * w) * s[2], t[0],
                2 * (x * y + z * w) * s[0], (1 - 2 * (x * x + z * z)) * s[1], 2 * (y * z - x * w) * s[2], t[1],
                2 * (x * z - y * w) * s[0], 2 * (y * z + x * w) * s[1], (1 - 2 * (x * x + y * y)) * s[2], t[2]
            };
            return result;
        }

        // where each mesh sits in the scene, taken from the node that shows it the biggest
        vector<Placement> mesh_placements(const json& root)
        {
            const json* nodes  = root.find("nodes");
            const json* meshes = root.find("meshes");
            vector<Placement> placements(meshes ? meshes->array_items.size() : 0);
            if (!nodes)
            {
                return placements;
            }
            vector<uint8_t> placed(placements.size(), 0);
            const size_t count = nodes->array_items.size();
            vector<size_t> parents(count, SIZE_MAX);
            vector<Placement> local(count);
            for (size_t i = 0; i < count; i++)
            {
                const json& node = nodes->array_items[i];
                if (const json* children = node.find("children"))
                {
                    for (const json& child : children->array_items)
                    {
                        const size_t child_index = static_cast<size_t>(child.number_value);
                        if (child_index < count)
                        {
                            parents[child_index] = i;
                        }
                    }
                }
                local[i] = node_placement(node);
            }
            for (size_t i = 0; i < count; i++)
            {
                const size_t mesh = index_of(nodes->array_items[i], "mesh");
                if (mesh >= placements.size())
                {
                    continue;
                }
                Placement world = local[i];
                size_t depth    = 0;
                for (size_t node = parents[i]; node != SIZE_MAX && depth < count; node = parents[node], depth++)
                {
                    world = local[node] * world;
                }
                if (world.Scale() > 0.0f && (!placed[mesh] || world.Scale() > placements[mesh].Scale()))
                {
                    placements[mesh] = world;
                    placed[mesh]     = 1;
                }
            }
            return placements;
        }

        // two models can keep their data in one file, writing one of them would break the other
        bool shares_buffer(const string& path, const json& root)
        {
            std::set<string> own;
            if (const json* buffers = root.find("buffers"))
            {
                for (const json& buffer : buffers->array_items)
                {
                    const string uri = buffer.member_string("uri", "");
                    if (!uri.empty())
                    {
                        own.insert(uri);
                    }
                }
            }
            if (own.empty())
            {
                return false;
            }
            error_code error;
            for (const auto& entry : filesystem::directory_iterator(filesystem::path(path).parent_path(), error))
            {
                if (entry.path().extension() != ".gltf" || entry.path().filename() == filesystem::path(path).filename())
                {
                    continue;
                }
                // the usual name for the data is the name of the model, only a different one is worth opening the file for
                const string other = entry.path().stem().string() + ".bin";
                bool suspicious    = own.contains(other);
                for (const string& uri : own)
                {
                    suspicious |= decode_uri(uri) != filesystem::path(path).stem().string() + ".bin";
                }
                if (!suspicious)
                {
                    continue;
                }
                bool binary = false;
                const json other_root = read_root(entry.path().string(), nullptr, binary);
                if (const json* buffers = other_root.find("buffers"))
                {
                    for (const json& buffer : buffers->array_items)
                    {
                        if (own.contains(buffer.member_string("uri", "")))
                        {
                            return true;
                        }
                    }
                }
            }
            return false;
        }

        //= WRITING ==============================================================================

        struct Blob
        {
            vector<uint8_t> bytes;
            uint32_t stride = 0; // zero when the data needs no stride
            uint32_t target = 0;
        };

        // every accessor and image the document still points at, a visitor can rewrite the number
        template<typename Visit>
        void visit_accessors(json& root, Visit&& visit)
        {
            auto visit_members = [&](json* object)
            {
                if (object)
                {
                    for (auto& [name, value] : object->object_items)
                    {
                        visit(value);
                    }
                }
            };
            if (json* meshes = member(root, "meshes"))
            {
                for (json& mesh : meshes->array_items)
                {
                    json* primitives = member(mesh, "primitives");
                    for (size_t i = 0; primitives && i < primitives->array_items.size(); i++)
                    {
                        json& primitive = primitives->array_items[i];
                        visit_members(member(primitive, "attributes"));
                        if (json* indices = member(primitive, "indices"))
                        {
                            visit(*indices);
                        }
                        if (json* targets = member(primitive, "targets"))
                        {
                            for (json& target : targets->array_items)
                            {
                                visit_members(&target);
                            }
                        }
                    }
                }
            }
            if (json* animations = member(root, "animations"))
            {
                for (json& animation : animations->array_items)
                {
                    json* samplers = member(animation, "samplers");
                    for (size_t i = 0; samplers && i < samplers->array_items.size(); i++)
                    {
                        for (const char* key : { "input", "output" })
                        {
                            if (json* accessor = member(samplers->array_items[i], key))
                            {
                                visit(*accessor);
                            }
                        }
                    }
                }
            }
            if (json* skins = member(root, "skins"))
            {
                for (json& skin : skins->array_items)
                {
                    if (json* matrices = member(skin, "inverseBindMatrices"))
                    {
                        visit(*matrices);
                    }
                }
            }
            if (json* nodes = member(root, "nodes"))
            {
                for (json& node : nodes->array_items)
                {
                    json* extensions = member(node, "extensions");
                    json* instancing = extensions ? member(*extensions, "EXT_mesh_gpu_instancing") : nullptr;
                    if (instancing)
                    {
                        visit_members(member(*instancing, "attributes"));
                    }
                }
            }
        }

        size_t add_accessor(json& root, vector<Blob>& blobs, Blob blob, const Part::Attribute& layout, const size_t count, const vector<float>* positions)
        {
            json accessor;
            accessor.type = mcp_json::kind::object;
            // a view number past the old ones stands for a new blob, the views are put together at the end
            set(accessor, "bufferView", number(static_cast<double>(1000000 + blobs.size())));
            set(accessor, "componentType", number(layout.component_type));
            if (layout.normalized)
            {
                json flag;
                flag.type          = mcp_json::kind::boolean;
                flag.boolean_value = true;
                set(accessor, "normalized", flag);
            }
            set(accessor, "count", number(static_cast<double>(count)));
            set(accessor, "type", text(layout.type));
            if (positions)
            {
                json low, high;
                low.type = high.type = mcp_json::kind::array;
                for (int axis = 0; axis < 3; axis++)
                {
                    float minimum = FLT_MAX, maximum = -FLT_MAX;
                    for (size_t i = axis; i < positions->size(); i += 3)
                    {
                        minimum = min(minimum, (*positions)[i]);
                        maximum = max(maximum, (*positions)[i]);
                    }
                    low.array_items.push_back(number(minimum));
                    high.array_items.push_back(number(maximum));
                }
                set(accessor, "min", low);
                set(accessor, "max", high);
            }
            blobs.push_back(move(blob));
            json& accessors = *member(root, "accessors");
            accessors.array_items.push_back(move(accessor));
            return accessors.array_items.size() - 1;
        }

        // drops what nothing points at any more and packs the rest into one buffer
        vector<uint8_t> pack(Document& document, const vector<Blob>& blobs)
        {
            json& root      = document.root;
            json& accessors = *member(root, "accessors");
            vector<size_t> accessor_map(accessors.array_items.size(), SIZE_MAX);
            json kept_accessors;
            kept_accessors.type = mcp_json::kind::array;
            visit_accessors(root, [&](json& reference)
            {
                const size_t old = static_cast<size_t>(reference.number_value);
                if (accessor_map.at(old) == SIZE_MAX)
                {
                    accessor_map[old] = kept_accessors.array_items.size();
                    kept_accessors.array_items.push_back(accessors.array_items[old]);
                }
                reference.number_value = static_cast<double>(accessor_map[old]);
            });
            accessors = move(kept_accessors);

            json* old_views = member(root, "bufferViews");
            json views;
            views.type = mcp_json::kind::array;
            vector<uint8_t> packed;
            map<size_t, size_t> view_map;
            auto place = [&](json& reference)
            {
                const size_t old           = static_cast<size_t>(reference.number_value);
                const auto [found, added]  = view_map.try_emplace(old, views.array_items.size());
                reference.number_value     = static_cast<double>(found->second);
                if (!added)
                {
                    return;
                }
                packed.resize((packed.size() + 3) / 4 * 4, 0);
                json view;
                if (old >= 1000000)
                {
                    const Blob& blob = blobs.at(old - 1000000);
                    view.type        = mcp_json::kind::object;
                    set(view, "buffer", number(0));
                    set(view, "byteOffset", number(static_cast<double>(packed.size())));
                    set(view, "byteLength", number(static_cast<double>(blob.bytes.size())));
                    if (blob.stride)
                    {
                        set(view, "byteStride", number(blob.stride));
                    }
                    set(view, "target", number(blob.target));
                    packed.insert(packed.end(), blob.bytes.begin(), blob.bytes.end());
                }
                else
                {
                    view                        = old_views->array_items.at(old);
                    const vector<uint8_t>& data = document.buffers.at(index_of(view, "buffer", 0));
                    const size_t start          = index_of(view, "byteOffset", 0);
                    const size_t length         = index_of(view, "byteLength", 0);
                    if (start + length > data.size())
                    {
                        throw runtime_error("the model data is cut short");
                    }
                    set(view, "buffer", number(0));
                    set(view, "byteOffset", number(static_cast<double>(packed.size())));
                    packed.insert(packed.end(), data.begin() + start, data.begin() + start + length);
                }
                views.array_items.push_back(move(view));
            };
            for (json& accessor : accessors.array_items)
            {
                if (json* view = member(accessor, "bufferView"))
                {
                    place(*view);
                }
                if (json* sparse = member(accessor, "sparse"))
                {
                    for (const char* key : { "indices", "values" })
                    {
                        json* part = member(*sparse, key);
                        if (json* view = part ? member(*part, "bufferView") : nullptr)
                        {
                            place(*view);
                        }
                    }
                }
            }
            if (json* images = member(root, "images"))
            {
                for (json& image : images->array_items)
                {
                    if (json* view = member(image, "bufferView"))
                    {
                        place(*view);
                    }
                }
            }
            packed.resize((packed.size() + 3) / 4 * 4, 0);
            *old_views = move(views);

            json& buffers = *member(root, "buffers");
            buffers.array_items.resize(1);
            set(buffers.array_items[0], "byteLength", number(static_cast<double>(packed.size())));
            return packed;
        }

        void write_document(const string& path, Document& document, const vector<uint8_t>& data)
        {
            string body;
            write_json(body, document.root);
            if (!document.binary)
            {
                const string uri = document.root.find("buffers")->array_items[0].member_string("uri", "");
                write_file(sibling(path, uri), data);
                write_file(path, vector<uint8_t>(body.begin(), body.end()));
                return;
            }
            body.resize((body.size() + 3) / 4 * 4, ' ');
            vector<uint8_t> bytes;
            auto append = [&](const void* source, const size_t size)
            {
                const uint8_t* begin = static_cast<const uint8_t*>(source);
                bytes.insert(bytes.end(), begin, begin + size);
            };
            const uint32_t header[3]     = { glb_magic, 2, static_cast<uint32_t>(12 + 8 + body.size() + 8 + data.size()) };
            const uint32_t json_chunk[2] = { static_cast<uint32_t>(body.size()), chunk_json };
            const uint32_t data_chunk[2] = { static_cast<uint32_t>(data.size()), chunk_bin };
            append(header, sizeof(header));
            append(json_chunk, sizeof(json_chunk));
            append(body.data(), body.size());
            append(data_chunk, sizeof(data_chunk));
            append(data.data(), data.size());
            write_file(path, bytes);
        }
    }

    vector<string> buffer_paths(const string& path)
    {
        vector<string> paths;
        try
        {
            bool binary          = false;
            const json root      = read_root(path, nullptr, binary);
            const json* buffers  = root.find("buffers");
            for (size_t i = 0; buffers && i < buffers->array_items.size(); i++)
            {
                const string uri = buffers->array_items[i].member_string("uri", "");
                if (!uri.empty() && !uri.starts_with("data:"))
                {
                    paths.push_back(sibling(path, uri));
                }
            }
        }
        catch (const exception&)
        {
            // an unreadable file is reported when it is loaded
        }
        return paths;
    }

    bool load(const string& path, Model& model, string& error)
    {
        const Document document = read_document(path);
        const json* meshes      = document.root.find("meshes");
        if (!meshes || meshes->array_items.empty())
        {
            model.locked = "There is no geometry in this file";
            return true;
        }
        if (const json* required = document.root.find("extensionsRequired"))
        {
            for (const json& extension : required->array_items)
            {
                if (extension.string_value.find("compression") != string::npos)
                {
                    error = "The geometry is stored compressed, export it without " + extension.string_value;
                    return false;
                }
            }
        }
        // a kept original lies in a folder of its own, what matters is who shares the file the game uses
        if (shares_buffer(model.path.empty() ? path : model.path, document.root))
        {
            model.locked = "Another model keeps its data in the same .bin file";
        }

        const vector<Placement> placements = mesh_placements(document.root);
        for (size_t mesh_index = 0; mesh_index < meshes->array_items.size(); mesh_index++)
        {
            const json& mesh       = meshes->array_items[mesh_index];
            const json* primitives = mesh.find("primitives");
            for (size_t primitive_index = 0; primitives && primitive_index < primitives->array_items.size(); primitive_index++)
            {
                const json& primitive = primitives->array_items[primitive_index];
                Part part;
                part.name            = mesh.member_string("name", "Mesh " + to_string(mesh_index + 1));
                part.mesh            = static_cast<uint32_t>(mesh_index);
                part.primitive       = static_cast<uint32_t>(primitive_index);
                part.metres_per_unit = placements[mesh_index].Scale();
                const json* materials       = document.root.find("materials");
                const size_t material_index = index_of(primitive, "material");
                if (materials && material_index < materials->array_items.size())
                {
                    const json& material   = materials->array_items[material_index];
                    const json* surface    = material.find("pbrMetallicRoughness");
                    const json* extensions = material.find("extensions");
                    const bool textured    = surface && surface->find("metallicRoughnessTexture");
                    // exporters write the extension on every material, only its value tells whether there is a coat
                    const json* coat       = extensions ? extensions->find("KHR_materials_clearcoat") : nullptr;
                    part.shiny             = (coat && coat->member_number("clearcoatFactor", 0) > 0.3) || (surface && !textured && surface->member_number("roughnessFactor", 1) < 0.3);
                }
                transform(placements[mesh_index].rows.begin(), placements[mesh_index].rows.end(), part.placement, [](const double value) { return static_cast<float>(value); });
                if (primitives->array_items.size() > 1)
                {
                    part.name += " " + to_string(primitive_index + 1);
                }
                if (primitive.member_number("mode", 4) != 4)
                {
                    continue; // lines and points
                }

                size_t vertex_count = 0;
                vector<vector<uint8_t>> streams;
                const json* attributes = primitive.find("attributes");
                for (size_t i = 0; attributes && i < attributes->object_items.size(); i++)
                {
                    Part::Attribute layout;
                    layout.name  = attributes->object_items[i].first;
                    size_t count = 0;
                    streams.push_back(read_accessor(document, static_cast<size_t>(attributes->object_items[i].second.number_value), layout, count));
                    if (i > 0 && count != vertex_count)
                    {
                        throw runtime_error("the model has attributes of different lengths");
                    }
                    vertex_count   = count;
                    layout.offset  = part.stride;
                    part.stride   += layout.size;
                    if (layout.name == "POSITION")
                    {
                        part.positions = to_floats(streams.back(), layout, 3);
                    }
                    else if (layout.name == "NORMAL")
                    {
                        part.normals = to_floats(streams.back(), layout, 3);
                    }
                    else if (layout.name == "TEXCOORD_0")
                    {
                        part.uvs = to_floats(streams.back(), layout, 2);
                    }
                    part.attributes.push_back(layout);
                }
                if (part.positions.empty())
                {
                    continue;
                }
                part.raw.resize(vertex_count * part.stride);
                for (size_t i = 0; i < streams.size(); i++)
                {
                    const Part::Attribute& layout = part.attributes[i];
                    for (size_t vertex = 0; vertex < vertex_count; vertex++)
                    {
                        memcpy(&part.raw[vertex * part.stride + layout.offset], &streams[i][vertex * layout.size], layout.size);
                    }
                }

                if (const size_t index_accessor = index_of(primitive, "indices"); index_accessor != SIZE_MAX)
                {
                    Part::Attribute layout;
                    size_t count                = 0;
                    const vector<uint8_t> bytes = read_accessor(document, index_accessor, layout, count);
                    part.indices.resize(count, 0);
                    for (size_t i = 0; i < count; i++)
                    {
                        memcpy(&part.indices[i], &bytes[i * layout.size], layout.size);
                        if (part.indices[i] >= vertex_count)
                        {
                            throw runtime_error("the model has an index that points past its vertices");
                        }
                    }
                }
                else
                {
                    part.indices.resize(vertex_count);
                    for (uint32_t i = 0; i < vertex_count; i++)
                    {
                        part.indices[i] = i;
                    }
                }
                part.indices.resize(part.indices.size() / 3 * 3);
                if (primitive.find("targets"))
                {
                    part.locked = "Has blend shapes";
                }
                model.parts.push_back(move(part));
            }
        }
        return true;
    }

    bool save(const Model& model, const Treatment& treatment, string& error)
    {
        Document document = read_document(model.source);
        vector<Blob> blobs;
        for (size_t i = 0; i < model.parts.size(); i++)
        {
            const Part& part           = model.parts[i];
            const TreatedPart& treated = treatment.parts[i];
            if (!treated.changed)
            {
                continue;
            }
            json& mesh         = member(document.root, "meshes")->array_items.at(part.mesh);
            json& primitive    = member(mesh, "primitives")->array_items.at(part.primitive);
            json& attributes   = *member(primitive, "attributes");
            const size_t count = treated.vertex_source.size();
            for (const Part::Attribute& layout : part.attributes)
            {
                Blob blob;
                const uint32_t stride = (layout.size + 3) / 4 * 4;
                blob.stride           = stride == layout.size ? 0 : stride;
                blob.target           = 34962;
                blob.bytes.resize(count * stride, 0);
                vector<float> positions;
                for (size_t vertex = 0; vertex < count; vertex++)
                {
                    memcpy(&blob.bytes[vertex * stride], &part.raw[treated.vertex_source[vertex] * static_cast<size_t>(part.stride) + layout.offset], layout.size);
                    if (layout.name == "POSITION")
                    {
                        const float* position = &part.positions[treated.vertex_source[vertex] * size_t(3)];
                        positions.insert(positions.end(), position, position + 3);
                    }
                }
                set(attributes, layout.name, number(static_cast<double>(add_accessor(document.root, blobs, move(blob), layout, count, positions.empty() ? nullptr : &positions))));
            }

            Blob blob;
            blob.target = 34963;
            Part::Attribute layout;
            layout.type = "SCALAR";
            if (count <= 65535)
            {
                layout.component_type = 5123;
                blob.bytes.resize(treated.indices.size() * 2);
                for (size_t index = 0; index < treated.indices.size(); index++)
                {
                    const uint16_t value = static_cast<uint16_t>(treated.indices[index]);
                    memcpy(&blob.bytes[index * 2], &value, 2);
                }
            }
            else
            {
                layout.component_type = 5125;
                blob.bytes.resize(treated.indices.size() * 4);
                memcpy(blob.bytes.data(), treated.indices.data(), blob.bytes.size());
            }
            set(primitive, "indices", number(static_cast<double>(add_accessor(document.root, blobs, move(blob), layout, treated.indices.size(), nullptr))));
        }
        const vector<uint8_t> data = pack(document, blobs);
        write_document(model.path, document, data);

        // read it back the way the game will, a file that cannot be read must never stay
        Model check;
        check.path = model.path;
        if (!gltf_file::load(model.path, check, error))
        {
            return false;
        }
        if (check.TriangleCount() != treatment.triangles || check.VertexCount() != treatment.vertices)
        {
            error = "the written model does not hold the geometry it should";
            return false;
        }
        return true;
    }
}
