/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "mesh_doctor.h"
#include "gltf_file.h"
#include "surface_distance.h"
#include "geometry/generated_cache.h"
#include "geometry/mesh.h"
#include "resource/project_paths.h"
#include "meshoptimizer/meshoptimizer.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <numeric>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
//=======================================

//= NAMESPACES =========
using namespace std;
using namespace spartan;
//======================

namespace mesh_doctor
{
    namespace
    {
        // raise this when a treatment changes, remembered results are then worked out again
        constexpr uint32_t recipe_version   = 7;
        const char* const results_file      = "cache/mesh_doctor/results.txt";
        const char* const originals_folder  = "cache/mesh_doctor/originals/";
        constexpr float normal_drift        = 0.08f; // about five degrees, what the shading may turn at the full tolerance
        constexpr float bend_limit          = 7.0f;  // degrees, all but one percent of the surface has to stay below it
        constexpr float shiny_normal_drift  = 0.015f; // the same two for paint, chrome and glass, where a reflection gives a dent away
        constexpr float shiny_bend_limit    = 1.0f;  // all but a thousandth of the surface
        constexpr float closest_look        = 0.25f; // metres, small pieces are seen from about here at the closest

        // files differ in size by a factor of ten thousand, so every worker takes the next one instead of a fixed share
        template<typename Function>
        void for_each_parallel(const size_t count, Progress& progress, Function&& function)
        {
            progress.done  = 0;
            progress.total = static_cast<uint32_t>(count);
            atomic<size_t> next{0};
            const uint32_t worker_count = clamp(thread::hardware_concurrency(), 4u, 34u) - 2u;
            vector<thread> workers;
            for (uint32_t i = 0; i < worker_count; i++)
            {
                workers.emplace_back([&]()
                {
                    for (size_t index = next++; index < count && !progress.cancel; index = next++)
                    {
                        function(index);
                        progress.done++;
                    }
                });
            }
            for (thread& worker : workers)
            {
                worker.join();
            }
        }

        string lower_extension(const string& path)
        {
            string extension = filesystem::path(path).extension().string();
            transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
            return extension;
        }

        bool is_mesh_file(const string& path)
        {
            const string extension = lower_extension(path);
            return extension == ".mesh" || extension == ".gltf" || extension == ".glb";
        }

        // every file of an asset, a gltf keeps its geometry in a second one
        vector<string> files_of(const string& path)
        {
            vector<string> files = { path };
            if (lower_extension(path) == ".gltf")
            {
                for (const string& buffer : gltf_file::buffer_paths(path))
                {
                    files.push_back(buffer);
                }
            }
            return files;
        }

        uint64_t hash_file(const string& path)
        {
            ifstream stream(path, ios::binary | ios::ate);
            if (!stream)
            {
                return 0;
            }
            vector<char> bytes(static_cast<size_t>(stream.tellg()));
            stream.seekg(0);
            stream.read(bytes.data(), bytes.size());
            return generated_cache::HashBytes(bytes.data(), bytes.size());
        }

        void stamp(const string& path, uint64_t& bytes, int64_t& write_time)
        {
            bytes      = 0;
            write_time = 0;
            for (const string& file : files_of(path))
            {
                error_code error;
                bytes += filesystem::file_size(file, error);
                write_time = max<int64_t>(write_time, filesystem::last_write_time(file, error).time_since_epoch().count());
            }
        }

        //= KEPT ORIGINALS =======================================================================

        struct Record
        {
            map<string, uint64_t> results; // the files we wrote and what they hashed to
            uint64_t triangles = 0;
            uint64_t vertices  = 0;
            uint64_t bytes     = 0;
        };

        string original_path(const string& path)
        {
            return string(originals_folder) + path;
        }

        bool read_record(const string& path, Record& record)
        {
            ifstream stream(original_path(path) + ".txt");
            if (!stream)
            {
                return false;
            }
            string line;
            while (getline(stream, line))
            {
                stringstream fields(line);
                string kind;
                fields >> kind;
                if (kind == "counts")
                {
                    fields >> record.triangles >> record.vertices >> record.bytes;
                }
                else if (kind == "file")
                {
                    uint64_t hash = 0;
                    fields >> hash;
                    fields.get();
                    string file;
                    getline(fields, file);
                    record.results[file] = hash;
                }
            }
            return !record.results.empty();
        }

        // a build script may have written the file again since, then the kept original belongs to an older mesh
        bool read_valid_record(const string& path, Record& record)
        {
            if (!read_record(path, record))
            {
                return false;
            }
            for (const auto& [file, hash] : record.results)
            {
                if (!filesystem::exists(original_path(file)) || hash_file(file) != hash)
                {
                    return false;
                }
            }
            return true;
        }

        //= REMEMBERED RESULTS ===================================================================

        mutex results_mutex;

        string result_line(const Entry& e)
        {
            char numbers[512];
            snprintf(numbers, sizeof(numbers), "%u\t%llu\t%lld\t%llu\t%llu\t%u\t%.9g\t%.9g\t%.9g\t%d\t%llu\t%llu\t%.9g\t%.9g\t%.9g\t",
                recipe_version, static_cast<unsigned long long>(e.bytes), static_cast<long long>(e.write_time),
                static_cast<unsigned long long>(e.triangles), static_cast<unsigned long long>(e.vertices), e.parts, e.size, e.area, e.edge,
                e.checked ? 1 : 0, static_cast<unsigned long long>(e.light_triangles), static_cast<unsigned long long>(e.light_vertices),
                e.moved_max, e.bend_degrees, e.tolerance);
            return numbers + e.locked + "\t" + e.path;
        }

        unordered_map<string, Entry> read_results()
        {
            lock_guard lock(results_mutex);
            unordered_map<string, Entry> results;
            ifstream stream(results_file);
            string line;
            while (getline(stream, line))
            {
                vector<string> fields;
                stringstream split(line);
                string field;
                while (getline(split, field, '\t'))
                {
                    fields.push_back(field);
                }
                if (fields.size() != 17 || fields[0] != to_string(recipe_version))
                {
                    continue;
                }
                Entry e;
                e.bytes           = strtoull(fields[1].c_str(), nullptr, 10);
                e.write_time      = strtoll(fields[2].c_str(), nullptr, 10);
                e.triangles       = strtoull(fields[3].c_str(), nullptr, 10);
                e.vertices        = strtoull(fields[4].c_str(), nullptr, 10);
                e.parts           = static_cast<uint32_t>(strtoul(fields[5].c_str(), nullptr, 10));
                e.size            = strtof(fields[6].c_str(), nullptr);
                e.area            = strtof(fields[7].c_str(), nullptr);
                e.edge            = strtof(fields[8].c_str(), nullptr);
                e.checked         = fields[9] == "1";
                e.light_triangles = strtoull(fields[10].c_str(), nullptr, 10);
                e.light_vertices  = strtoull(fields[11].c_str(), nullptr, 10);
                e.moved_max       = strtof(fields[12].c_str(), nullptr);
                e.bend_degrees    = strtof(fields[13].c_str(), nullptr);
                e.tolerance       = strtof(fields[14].c_str(), nullptr);
                e.locked          = fields[15];
                e.path            = fields[16];
                results.emplace(e.path, move(e));
            }
            return results;
        }

