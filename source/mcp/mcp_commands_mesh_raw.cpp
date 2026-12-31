/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==========================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "mcp_commands_components.h"
#include "../core/progress_tracker.h"
#include "../file_system/file_system.h"
#include "../geometry/mesh.h"
#include "../math/vector2.h"
#include "../resource/resource_cache.h"
#include "../world/components/render.h"
#include "../world/entity.h"
#include "../world/world.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
//=====================================

// meshes given as raw vertices and indices, and binding a mesh to an entity
namespace spartan::mcp_mesh_raw
{
    using namespace mcp_common;
    using namespace mcp_components;

    namespace
    {
        bool parse_index_array(const std::string& value, std::vector<uint32_t>& values, size_t max_count)
        {
            if (value.empty())
            {
                return false;
            }

            std::stringstream stream(value);
            std::string part;
            while (std::getline(stream, part, ','))
            {
                if (values.size() >= max_count || part.empty())
                {
                    return false;
                }
                if (
                    !std::all_of(
                        part.begin(),
                        part.end(),
                        [](unsigned char character)
                        {
                            return std::isdigit(character) != 0;
                        }
                    )
                )
                {
                    return false;
                }

                char* end = nullptr;
                const unsigned long long parsed = std::strtoull(part.c_str(), &end, 10);
                if (end == part.c_str() || *end != '\0' || parsed > UINT32_MAX)
                {
                    return false;
                }
                values.emplace_back(static_cast<uint32_t>(parsed));
            }

            return !values.empty();
        }

        std::optional<std::string> resolve_mcp_mesh_path(const McpRequest& request, std::string& error)
        {
            const std::optional<std::string> path_arg = get_argument(request, "path");
            const std::optional<std::string> name_arg = get_argument(request, "name");
            if ((!path_arg || path_arg->empty()) && (!name_arg || name_arg->empty()))
            {
                error = "missing path or name";
                return std::nullopt;
            }

            const std::filesystem::path meshes_directory =
                std::filesystem::path(World::GetGeneratedResourceDirectory()) / "meshes";
            std::filesystem::path requested =
                path_arg && !path_arg->empty()
                ? std::filesystem::path(*path_arg)
                : std::filesystem::path(*name_arg);

            std::filesystem::path resolved;
            if (path_is_within(requested, meshes_directory))
            {
                resolved = requested;
            }
            else
            {
                resolved = meshes_directory / requested.filename();
            }

            if (resolved.extension() != EXTENSION_MESH)
            {
                resolved += EXTENSION_MESH;
            }
            resolved = std::filesystem::absolute(resolved).lexically_normal();
            if (!path_is_within(resolved, meshes_directory))
            {
                error = "mesh path must be inside cache/mcp/blockout/meshes";
                return std::nullopt;
            }

            return FileSystem::GetRelativePath(resolved.generic_string());
        }

        math::Vector3 fallback_tangent(const math::Vector3& normal)
        {
            const math::Vector3 reference =
                std::abs(normal.y) < 0.999f
                ? math::Vector3(0.0f, 1.0f, 0.0f)
                : math::Vector3(1.0f, 0.0f, 0.0f);
            return math::Vector3::Cross(reference, normal).Normalized();
        }

        std::string command_mesh_raw_create(const McpRequest& request)
        {
            constexpr size_t max_vertex_count = 200000;
            constexpr size_t max_index_count  = 300000;
            constexpr size_t max_payload_size = 16 * 1024 * 1024;

            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("raw mesh creation requires edit mode");
            }

            std::string path_error;
            const std::optional<std::string> path = resolve_mcp_mesh_path(request, path_error);
            if (!path)
            {
                return json_error(path_error);
            }

            const std::optional<std::string> positions_arg = get_argument(request, "positions");
            const std::optional<std::string> indices_arg = get_argument(request, "indices");
            if (!positions_arg || !indices_arg)
            {
                return json_error("positions and indices are required");
            }

            size_t payload_size = positions_arg->size() + indices_arg->size();
            const std::optional<std::string> normals_arg = get_argument(request, "normals");
            const std::optional<std::string> uv0_arg = get_argument(request, "uv0");
            const std::optional<std::string> colors_arg = get_argument(request, "colors");
            if (normals_arg)
            {
                payload_size += normals_arg->size();
            }
            if (uv0_arg)
            {
                payload_size += uv0_arg->size();
            }
            if (colors_arg)
            {
                return json_error("colors are not supported by RHI_Vertex_PosTexNorTan");
            }
            if (payload_size > max_payload_size)
            {
                return json_error("raw mesh payload exceeds 16 MiB");
            }