        void write_results(const vector<Entry>& entries)
        {
            lock_guard lock(results_mutex);
            error_code error;
            filesystem::create_directories(filesystem::path(results_file).parent_path(), error);
            ofstream stream(results_file, ios::trunc);
            for (const Entry& entry : entries)
            {
                stream << result_line(entry) << "\n";
            }
        }

        //= MEASURING ============================================================================

        void measure(Entry& entry, const Model& model)
        {
            entry.triangles = 0;
            entry.vertices  = 0;
            entry.parts     = static_cast<uint32_t>(model.parts.size());
            double area     = 0.0;
            for (const Part& part : model.parts)
            {
                entry.triangles += part.TriangleCount();
                entry.vertices  += part.VertexCount();
                const float scale = part.metres_per_unit;
                double part_area = 0.0;
                for (size_t i = 0; i + 2 < part.indices.size(); i += 3)
                {
                    part_area += triangle_area(&part.positions[part.indices[i] * 3], &part.positions[part.indices[i + 1] * 3], &part.positions[part.indices[i + 2] * 3]);
                }
                area += part_area * scale * scale;
            }
            entry.size = model.Size();
            entry.area = static_cast<float>(area);
            // the side of an equilateral triangle that covers the average share of the surface
            entry.edge = entry.triangles ? static_cast<float>(sqrt(2.3094 * area / static_cast<double>(entry.triangles))) : 0.0f;
        }

        // seen from as far away as it is big and never closer than half a metre, on a 4k screen, a triangle that is
        // sixteen pixels wide already gives a smooth outline, density is how many triangles sit where one would do
        void rate_density(Entry& entry)
        {
            const float view_distance = max(0.5f, entry.size);
            const float ideal_edge    = view_distance * 0.000535f * 16.0f;
            entry.density             = entry.edge > 0.0f ? (ideal_edge / entry.edge) * (ideal_edge / entry.edge) : 0.0f;
        }

        void name_entry(Entry& entry)
        {
            const filesystem::path path(entry.path);
            entry.name   = path.stem().string();
            entry.folder = path.parent_path().generic_string();
        }

        void read_treated_state(Entry& entry)
        {
            Record record;
            entry.treated = read_valid_record(entry.path, record);
            if (entry.treated)
            {
                entry.original_triangles = record.triangles;
                entry.original_vertices  = record.vertices;
                entry.original_bytes     = record.bytes;
            }
        }

        //= TREATING =============================================================================

        struct WeldContext
        {
            const Part* part = nullptr;
        };

        const Part::Attribute* find_attribute(const Part& part, const char* name)
        {
            for (const Part::Attribute& attribute : part.attributes)
            {
                if (attribute.name == name)
                {
                    return &attribute;
                }
            }
            return nullptr;
        }

        // two vertices at the same place are one when nothing you can see tells them apart, exporters leave normals and
        // tangents a rounding step away from each other and that alone can double the vertex count
        int same_vertex(void* context, unsigned int a, unsigned int b)
        {
            const Part& part = *static_cast<WeldContext*>(context)->part;
            if (!part.normals.empty())
            {
                const float* na = &part.normals[a * 3];
                const float* nb = &part.normals[b * 3];
                if (na[0] * nb[0] + na[1] * nb[1] + na[2] * nb[2] < 0.9998f)
                {
                    return 0;
                }
            }
            if (!part.uvs.empty())
            {
                if (fabs(part.uvs[a * 2] - part.uvs[b * 2]) > 2e-5f || fabs(part.uvs[a * 2 + 1] - part.uvs[b * 2 + 1]) > 2e-5f)
                {
                    return 0;
                }
            }
            for (const Part::Attribute& attribute : part.attributes)
            {
                if (attribute.name == "POSITION" || attribute.name == "NORMAL" || attribute.name == "TEXCOORD_0")
                {
                    continue;
                }
                const uint8_t* ra = &part.raw[a * static_cast<size_t>(part.stride) + attribute.offset];
                const uint8_t* rb = &part.raw[b * static_cast<size_t>(part.stride) + attribute.offset];
                if (attribute.name == "TANGENT" && attribute.size == 16)
                {
                    float ta[4], tb[4];
                    memcpy(ta, ra, 16);
                    memcpy(tb, rb, 16);
                    if (ta[0] * tb[0] + ta[1] * tb[1] + ta[2] * tb[2] < 0.98f || ta[3] * tb[3] < 0.0f)
                    {
                        return 0;
                    }
                }
                else if (attribute.name == "TANGENT_PACKED")
                {
                    uint32_t ta, tb;
                    memcpy(&ta, ra, 4);
                    memcpy(&tb, rb, 4);
                    if (vertex_pack::unpack_oct_snorm16(ta).Dot(vertex_pack::unpack_oct_snorm16(tb)) < 0.98f)
                    {
                        return 0;
                    }
                }
                else if (memcmp(ra, rb, attribute.size) != 0)
                {
                    return 0;
                }
            }
            return 1;
        }

        void keep_as_is(const Part& part, TreatedPart& treated)
        {
            treated.indices = part.indices;
            treated.vertex_source.resize(part.VertexCount());
            iota(treated.vertex_source.begin(), treated.vertex_source.end(), 0u);
            treated.moved.assign(part.VertexCount(), 0.0f);
        }

        struct Judgement
        {
            float moved_max = 0.0f; // file units
            float bend      = 0.0f; // degrees
            bool passed     = false;
        };

        // the distance between the two surfaces, both ways, so neither a flattened bump nor a new one can hide. moved gets the
        // distance of every vertex, failed only the original vertices around the places that went too far
        Judgement judge(const Part& part, const SurfaceDistance& original, const vector<uint32_t>& welded, const vector<uint32_t>& indices, const float limit, const float bend_allowed, vector<float>* moved, vector<uint8_t>* failed = nullptr)
        {
            Judgement result;
            SurfaceDistance simplified(part.positions, indices);
            vector<uint8_t> visited(part.VertexCount(), 0);
            // how far the shading turned and how much surface that is, a tiny rounded edge holds many vertices and little to see
            vector<pair<float, float>> bends;
            bends.reserve(part.VertexCount());
            vector<float> surface(part.VertexCount(), 0.0f);
            for (size_t i = 0; i + 2 < welded.size(); i += 3)
            {
                const float share = static_cast<float>(triangle_area(&part.positions[welded[i] * 3], &part.positions[welded[i + 1] * 3], &part.positions[welded[i + 2] * 3]) / 3.0);
                for (size_t corner = 0; corner < 3; corner++)
                {
                    surface[welded[i + corner]] += share;
                }
            }
            const bool only_limit = moved == nullptr;
            const bool stop_early = only_limit && failed == nullptr;

            // what both surfaces share has not moved, so only the places that changed are measured
            vector<uint8_t> kept(part.VertexCount(), 0);
            for (const uint32_t vertex : indices)
            {
                kept[vertex] = 1;
            }
            auto triangle_key = [](const uint32_t* corners)
            {
                array<uint32_t, 3> key = { corners[0], corners[1], corners[2] };
                sort(key.begin(), key.end());
                return key;
            };
            auto triangle_keys = [&](const vector<uint32_t>& source)
            {
                vector<array<uint32_t, 3>> keys;
                keys.reserve(source.size() / 3);
                for (size_t i = 0; i + 2 < source.size(); i += 3)
                {
                    keys.push_back(triangle_key(&source[i]));
                }
                sort(keys.begin(), keys.end());
                return keys;
            };
            const vector<array<uint32_t, 3>> keys_before = triangle_keys(welded);
            const vector<array<uint32_t, 3>> keys_after  = triangle_keys(indices);

            auto note = [&](const uint32_t vertex, const float distance)
            {
                result.moved_max = max(result.moved_max, distance);
                if (moved)
                {
                    (*moved)[vertex] = max((*moved)[vertex], distance);
                }
                if (failed && distance > limit)
                {
                    (*failed)[vertex] = 1;
                }
                return !stop_early || distance <= limit;
            };

            for (size_t i = 0; i + 2 < welded.size(); i += 3)
            {
                float centre[3] = { 0.0f, 0.0f, 0.0f };
                for (size_t corner = 0; corner < 3; corner++)
                {
                    const uint32_t vertex = welded[i + corner];
                    const float* position = &part.positions[vertex * 3];
                    for (int axis = 0; axis < 3; axis++)
                    {
                        centre[axis] += position[axis] / 3.0f;
                    }
                    if (visited[vertex])
                    {
                        continue;
                    }
                    visited[vertex] = 1;
                    if (kept[vertex])
                    {
                        bends.push_back({ 0.0f, surface[vertex] });
                        continue;
                    }
                    if (part.normals.empty())
                    {
                        if (!note(vertex, simplified.Distance(position, only_limit ? limit : FLT_MAX)))
                        {
                            return result;
                        }
                        continue;
                    }
                    float facing = 1.0f;
                    if (!note(vertex, simplified.DistanceAndFacing(position, &part.normals[vertex * 3], part.normals, limit * 0.25f, facing, only_limit ? limit : FLT_MAX)))
                    {
                        return result;
                    }
                    bends.push_back({ acos(clamp(facing, -1.0f, 1.0f)) * 57.29578f, surface[vertex] });
                    if (failed && bends.back().first > bend_allowed)
                    {
                        (*failed)[vertex] = 1;
                    }
                }
                if (binary_search(keys_after.begin(), keys_after.end(), triangle_key(&welded[i])))
                {
                    continue;
                }
                if (only_limit)
                {
                    if (!simplified.Within(centre, limit))
                    {
                        result.moved_max = FLT_MAX;
                        if (stop_early)
                        {
                            return result;
                        }
                        for (size_t corner = 0; corner < 3; corner++)
                        {
                            (*failed)[welded[i + corner]] = 1;
                        }
                    }
                    continue;
                }
                const float distance = simplified.Distance(centre);
                for (size_t corner = 0; corner < 3; corner++)
                {
                    if (!note(welded[i + corner], distance))
                    {
                        return result;
                    }
                }
            }

            for (size_t i = 0; i + 2 < indices.size(); i += 3)
            {
                if (binary_search(keys_before.begin(), keys_before.end(), triangle_key(&indices[i])))
                {
                    continue;
                }
                const float* a = &part.positions[indices[i] * 3];
                const float* b = &part.positions[indices[i + 1] * 3];
                const float* c = &part.positions[indices[i + 2] * 3];
                const float samples[4][3] =
                {
                    { (a[0] + b[0] + c[0]) / 3.0f, (a[1] + b[1] + c[1]) / 3.0f, (a[2] + b[2] + c[2]) / 3.0f },
                    { (a[0] + b[0]) * 0.5f, (a[1] + b[1]) * 0.5f, (a[2] + b[2]) * 0.5f },
                    { (b[0] + c[0]) * 0.5f, (b[1] + c[1]) * 0.5f, (b[2] + c[2]) * 0.5f },
                    { (c[0] + a[0]) * 0.5f, (c[1] + a[1]) * 0.5f, (c[2] + a[2]) * 0.5f }
                };
                for (int sample = 0; sample < 4; sample++)
                {
                    if (only_limit)
                    {
                        if (!original.Within(samples[sample], limit))
                        {
                            result.moved_max = FLT_MAX;
                            if (stop_early)
                            {
                                return result;
                            }
                            const size_t triangle = original.Nearest(samples[sample]) * size_t(3);
                            for (size_t corner = 0; corner < 3; corner++)
                            {
                                (*failed)[welded[triangle + corner]] = 1;
                            }
                        }
                        continue;
                    }
                    const float distance = original.Distance(samples[sample]);
                    for (size_t corner = 0; corner < 3; corner++)
                    {
                        if (!note(indices[i + corner], distance))
                        {
                            return result;
                        }
                    }
                }
            }

            if (!bends.empty())
            {
                double total = 0.0;
                for (const auto& [turned, area] : bends)
                {
                    total += area;
                }
                sort(bends.begin(), bends.end(), greater<>());
                double above = 0.0;
                for (const auto& [turned, area] : bends)
                {
                    above      += area;
                    result.bend = turned;
                    if (above > total * (part.shiny ? 0.001 : 0.01))
                    {
                        break;
                    }
                }
            }
            result.passed = result.moved_max <= limit && result.bend <= bend_allowed;
            return result;
        }