            std::vector<float> position_values;
            std::vector<uint32_t> indices;
            if (
                !parse_float_array(*positions_arg, position_values, max_vertex_count * 3) ||
                position_values.size() < 9 ||
                position_values.size() % 3 != 0
            )
            {
                return json_error("positions must be finite comma-separated triples with 3 to 200000 vertices");
            }
            if (
                !parse_index_array(*indices_arg, indices, max_index_count) ||
                indices.size() < 3 ||
                indices.size() % 3 != 0
            )
            {
                return json_error(
                    "indices must be comma-separated unsigned triangle indices with at most 300000 values"
                );
            }

            const size_t vertex_count = position_values.size() / 3;
            std::vector<float> normal_values;
            if (
                normals_arg &&
                (
                    !parse_float_array(*normals_arg, normal_values, max_vertex_count * 3) ||
                    normal_values.size() != vertex_count * 3
                )
            )
            {
                return json_error("normals must contain one finite triple per vertex");
            }

            std::vector<float> uv_values;
            if (
                uv0_arg &&
                (!parse_float_array(*uv0_arg, uv_values, max_vertex_count * 2) || uv_values.size() != vertex_count * 2)
            )
            {
                return json_error("uv0 must contain one finite pair per vertex");
            }

            std::vector<math::Vector3> positions(vertex_count);
            std::vector<math::Vector3> normals(vertex_count, math::Vector3::Zero);
            std::vector<math::Vector3> tangents(vertex_count, math::Vector3::Zero);
            std::vector<math::Vector2> uv0(vertex_count, math::Vector2::Zero);
            for (size_t i = 0; i < vertex_count; i++)
            {
                positions[i] = math::Vector3(
                    position_values[i * 3],
                    position_values[i * 3 + 1],
                    position_values[i * 3 + 2]
                );
                if (normals_arg)
                {
                    normals[i] = math::Vector3(
                        normal_values[i * 3],
                        normal_values[i * 3 + 1],
                        normal_values[i * 3 + 2]
                    );
                    if (normals[i].LengthSquared() <= 0.000000000001f)
                    {
                        return json_error("normals cannot contain zero-length vectors");
                    }
                    normals[i].Normalize();
                }
                if (uv0_arg)
                {
                    uv0[i] = math::Vector2(uv_values[i * 2], uv_values[i * 2 + 1]);
                }
            }

            for (size_t i = 0; i < indices.size(); i += 3)
            {
                const uint32_t index_a = indices[i];
                const uint32_t index_b = indices[i + 1];
                const uint32_t index_c = indices[i + 2];
                if (index_a >= vertex_count || index_b >= vertex_count || index_c >= vertex_count)
                {
                    return json_error("an index is outside the vertex range");
                }
                if (index_a == index_b || index_b == index_c || index_c == index_a)
                {
                    return json_error("indices contain a degenerate triangle");
                }

                const math::Vector3 edge_a = positions[index_b] - positions[index_a];
                const math::Vector3 edge_b = positions[index_c] - positions[index_a];
                const math::Vector3 face_normal = math::Vector3::Cross(edge_a, edge_b);
                // small on purpose: the bevel of a bolt or a piano key has triangles far under a square millimetre
                if (face_normal.LengthSquared() <= 0.0000000000000000001f)
                {
                    return json_error("positions contain a zero-area triangle");
                }
                if (!normals_arg)
                {
                    normals[index_a] += face_normal;
                    normals[index_b] += face_normal;
                    normals[index_c] += face_normal;
                }

                if (uv0_arg)
                {
                    const math::Vector2 delta_a = uv0[index_b] - uv0[index_a];
                    const math::Vector2 delta_b = uv0[index_c] - uv0[index_a];
                    const float determinant =
                        delta_a.x * delta_b.y -
                        delta_a.y * delta_b.x;
                    if (std::abs(determinant) > 0.0000000000001f)
                    {
                        const math::Vector3 tangent = (edge_a * delta_b.y - edge_b * delta_a.y) / determinant;
                        tangents[index_a] += tangent;
                        tangents[index_b] += tangent;
                        tangents[index_c] += tangent;
                    }
                }
            }