        void treat_part(const Part& part, const float tolerance_metres, const float strength, TreatedPart& treated, const atomic<bool>* cancel)
        {
            // the shading may turn more at a higher strength too, but slower than the surface may move, a glossy panel shows it first
            const float shading_share = sqrt(max(strength, 0.01f));
            const float bend_allowed  = part.shiny ? shiny_bend_limit : bend_limit * shading_share;
            const float drift         = part.shiny ? shiny_normal_drift : normal_drift * shading_share;
            const size_t vertex_count = part.VertexCount();
            if (!part.locked.empty() || part.TriangleCount() < 8 || vertex_count < 8)
            {
                keep_as_is(part, treated);
                return;
            }

            float low[3]  = {  FLT_MAX,  FLT_MAX,  FLT_MAX };
            float high[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
            for (size_t i = 0; i < part.positions.size(); i++)
            {
                low[i % 3]  = min(low[i % 3], part.positions[i]);
                high[i % 3] = max(high[i % 3], part.positions[i]);
            }
            const float extent = max({ high[0] - low[0], high[1] - low[1], high[2] - low[2] });
            const float limit  = tolerance_metres / max(part.metres_per_unit, 1e-9f);
            if (extent <= 0.0f || limit <= 0.0f)
            {
                keep_as_is(part, treated);
                return;
            }

            // one vertex for every place that looks like one, and no triangles without a surface
            vector<uint32_t> remap(vertex_count);
            WeldContext context{ &part };
            const size_t unique_count = meshopt_generateVertexRemapCustom(remap.data(), part.indices.data(), part.indices.size(), part.positions.data(), vertex_count, sizeof(float) * 3, same_vertex, &context);
            vector<uint32_t> representative(unique_count, UINT32_MAX);
            for (uint32_t vertex = 0; vertex < vertex_count; vertex++)
            {
                if (remap[vertex] != UINT32_MAX && representative[remap[vertex]] == UINT32_MAX)
                {
                    representative[remap[vertex]] = vertex;
                }
            }
            vector<uint32_t> welded;
            welded.reserve(part.indices.size());
            for (size_t i = 0; i + 2 < part.indices.size(); i += 3)
            {
                const uint32_t a = representative[remap[part.indices[i]]];
                const uint32_t b = representative[remap[part.indices[i + 1]]];
                const uint32_t c = representative[remap[part.indices[i + 2]]];
                if (a != b && b != c && a != c && triangle_area(&part.positions[a * 3], &part.positions[b * 3], &part.positions[c * 3]) > 0.0f)
                {
                    welded.insert(welded.end(), { a, b, c });
                }
            }
            if (welded.size() < 24)
            {
                keep_as_is(part, treated);
                return;
            }

            // shading and texture position count as distance too, weighted so that all three reach the limit together
            double area = 0.0, uv_area = 0.0;
            for (size_t i = 0; i < welded.size(); i += 3)
            {
                area += triangle_area(&part.positions[welded[i] * 3], &part.positions[welded[i + 1] * 3], &part.positions[welded[i + 2] * 3]);
                if (!part.uvs.empty())
                {
                    const float* a = &part.uvs[welded[i] * 2];
                    const float* b = &part.uvs[welded[i + 1] * 2];
                    const float* c = &part.uvs[welded[i + 2] * 2];
                    uv_area += fabs((b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])) * 0.5;
                }
            }
            const uint32_t normal_count    = part.normals.empty() ? 0 : 3;
            const uint32_t uv_count        = part.uvs.empty() || uv_area <= 0.0 ? 0 : 2;
            const uint32_t attribute_count = normal_count + uv_count;
            const float units_per_uv       = uv_count ? static_cast<float>(sqrt(area / uv_area)) : 0.0f;
            vector<float> attributes(vertex_count * max(attribute_count, 1u));
            for (size_t vertex = 0; vertex < vertex_count; vertex++)
            {
                float* target = &attributes[vertex * attribute_count];
                for (uint32_t i = 0; i < normal_count; i++)
                {
                    target[i] = part.normals[vertex * 3 + i];
                }
                for (uint32_t i = 0; i < uv_count; i++)
                {
                    target[normal_count + i] = part.uvs[vertex * 2 + i];
                }
            }
            // where a corner is meant to be hard, or a texture has a seam, the split between the vertices has to stay
            vector<uint8_t> protect(vertex_count, 0);
            vector<uint32_t> places(vertex_count);
            meshopt_generatePositionRemap(places.data(), part.positions.data(), vertex_count, sizeof(float) * 3);
            {
                vector<uint8_t> used(vertex_count, 0);
                for (const uint32_t vertex : welded)
                {
                    used[vertex] = 1;
                }
                vector<uint32_t> first(vertex_count, UINT32_MAX);
                for (uint32_t vertex = 0; vertex < vertex_count; vertex++)
                {
                    if (!used[vertex])
                    {
                        continue;
                    }
                    uint32_t& other = first[places[vertex]];
                    if (other == UINT32_MAX)
                    {
                        other = vertex;
                        continue;
                    }
                    bool split = false;
                    if (normal_count)
                    {
                        const float* na = &part.normals[vertex * 3];
                        const float* nb = &part.normals[other * 3];
                        split |= na[0] * nb[0] + na[1] * nb[1] + na[2] * nb[2] < 0.94f;
                    }
                    if (uv_count)
                    {
                        split |= (fabs(part.uvs[vertex * 2] - part.uvs[other * 2]) + fabs(part.uvs[vertex * 2 + 1] - part.uvs[other * 2 + 1])) * units_per_uv > limit * 3.0f;
                    }
                    if (split)
                    {
                        protect[vertex] = meshopt_SimplifyVertex_Protect;
                        protect[other]  = meshopt_SimplifyVertex_Protect;
                    }
                }
            }

            // a file can hold a hundred bolts or a whole row of lamps, so every loose piece gets a limit for its own size. pieces of
            // about the same size are worked on together
            vector<pair<float, vector<uint32_t>>> groups;
            {
                vector<uint32_t> owner(vertex_count);
                iota(owner.begin(), owner.end(), 0u);
                auto find_owner = [&](uint32_t vertex)
                {
                    while (owner[vertex] != vertex)
                    {
                        owner[vertex] = owner[owner[vertex]];
                        vertex        = owner[vertex];
                    }
                    return vertex;
                };
                for (size_t i = 0; i < welded.size(); i += 3)
                {
                    const uint32_t first = find_owner(places[welded[i]]);
                    owner[find_owner(places[welded[i + 1]])] = first;
                    owner[find_owner(places[welded[i + 2]])] = first;
                }
                vector<array<float, 6>> boxes(vertex_count, { FLT_MAX, FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX });
                for (const uint32_t vertex : welded)
                {
                    array<float, 6>& box = boxes[find_owner(places[vertex])];
                    for (int axis = 0; axis < 3; axis++)
                    {
                        const float value = part.positions[vertex * size_t(3) + axis];
                        box[axis]         = min(box[axis], value);
                        box[axis + 3]     = max(box[axis + 3], value);
                    }
                }
                map<int, vector<uint32_t>> bands;
                for (size_t i = 0; i < welded.size(); i += 3)
                {
                    const array<float, 6>& box = boxes[find_owner(places[welded[i]])];
                    const float size           = max({ box[3] - box[0], box[4] - box[1], box[5] - box[2] }) * part.metres_per_unit;
                    const int band             = clamp(static_cast<int>(floor(2.0f * log2(max(size, closest_look) / closest_look))), 0, 16);
                    bands[band].insert(bands[band].end(), welded.begin() + i, welded.begin() + i + 3);
                }
                for (auto& [band, triangles] : bands)
                {
                    const float size = closest_look * exp2(static_cast<float>(band) * 0.5f);
                    groups.push_back({ min(limit, default_tolerance(size) * strength / max(part.metres_per_unit, 1e-9f)), move(triangles) });
                }
            }

            vector<uint32_t> best;
            best.reserve(welded.size());
            treated.moved.assign(vertex_count, 0.0f);
            Judgement final_judgement;
            for (const auto& [group_limit, group] : groups)
            {
                vector<float> weights;
                weights.resize(normal_count, group_limit / extent / drift);
                // a texture may slide three times further than the surface moves, a seam still never opens
                weights.resize(attribute_count, units_per_uv / extent / 3.0f);

                const SurfaceDistance original(part.positions, group);
                vector<uint32_t> least = group;
                auto attempt = [&](const float share, const unsigned int options)
                {
                    // a few bad places do not decide for the whole part, their vertices are locked and the rest is reduced again
                    vector<uint8_t> locks = protect;
                    vector<uint8_t> failed(vertex_count, 0);
                    for (int round = 0; round < 8 && !(cancel && *cancel); round++)
                    {
                        vector<uint32_t> reduced(group.size());
                        const size_t count = meshopt_simplifyWithAttributes(reduced.data(), group.data(), group.size(), part.positions.data(), vertex_count, sizeof(float) * 3, attribute_count ? attributes.data() : nullptr, sizeof(float) * attribute_count,
                            attribute_count ? weights.data() : nullptr, attribute_count, locks.data(), 0, group_limit * share, options | meshopt_SimplifyErrorAbsolute, nullptr);
                        reduced.resize(count);
                        if (count >= least.size())
                        {
                            return;
                        }
                        fill(failed.begin(), failed.end(), uint8_t(0));
                        if (count >= 12 && judge(part, original, group, reduced, group_limit, bend_allowed, nullptr, &failed).passed)
                        {
                            least = move(reduced);
                            return;
                        }
                        if (count < 12)
                        {
                            return;
                        }
                        // from the second round on the neighbours are locked too, that settles the stubborn places
                        vector<uint8_t> spread = failed;
                        if (round > 0)
                        {
                            for (size_t i = 0; i < group.size(); i += 3)
                            {
                                if (failed[group[i]] || failed[group[i + 1]] || failed[group[i + 2]])
                                {
                                    spread[group[i]] = spread[group[i + 1]] = spread[group[i + 2]] = 1;
                                }
                            }
                        }
                        for (size_t vertex = 0; vertex < vertex_count; vertex++)
                        {
                            if (spread[vertex])
                            {
                                locks[vertex] |= meshopt_SimplifyVertex_Lock;
                            }
                        }
                    }
                };

                // as low as possible: the measured result decides, so the reduction may ask for more than the limit
                for (const float share : { 1.0f, 2.5f, 0.4f })
                {
                    if (share < 1.0f && least.size() < group.size())
                    {
                        break;
                    }
                    attempt(share, meshopt_SimplifyPermissive);
                }
                if (least.size() * 10 > group.size() * 9)
                {
                    attempt(1.0f, 0u);
                }

                if (least.size() < group.size())
                {
                    const Judgement judged    = judge(part, original, group, least, group_limit, bend_allowed, &treated.moved);
                    final_judgement.moved_max = max(final_judgement.moved_max, judged.moved_max);
                    final_judgement.bend      = max(final_judgement.bend, judged.bend);
                }
                best.insert(best.end(), least.begin(), least.end());
            }

            // the graphics card likes neighbours close together, both in the triangle list and in the vertices
            vector<uint32_t> ordered(best.size());
            meshopt_optimizeVertexCache(ordered.data(), best.data(), best.size(), vertex_count);
            vector<uint32_t> fetch(vertex_count);
            const size_t kept = meshopt_optimizeVertexFetchRemap(fetch.data(), ordered.data(), ordered.size(), vertex_count);
            if (best.size() * 100 > part.indices.size() * 98 && kept * 100 > vertex_count * 98)
            {
                keep_as_is(part, treated);
                return;
            }

            for (float& distance : treated.moved)
            {
                distance *= part.metres_per_unit;
            }
            // the welded away twins show the same distance as the vertex that stands in for them
            for (uint32_t vertex = 0; vertex < vertex_count; vertex++)
            {
                if (remap[vertex] != UINT32_MAX)
                {
                    treated.moved[vertex] = treated.moved[representative[remap[vertex]]];
                }
            }
            treated.moved_max    = final_judgement.moved_max * part.metres_per_unit;
            treated.bend_degrees = final_judgement.bend;
            treated.changed      = true;
            treated.vertex_source.resize(kept);
            for (uint32_t vertex = 0; vertex < vertex_count; vertex++)
            {
                if (fetch[vertex] != UINT32_MAX)
                {
                    treated.vertex_source[fetch[vertex]] = vertex;
                }
            }
            treated.indices.resize(ordered.size());
            for (size_t i = 0; i < ordered.size(); i++)
            {
                treated.indices[i] = fetch[ordered[i]];
            }
        }

        //= NATIVE MESH FILES ====================================================================

        string read_text(const filesystem::path& path)
        {
            ifstream file(path, ios::binary);
            return string(istreambuf_iterator<char>(file), istreambuf_iterator<char>());
        }

        bool is_shiny_material(const string& path)
        {
            const string text = read_text(path);
            auto number = [&](const char* name, const float fallback)
            {
                const string tag   = string("<") + name + ">";
                const size_t start = text.find(tag);
                return start == string::npos ? fallback : strtof(text.c_str() + start + tag.size(), nullptr);
            };
            // slot 4 is the roughness map, with one the number is only a factor
            const size_t slot      = text.find("<texture_4 ");
            const size_t slot_path = slot == string::npos ? string::npos : text.find("texture_path=\"", slot);
            const bool textured    = slot_path != string::npos && text.compare(slot_path + 14, 1, "\"") != 0;
            return number("clearcoat", 0.0f) > 0.3f || (!textured && number("roughness", 1.0f) < 0.3f);
        }

        // a .mesh does not know its material, the worlds and prefabs that place it do
        bool is_shiny_mesh(const string& path)
        {
            static const unordered_set<string> shiny = []()
            {
                unordered_set<string> meshes;
                unordered_map<string, bool> materials;
                for (const char* folder : { "worlds", "library", "trees", "models" })
                {
                    error_code code;
                    for (filesystem::recursive_directory_iterator file(folder, code), end; !code && file != end; file.increment(code))
                    {
                        const string extension = file->path().extension().string();
                        if (extension != ".world" && extension != ".prefab")
                        {
                            continue;
                        }
                        const string text = read_text(file->path());
                        for (size_t at = text.find("mesh_path=\""); at != string::npos; at = text.find("mesh_path=\"", at + 1))
                        {
                            const size_t line_end = text.find('>', at);
                            const size_t finish   = text.find("material_path=\"", at);
                            if (finish == string::npos || finish > line_end)
                            {
                                continue;
                            }
                            const string mesh     = text.substr(at + 11, text.find('"', at + 11) - at - 11);
                            const string material = text.substr(finish + 15, text.find('"', finish + 15) - finish - 15);
                            const auto [known, added] = materials.try_emplace(material, false);
                            if (added)
                            {
                                known->second = is_shiny_material(material);
                            }
                            if (known->second)
                            {
                                meshes.insert(mesh);
                            }
                        }
                    }
                }
                return meshes;
            }();
            return shiny.contains(path);
        }