            std::vector<RHI_Vertex_PosTexNorTan> vertices;
            vertices.reserve(vertex_count);
            for (size_t i = 0; i < vertex_count; i++)
            {
                if (!normals_arg)
                {
                    if (normals[i].LengthSquared() <= 0.000000000001f)
                    {
                        return json_error("a vertex has no valid triangle normal");
                    }
                    normals[i].Normalize();
                }

                tangents[i] -=
                    normals[i] *
                    math::Vector3::Dot(normals[i], tangents[i]);
                if (tangents[i].LengthSquared() <= 0.000000000001f)
                {
                    tangents[i] = fallback_tangent(normals[i]);
                }
                else
                {
                    tangents[i].Normalize();
                }

                vertices.emplace_back(positions[i], uv0[i], normals[i], tangents[i]);
            }

            if (ResourceCache::GetByPath<Mesh>(*path) || FileSystem::IsFile(*path))
            {
                return json_error("mesh path already exists");
            }

            const std::filesystem::path file_path(*path);
            if (file_path.has_parent_path())
            {
                std::filesystem::create_directories(file_path.parent_path());
            }

            std::shared_ptr<Mesh> mesh = std::make_shared<Mesh>();
            mesh->SetResourceFilePath(*path);
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
            mesh->AddGeometry(vertices, indices);
            mesh->SaveToFile(*path);
            if (!FileSystem::IsFile(*path))
            {
                return json_error("failed to save raw mesh");
            }

            std::shared_ptr<Mesh> cached = ResourceCache::Cache(mesh);
            if (!cached)
            {
                return json_error("failed to cache raw mesh");
            }
            cached->CreateGpuBuffers();

            std::string json = "{\"ok\":true";
            json += ",\"path\":" + json_string(*path);
            json += ",\"vertex_count\":" + std::to_string(vertex_count);
            json += ",\"index_count\":" + std::to_string(indices.size());
            json += ",\"generated_normals\":" + json_bool(!normals_arg);
            json += ",\"generated_tangents\":true";
            json += ",\"channels\":[\"positions\",\"indices\",\"normals\",\"uv0\",\"tangents\"]";
            json += ",\"resource\":" + resource_to_json(cached.get());
            json += "}";
            return json;
        }

        std::string command_mesh_raw_get(const McpRequest& request)
        {
            constexpr uint32_t max_output_vertices = 25000;
            constexpr uint32_t max_output_indices  = 75000;

            std::string path_error;
            const std::optional<std::string> path = resolve_mcp_mesh_path(request, path_error);
            if (!path)
            {
                return json_error(path_error);
            }

            std::shared_ptr<Mesh> mesh = ResourceCache::GetByPath<Mesh>(*path);
            if (!mesh && FileSystem::IsFile(*path))
            {
                mesh = ResourceCache::Load<Mesh>(*path);
            }
            if (!mesh)
            {
                return json_error("mesh was not found in the active world's mcp resource library");
            }

            uint32_t sub_mesh_index = 0;
            if (const std::optional<std::string> value = get_argument(request, "sub_mesh"))
            {
                if (!parse_uint32(*value, sub_mesh_index))
                {
                    return json_error("invalid sub_mesh");
                }
            }
            if (sub_mesh_index >= mesh->GetSubMeshCount())
            {
                return json_error("sub_mesh is outside the mesh range");
            }

            uint32_t vertex_limit = max_output_vertices;
            uint32_t index_limit  = max_output_indices;
            if (const std::optional<std::string> value = get_argument(request, "max_vertices"))
            {
                if (!parse_uint32(*value, vertex_limit) || vertex_limit == 0 || vertex_limit > max_output_vertices)
                {
                    return json_error("max_vertices must be between 1 and 25000");
                }
            }
            if (const std::optional<std::string> value = get_argument(request, "max_indices"))
            {
                if (!parse_uint32(*value, index_limit) || index_limit == 0 || index_limit > max_output_indices)
                {
                    return json_error("max_indices must be between 1 and 75000");
                }
            }

            std::vector<RHI_Vertex_PosTexNorTan> vertices;
            std::vector<uint32_t> indices;
            mesh->GetGeometry(sub_mesh_index, &indices, &vertices);
            if (vertices.size() > vertex_limit || indices.size() > index_limit)
            {
                std::string error =
                    "mesh output exceeds requested limits, vertex_count=" +
                    std::to_string(vertices.size()) +
                    ", index_count=" +
                    std::to_string(indices.size()) +
                    ", max_vertices=" + std::to_string(vertex_limit) + ", max_indices=" + std::to_string(index_limit);
                return json_error(error);
            }

            std::ostringstream json;
            json << std::setprecision(std::numeric_limits<float>::max_digits10);
            json << "{\"ok\":true,\"path\":"
                 << json_string(*path)
                 << ",\"sub_mesh\":" << sub_mesh_index
                 << ",\"vertex_count\":" << vertices.size()
                 << ",\"index_count\":" << indices.size()
                 << ",\"truncated\":false";

            json << ",\"positions\":[";
            for (size_t i = 0; i < vertices.size(); i++)
            {
                if (i != 0)
                {
                    json << ",";
                }
                const math::Vector3 value = vertices[i].get_position();
                json << value.x << "," << value.y << "," << value.z;
            }
            json << "],\"indices\":[";
            for (size_t i = 0; i < indices.size(); i++)
            {
                if (i != 0)
                {
                    json << ",";
                }
                json << indices[i];
            }
            json << "],\"normals\":[";
            for (size_t i = 0; i < vertices.size(); i++)
            {
                if (i != 0)
                {
                    json << ",";
                }
                const math::Vector3 value = vertices[i].get_normal();
                json << value.x << "," << value.y << "," << value.z;
            }
            json << "],\"uv0\":[";
            for (size_t i = 0; i < vertices.size(); i++)
            {
                if (i != 0)
                {
                    json << ",";
                }
                const math::Vector2 value = vertices[i].get_uv();
                json << value.x << "," << value.y;
            }
            json << "],\"tangents\":[";
            for (size_t i = 0; i < vertices.size(); i++)
            {
                if (i != 0)
                {
                    json << ",";
                }
                const math::Vector3 value = vertices[i].get_tangent();
                json << value.x << "," << value.y << "," << value.z;
            }
            json << "],\"unsupported_channels\":[\"colors\"]}";
            return json.str();
        }