        bool load_native(const string& path, Model& model, string& error)
        {
            const bool shiny = is_shiny_mesh(model.path);
            Mesh mesh;
            if (!mesh.LoadNativeCpu(path))
            {
                error = "the mesh file could not be read";
                return false;
            }
            const uint32_t flags = mesh.GetFlags();
            if (flags & static_cast<uint32_t>(MeshFlags::FoliageCardClusters))
            {
                model.locked = "Tree from the Tree Creator, change its settings there";
            }
            else if (flags & static_cast<uint32_t>(MeshFlags::PostProcessPreserveTerrainEdges))
            {
                model.locked = "Terrain tile, its edges have to match the next one";
            }
            for (uint32_t i = 0; i < mesh.GetSubMeshCount(); i++)
            {
                if (!mesh.HasGeometry(i))
                {
                    continue;
                }
                vector<RHI_Vertex_PosTexNorTan> vertices;
                Part part;
                if (!mesh.ReadGeometry(i, &part.indices, &vertices))
                {
                    error = "the full detail of the mesh could not be read";
                    return false;
                }
                part.name       = "Part " + to_string(i + 1);
                part.shiny      = shiny;
                part.mesh       = i;
                part.stride     = sizeof(RHI_Vertex_PosTexNorTan);
                part.attributes =
                {
                    { "POSITION",       "VEC3",   5126, false, 0,  12 },
                    { "TEXCOORD_0",     "SCALAR", 5125, false, 12, 4 },
                    { "NORMAL",         "SCALAR", 5125, false, 16, 4 },
                    { "TANGENT_PACKED", "SCALAR", 5125, false, 20, 4 }
                };
                part.raw.resize(vertices.size() * part.stride);
                memcpy(part.raw.data(), vertices.data(), part.raw.size());
                part.positions.reserve(vertices.size() * 3);
                part.normals.reserve(vertices.size() * 3);
                part.uvs.reserve(vertices.size() * 2);
                for (const RHI_Vertex_PosTexNorTan& vertex : vertices)
                {
                    const math::Vector3 normal = vertex.get_normal();
                    const math::Vector2 uv     = vertex.get_uv();
                    part.positions.insert(part.positions.end(), { vertex.pos[0], vertex.pos[1], vertex.pos[2] });
                    part.normals.insert(part.normals.end(), { normal.x, normal.y, normal.z });
                    part.uvs.insert(part.uvs.end(), { uv.x, uv.y });
                }
                model.parts.push_back(move(part));
            }
            return true;
        }

        bool save_native(const Model& model, const Treatment& treatment, string& error)
        {
            Mesh source;
            if (!source.LoadNativeCpu(model.source))
            {
                error = "the original mesh could not be read";
                return false;
            }
            Mesh result;
            result.SetObjectName(filesystem::path(model.path).stem().string());
            result.SetFlags(source.GetFlags());
            // materials and prefabs point at sub meshes by number, so every slot keeps its place
            result.ReserveSubMeshes(source.GetSubMeshCount());
            for (size_t i = 0; i < model.parts.size(); i++)
            {
                const Part& part           = model.parts[i];
                const TreatedPart& treated = treatment.parts[i];
                vector<RHI_Vertex_PosTexNorTan> vertices(treated.vertex_source.size());
                for (size_t vertex = 0; vertex < vertices.size(); vertex++)
                {
                    memcpy(&vertices[vertex], &part.raw[treated.vertex_source[vertex] * static_cast<size_t>(part.stride)], part.stride);
                }
                vector<uint32_t> indices = treated.indices;
                result.AddGeometry(vertices, indices, part.mesh);
            }
            result.SaveToFile(model.path);

            Model check;
            if (!load_native(model.path, check, error))
            {
                return false;
            }
            if (check.TriangleCount() != treatment.triangles)
            {
                error = "the written mesh does not hold the triangles it should";
                return false;
            }
            return true;
        }

        bool copy_files(const vector<string>& files, const bool to_originals, string& error)
        {
            for (const string& file : files)
            {
                const string from = to_originals ? file : original_path(file);
                const string to   = to_originals ? original_path(file) : file;
                error_code code;
                filesystem::create_directories(filesystem::path(to).parent_path(), code);
                filesystem::copy_file(from, to, filesystem::copy_options::overwrite_existing, code);
                if (code)
                {
                    error = "could not copy " + from + ": " + code.message();
                    return false;
                }
            }
            return true;
        }

        //= TEXTURES =============================================================================