        std::string command_render_set_mesh(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("mesh assignment requires edit mode");
            }

            std::string error;
            Entity* entity = get_entity_from_request(request, error);
            if (entity == nullptr)
            {
                return json_error(error);
            }

            const std::optional<std::string> mesh_arg = get_argument(request, "mesh");
            if (!mesh_arg || mesh_arg->empty())
            {
                return json_error("missing mesh");
            }

            std::shared_ptr<IResource> resource = get_resource_shared_by_name_or_path(*mesh_arg, ResourceType::Mesh);
            if (!resource && FileSystem::IsFile(*mesh_arg))
            {
                resource = ResourceCache::Load<Mesh>(*mesh_arg);
            }
            if (!resource)
            {
                return json_error("mesh not found by cached name, cached path, or file path");
            }

            const std::shared_ptr<Mesh> mesh = std::static_pointer_cast<Mesh>(resource);
            uint32_t sub_mesh_index = 0;
            if (const std::optional<std::string> sub_mesh_arg = get_argument(request, "sub_mesh_index"))
            {
                if (!parse_uint32(*sub_mesh_arg, sub_mesh_index) || sub_mesh_index >= mesh->GetSubMeshCount())
                {
                    return json_error("invalid sub_mesh_index");
                }
            }

            Render* render = entity->GetComponent<Render>();
            if (render == nullptr)
            {
                render = entity->AddComponent<Render>();
            }
            if (render == nullptr)
            {
                return json_error("failed to add render component");
            }

            render->SetMesh(mesh.get(), sub_mesh_index);
            if (render->GetMaterial() == nullptr)
            {
                render->SetDefaultMaterial();
            }

            if (const std::optional<std::string> material = get_argument(request, "material"))
            {
                std::string material_error;
                if (!assign_render_material(render, *material, material_error))
                {
                    return json_error(material_error);
                }
            }

            std::string json = "{\"ok\":true";
            json += ",\"entity\":" + entity_to_json_compact(entity);
            json += ",\"mesh\":" + resource_to_json(mesh.get());
            json += ",\"sub_mesh_index\":" + std::to_string(sub_mesh_index);
            json += "}";
            return json;
        }
    }

    void Register()
    {
        RegisterMcpCommand("mesh_raw_create", command_mesh_raw_create);
        RegisterMcpCommand("mesh_raw_get", command_mesh_raw_get);
        RegisterMcpCommand("render_set_mesh", command_render_set_mesh);
    }
}