        bool read_image_size(const string& path, uint32_t& width, uint32_t& height)
        {
            ifstream stream(path, ios::binary);
            uint8_t head[32] = {};
            stream.read(reinterpret_cast<char*>(head), sizeof(head));
            if (!stream)
            {
                return false;
            }
            auto big = [](const uint8_t* bytes) { return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) | (uint32_t(bytes[2]) << 8) | uint32_t(bytes[3]); };
            if (memcmp(head, "\x89PNG", 4) == 0)
            {
                width  = big(head + 16);
                height = big(head + 20);
                return true;
            }
            if (memcmp(head, "DDS ", 4) == 0)
            {
                memcpy(&height, head + 12, 4);
                memcpy(&width, head + 16, 4);
                return true;
            }
            if (head[0] == 0xff && head[1] == 0xd8)
            {
                stream.seekg(2);
                uint8_t marker[9];
                while (stream.read(reinterpret_cast<char*>(marker), 4) && marker[0] == 0xff)
                {
                    const uint32_t length = (uint32_t(marker[2]) << 8) | marker[3];
                    const uint8_t kind    = marker[1];
                    if (kind >= 0xc0 && kind <= 0xcf && kind != 0xc4 && kind != 0xc8 && kind != 0xcc)
                    {
                        stream.read(reinterpret_cast<char*>(marker), 5);
                        height = (uint32_t(marker[1]) << 8) | marker[2];
                        width  = (uint32_t(marker[3]) << 8) | marker[4];
                        return static_cast<bool>(stream);
                    }
                    stream.seekg(static_cast<streamoff>(length) - 2, ios::cur);
                }
            }
            return false;
        }

        // build inputs and tool output live next to the assets, the game never loads them
        bool is_skipped_folder(const string& name)
        {
            return name == "sources" || name == "concept" || name == "cache" || name == "thumbnails" || name == "generated_cache" || name.starts_with(".");
        }

        template<typename Accept>
        vector<string> list_files(Accept&& accept)
        {
            vector<string> files;
            for (const char* folder : project_paths::content_folders)
            {
                error_code error;
                filesystem::recursive_directory_iterator iterator(folder, filesystem::directory_options::skip_permission_denied, error);
                for (; !error && iterator != filesystem::recursive_directory_iterator(); iterator.increment(error))
                {
                    if (iterator->is_directory(error))
                    {
                        if (is_skipped_folder(iterator->path().filename().string()))
                        {
                            iterator.disable_recursion_pending();
                        }
                        continue;
                    }
                    const string path = iterator->path().generic_string();
                    if (accept(path))
                    {
                        files.push_back(path);
                    }
                }
            }
            sort(files.begin(), files.end());
            return files;
        }
    }

    float Part::Size() const
    {
        float low[3]  = {  FLT_MAX,  FLT_MAX,  FLT_MAX };
        float high[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
        for (size_t i = 0; i < positions.size(); i++)
        {
            low[i % 3]  = min(low[i % 3], positions[i]);
            high[i % 3] = max(high[i % 3], positions[i]);
        }
        return positions.empty() ? 0.0f : max({ high[0] - low[0], high[1] - low[1], high[2] - low[2] }) * metres_per_unit;
    }

    float Model::Size() const
    {
        float low[3]  = {  FLT_MAX,  FLT_MAX,  FLT_MAX };
        float high[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
        for (const Part& part : parts)
        {
            for (size_t i = 0; i + 2 < part.positions.size(); i += 3)
            {
                for (int axis = 0; axis < 3; axis++)
                {
                    const float* row  = &part.placement[axis * 4];
                    const float value = row[0] * part.positions[i] + row[1] * part.positions[i + 1] + row[2] * part.positions[i + 2] + row[3];
                    low[axis]         = min(low[axis], value);
                    high[axis]        = max(high[axis], value);
                }
            }
        }
        return high[0] >= low[0] ? max({ high[0] - low[0], high[1] - low[1], high[2] - low[2] }) : 0.0f;
    }

    size_t Model::VertexCount() const
    {
        size_t count = 0;
        for (const Part& part : parts)
        {
            count += part.VertexCount();
        }
        return count;
    }

    size_t Model::TriangleCount() const
    {
        size_t count = 0;
        for (const Part& part : parts)
        {
            count += part.TriangleCount();
        }
        return count;
    }

    Verdict Entry::GetVerdict() const
    {
        if (treated)
        {
            return Verdict::Treated;
        }
        if (!locked.empty())
        {
            return Verdict::Locked;
        }
        if (!checked)
        {
            return Verdict::Unchecked;
        }
        const uint64_t saved = SavedTriangles();
        const float share    = SavedShare();
        if (share >= 0.5f && saved >= 5000)
        {
            return Verdict::Critical;
        }
        if (share >= 0.25f && saved >= 1000)
        {
            return Verdict::Heavy;
        }
        return Verdict::Healthy;
    }

    const char* verdict_name(const Verdict verdict)
    {
        switch (verdict)
        {
            case Verdict::Healthy:  return "healthy";
            case Verdict::Heavy:    return "heavy";
            case Verdict::Critical: return "critical";
            case Verdict::Treated:  return "treated";
            case Verdict::Locked:   return "locked";
            default:                return "unchecked";
        }
    }

    float default_tolerance(const float size_metres)
    {
        // half a millimetre per metre, seen from its own size away that is about one pixel on a 4k screen
        return clamp(size_metres * 0.0005f, 0.0001f, 0.004f);
    }

    vector<Entry> scan(Progress& progress)
    {
        const vector<string> files              = list_files(is_mesh_file);
        unordered_map<string, Entry> remembered = read_results();
        vector<Entry> entries(files.size());
        for_each_parallel(files.size(), progress, [&](const size_t index)
        {
            Entry& entry = entries[index];
            entry.path   = files[index];
            uint64_t bytes;
            int64_t write_time;
            stamp(entry.path, bytes, write_time);
            const auto found = remembered.find(entry.path);
            if (found != remembered.end() && found->second.bytes == bytes && found->second.write_time == write_time)
            {
                entry = found->second;
            }
            else
            {
                entry.bytes      = bytes;
                entry.write_time = write_time;
                Model model;
                string error;
                if (load(entry.path, model, error, false))
                {
                    entry.locked = model.locked;
                    measure(entry, model);
                }
                else
                {
                    entry.locked = error;
                }
            }
            name_entry(entry);
            rate_density(entry);
            read_treated_state(entry);
        });
        if (!progress.cancel)
        {
            write_results(entries);
        }
        return entries;
    }

    void check(vector<Entry>& entries, Progress& progress)
    {
        // the biggest first, so one long file does not run alone at the end
        vector<size_t> work;
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (!entries[i].checked && !entries[i].treated && entries[i].locked.empty())
            {
                work.push_back(i);
            }
        }
        sort(work.begin(), work.end(), [&](const size_t a, const size_t b) { return entries[a].triangles > entries[b].triangles; });
        for_each_parallel(work.size(), progress, [&](const size_t index)
        {
            Entry& entry = entries[work[index]];
            Model model;
            string error;
            if (!load(entry.path, model, error))
            {
                entry.locked = error;
                return;
            }
            const Treatment treatment = treat(model, default_tolerance(entry.size), false, &progress.cancel);
            if (progress.cancel)
            {
                return;
            }
            entry.light_triangles = treatment.triangles;
            entry.light_vertices  = treatment.vertices;
            entry.moved_max       = treatment.moved_max;
            entry.bend_degrees    = treatment.bend_degrees;
            entry.tolerance       = treatment.tolerance;
            entry.checked         = true;
        });
        write_results(entries);
    }

    vector<TextureEntry> scan_textures(Progress& progress)
    {
        const vector<string> files = list_files([](const string& path)
        {
            const string extension = lower_extension(path);
            return extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".dds" || extension == ".tga" || extension == ".hdr" || extension == ".exr";
        });
        vector<TextureEntry> textures(files.size());
        vector<uint64_t> hashes(files.size());
        for_each_parallel(files.size(), progress, [&](const size_t index)
        {
            TextureEntry& texture = textures[index];
            texture.path          = files[index];
            error_code error;
            texture.bytes         = filesystem::file_size(texture.path, error);
            read_image_size(texture.path, texture.width, texture.height);
            texture.oversized     = max(texture.width, texture.height) > 4096;
            hashes[index]         = hash_file(texture.path);
        });
        map<pair<uint64_t, uint64_t>, size_t> first;
        for (size_t i = 0; i < textures.size(); i++)
        {
            const auto [found, added] = first.try_emplace({ textures[i].bytes, hashes[i] }, i);
            if (!added)
            {
                textures[i].duplicate_of = textures[found->second].path;
            }
        }
        sort(textures.begin(), textures.end(), [](const TextureEntry& a, const TextureEntry& b) { return a.bytes > b.bytes; });
        return textures;
    }

    bool load(const string& path, Model& model, string& error, const bool from_original)
    {
        model        = {};
        model.path   = path;
        model.source = path;
        Record record;
        if (from_original && read_valid_record(path, record))
        {
            model.source = original_path(path);
        }
        if (!filesystem::exists(model.source))
        {
            error = "the file does not exist";
            return false;
        }
        const string extension = lower_extension(path);
        try
        {
            if (extension == ".mesh")
            {
                return load_native(model.source, model, error);
            }
            if (extension == ".gltf" || extension == ".glb")
            {
                return gltf_file::load(model.source, model, error);
            }
        }
        catch (const exception& exception)
        {
            error = exception.what();
            return false;
        }
        error = "only .mesh, .gltf and .glb files can be treated";
        return false;
    }

    Treatment treat(const Model& model, const float tolerance, const bool parallel, const atomic<bool>* cancel)
    {
        Treatment treatment;
        treatment.tolerance = tolerance;
        treatment.parts.resize(model.parts.size());
        const float strength = tolerance / default_tolerance(model.Size());
        auto work = [&](const size_t index)
        {
            if (cancel && *cancel)
            {
                keep_as_is(model.parts[index], treatment.parts[index]);
                return;
            }
            if (model.locked.empty())
            {
                const Part& part         = model.parts[index];
                const float own_strength = part.shiny ? min(strength, 1.0f) : strength;
                treat_part(part, min(tolerance, default_tolerance(part.Size()) * own_strength), own_strength, treatment.parts[index], cancel);
            }
            else
            {
                keep_as_is(model.parts[index], treatment.parts[index]);
            }
        };
        if (parallel)
        {
            Progress progress;
            for_each_parallel(model.parts.size(), progress, work);
        }
        else
        {
            for (size_t i = 0; i < model.parts.size(); i++)
            {
                work(i);
            }
        }
        for (const TreatedPart& part : treatment.parts)
        {
            treatment.triangles   += part.indices.size() / 3;
            treatment.vertices    += part.vertex_source.size();
            treatment.moved_max    = max(treatment.moved_max, part.moved_max);
            treatment.bend_degrees = max(treatment.bend_degrees, part.bend_degrees);
        }
        return treatment;
    }

    bool save(const Model& model, const Treatment& treatment, string& error)
    {
        if (!model.locked.empty())
        {
            error = model.locked;
            return false;
        }
        if (treatment.parts.size() != model.parts.size())
        {
            error = "the treatment belongs to a different mesh";
            return false;
        }

        // the first original is the one that counts, a second treatment starts from it as well
        const vector<string> files = files_of(model.path);
        if (model.source == model.path && !copy_files(files, true, error))
        {
            return false;
        }

        uint64_t original_bytes = 0;
        for (const string& file : files)
        {
            error_code code;
            original_bytes += filesystem::file_size(original_path(file), code);
        }
        bool written = false;
        try
        {
            written = lower_extension(model.path) == ".mesh" ? save_native(model, treatment, error) : gltf_file::save(model, treatment, error);
        }
        catch (const exception& exception)
        {
            error = exception.what();
        }
        if (!written)
        {
            string restore_error;
            copy_files(files, false, restore_error);
            return false;
        }

        ofstream record(original_path(model.path) + ".txt", ios::trunc);
        record << "counts " << model.TriangleCount() << " " << model.VertexCount() << " " << original_bytes << "\n";
        for (const string& file : files)
        {
            record << "file " << hash_file(file) << " " << file << "\n";
        }
        return static_cast<bool>(record);
    }

    bool has_original(const string& path)
    {
        Record record;
        return read_valid_record(path, record);
    }

    bool restore(const string& path, string& error)
    {
        Record record;
        if (!read_record(path, record))
        {
            error = "no original was kept for this file";
            return false;
        }
        if (!read_valid_record(path, record))
        {
            error = "the file was changed since it was treated, so the kept original no longer belongs to it";
            return false;
        }
        vector<string> files;
        for (const auto& [file, hash] : record.results)
        {
            files.push_back(file);
        }
        if (!copy_files(files, false, error))
        {
            return false;
        }
        error_code code;
        for (const string& file : files)
        {
            filesystem::remove(original_path(file), code);
        }
        filesystem::remove(original_path(path) + ".txt", code);
        return true;
    }

    void refresh(Entry& entry)
    {
        const uint32_t uses = entry.uses;
        const string path   = entry.path;
        entry               = {};
        entry.path          = path;
        entry.uses          = uses;
        stamp(path, entry.bytes, entry.write_time);
        Model model;
        string error;
        if (load(path, model, error, false))
        {
            entry.locked = model.locked;
            measure(entry, model);
        }
        else
        {
            entry.locked = error;
        }
        name_entry(entry);
        rate_density(entry);
        read_treated_state(entry);
        if (!entry.treated && entry.locked.empty())
        {
            const Treatment treatment = treat(model, default_tolerance(entry.size), true);
            entry.light_triangles     = treatment.triangles;
            entry.light_vertices      = treatment.vertices;
            entry.moved_max           = treatment.moved_max;
            entry.bend_degrees        = treatment.bend_degrees;
            entry.tolerance           = treatment.tolerance;
            entry.checked             = true;
        }
    }
}
