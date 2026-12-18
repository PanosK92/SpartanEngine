/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include <set>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <unordered_set>
#include <vector>
#include "model_importer.h"
#include "../../core/engine.h"
#include "../../core/progress_tracker.h"
#include "../../core/thread_pool.h"
#include "../../rhi/texture.h"
#include "../../geometry/mesh.h"
#include "../../geometry/generated_cache.h"
#include "../../geometry/geometry_processing.h"
#include "../../rendering/materials/material.h"
#include "../../animation/animation.h"
#include "../../animation/skeleton.h"
#include "../../animation/animation_clip.h"
#include "../../animation/skeletal_mesh_binding.h"
#include "../../world/world.h"
#include "../../world/entity.h"
#include "../../world/components/light.h"
#include "../resource_cache.h"
SP_WARNINGS_OFF
#include "meshoptimizer/meshoptimizer.h"
#include "assimp/scene.h"
#include "assimp/material.h"
#include "assimp/GltfMaterial.h"
#include "assimp/ProgressHandler.hpp"
#include "assimp/version.h"
#include "assimp/Importer.hpp"
#include "assimp/postprocess.h"
#include "assimp/anim.h"
SP_WARNINGS_ON
//=======================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
using namespace Assimp;
//============================

namespace spartan
{
    struct MeshJob
    {
        aiMesh*  assimp_mesh    = nullptr;
        vector<Entity*> entities;
        // deterministic sub-mesh slot, assigned sequentially during ParseNode so the parallel ParseMesh stage cannot race on it
        uint32_t sub_mesh_index = 0;
        SkeletalMeshSection skin;
    };

    struct TextureFileCache
    {
        bool indexed = false;
        unordered_map<string, string> files;
        unordered_map<string, string> resolved_paths;
    };

    struct ImportContext
    {
        ProgressTask progress;
        string file_path;
        string model_name;
        string model_directory;
        Mesh* mesh           = nullptr;
        const aiScene* scene = nullptr;
        unordered_map<string, uint32_t> bone_name_to_index;
        TextureFileCache directory_files;
        unordered_map<uint32_t, shared_ptr<Material>> materials;
        std::vector<MeshJob> mesh_jobs;
        unordered_map<const aiMesh*, uint32_t> mesh_to_job;
    };

    namespace
    {
        Matrix to_matrix(const aiMatrix4x4& transform)
        {
            return Matrix
            (
                transform.a1, transform.b1, transform.c1, transform.d1,
                transform.a2, transform.b2, transform.c2, transform.d2,
                transform.a3, transform.b3, transform.c3, transform.d3,
                transform.a4, transform.b4, transform.c4, transform.d4
            );
        }

        Color to_color(const aiColor4D& ai_color)
        {
            return Color(ai_color.r, ai_color.g, ai_color.b, ai_color.a);
        }

        Color to_color(const aiColor3D& ai_color)
        {
            return Color(ai_color.r, ai_color.g, ai_color.b, 1.0f);
        }

        Vector3 to_vector3(const aiVector3D& ai_vector)
        {
            return Vector3(ai_vector.x, ai_vector.y, ai_vector.z);
        }

        Quaternion to_quaternion(const aiQuaternion& ai_quaternion)
        {
            return Quaternion(ai_quaternion.x, ai_quaternion.y, ai_quaternion.z, ai_quaternion.w);
        }

        void set_entity_transform(const aiNode* node, Entity* entity)
        {
            const Matrix matrix_engine = to_matrix(node->mTransformation);
            entity->SetPositionLocal(matrix_engine.GetTranslation());
            entity->SetRotationLocal(matrix_engine.GetRotation());
            entity->SetScaleLocal(matrix_engine.GetScale());
        }

        // Inspect authored nodes before combining meshes erases the child names.
        // Sum material primitives on the same node, but never charge a parent for its descendants.
        void warn_dense_nodes(const ImportContext& ctx)
        {
            constexpr uint64_t small_part_triangles = 25000;
            constexpr uint64_t large_part_triangles = 250000;
            constexpr float small_part_metres = 1.0f;
            std::set<vector<unsigned int>> warned;

            auto visit = [&](auto&& self, const aiNode* node, const aiMatrix4x4& parent) -> void
            {
                const aiMatrix4x4 world = parent * node->mTransformation;
                uint64_t triangles = 0;
                for (uint32_t i = 0; i < node->mNumMeshes; ++i)
                {
                    const aiMesh* mesh = ctx.scene->mMeshes[node->mMeshes[i]];
                    if (mesh->mPrimitiveTypes & aiPrimitiveType_TRIANGLE)
                        triangles += mesh->mNumFaces; // triangulated and sorted by primitive type
                }
                if (triangles >= small_part_triangles)
                {
                    vector<unsigned int> parts(node->mMeshes, node->mMeshes + node->mNumMeshes);
                    sort(parts.begin(), parts.end());
                    if (!warned.count(parts))
                    {
                        BoundingBox bounds;
                        for (const unsigned int part : parts)
                        {
                            const aiMesh* mesh = ctx.scene->mMeshes[part];
                            if (!(mesh->mPrimitiveTypes & aiPrimitiveType_TRIANGLE)) continue;
                            for (uint32_t v = 0; v < mesh->mNumVertices; ++v)
                            {
                                const Vector3 point = to_vector3(world * mesh->mVertices[v]);
                                bounds.Merge(BoundingBox(point, point));
                            }
                        }
                        const Vector3 size = bounds.GetSize();
                        const float span = max({size.x, size.y, size.z});
                        if (triangles >= large_part_triangles || span <= small_part_metres)
                        {
                            const char* name = node->mName.length ? node->mName.C_Str() : ctx.scene->mMeshes[parts.front()]->mName.C_Str();
                            SP_LOG_WARNING("Dense mesh in '%s': '%s' (mesh %u) has %llu source triangles across %.2f m. Consider simplifying this part.",
                                ctx.file_path.c_str(), name, parts.front(), static_cast<unsigned long long>(triangles), span);
                            warned.insert(move(parts));
                        }
                    }
                }
                for (uint32_t i = 0; i < node->mNumChildren; ++i)
                    self(self, node->mChildren[i], world);
            };
            visit(visit, ctx.scene->mRootNode, aiMatrix4x4());
        }

        class AssimpProgress : public ProgressHandler
        {
        public:
            explicit AssimpProgress(ProgressTask task) : m_task(move(task)) {}
            bool Update(float) override { return true; }
            void UpdateFileRead(int, int) override {}
            void UpdatePostProcess(int current_step, int number_of_steps) override
            {
                if (current_step == 0) m_task.SetStep("Preparing geometry");
                if (number_of_steps > 0)
                    m_task.SetFraction(static_cast<float>(current_step) / static_cast<float>(number_of_steps));
            }
        private:
            ProgressTask m_task;
        };

        string normalize_for_lookup(string path)
        {
            for (char& c : path)
            {
                if (c == '\\')
                {
                    c = '/';
                }
                else if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return path;
        }

        string normalize_stem(const string& name)
        {
            string out;
            out.reserve(name.size());
            for (unsigned char c : name)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<unsigned char>(c - 'A' + 'a');
                }
                if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
                {
                    out += static_cast<char>(c);
                }
            }
            return out;
        }

        bool stems_compatible(const string& wanted, const string& found)
        {
            if (wanted.empty() || found.empty())
            {
                return false;
            }
            if (found == wanted)
            {
                return true;
            }
            if (found.size() > wanted.size() && found.compare(0, wanted.size(), wanted) == 0)
            {
                return all_of(found.begin() + static_cast<ptrdiff_t>(wanted.size()), found.end(), [](char c)
                {
                    return c >= '0' && c <= '9';
                });
            }
            return false;
        }

        void build_directory_file_cache(const string& root, TextureFileCache& cache)
        {
            if (cache.indexed) return;
            cache.indexed = true;
            try
            {
                for (auto& entry : std::filesystem::recursive_directory_iterator(
                    root.empty() ? "." : root, filesystem::directory_options::skip_permission_denied))
                {
                    if (entry.is_regular_file() && FileSystem::IsSupportedImageFile(entry.path().string()))
                    {
                        string p = entry.path().string();
                        const string key = normalize_for_lookup(p);
                        cache.files.emplace(key, std::move(p));
                    }
                }
            }
            catch (...)
            {
                // directory missing or unreadable, fall back to FileSystem::Exists probes
            }
        }

        string resolve_texture_path_uncached(const string& original_path, const string& model_directory, TextureFileCache& directory_files)
        {
            auto probe = [&](const string& candidate) -> string
            {
                // try the directory cache first for o(1) hits on textures that live under model_directory
                if (!directory_files.files.empty())
                {
                    auto it = directory_files.files.find(normalize_for_lookup(candidate));
                    if (it != directory_files.files.end())
                    {
                        return it->second;
                    }
                }

                // fall back to a real filesystem check so we still resolve absolute paths and ../ traversals
                // that escape the cached subtree (some assets bake absolute paths or reference shared texture folders)
                return FileSystem::Exists(candidate) ? candidate : "";
            };

            // try the original path first (relative to model)
            string portable_path = original_path;
            replace(portable_path.begin(), portable_path.end(), '\\', '/');
            const filesystem::path source_path(portable_path);
            const string full_path = (source_path.is_absolute() ? source_path : filesystem::path(model_directory) / source_path).lexically_normal().string();
            if (string hit = probe(full_path); !hit.empty())
            {
                return hit;
            }

            // Only scan subdirectories when a reference cannot be resolved directly.
            build_directory_file_cache(model_directory, directory_files);
            if (string hit = probe(full_path); !hit.empty()) return hit;

            // get base path without extension
            const string base_path = FileSystem::GetFilePathWithoutExtension(full_path);
            const string file_name_no_ext = FileSystem::GetFileNameWithoutExtensionFromFilePath(original_path);

            // common texture formats ordered by likelihood (case insensitive lookup handles .PNG/.JPG etc)
            static const array<const char*, 6> extensions = {
                ".png", ".jpg", ".jpeg", ".tga", ".bmp", ".dds"
            };

            // try with different extensions
            for (const char* ext : extensions)
            {
                if (string hit = probe(base_path + ext); !hit.empty())
                {
                    return hit;
                }
            }

            // try in model directory (common for absolute paths baked by artists)
            for (const char* ext : extensions)
            {
                if (string hit = probe(model_directory + file_name_no_ext + ext); !hit.empty())
                {
                    return hit;
                }
            }

            // spaces vs underscores, and a copy suffix, the fbx path is the same file
            string underscored = file_name_no_ext;
            replace(underscored.begin(), underscored.end(), ' ', '_');
            if (underscored != file_name_no_ext)
            {
                for (const char* ext : extensions)
                {
                    if (string hit = probe(model_directory + underscored + ext); !hit.empty())
                    {
                        return hit;
                    }
                }
            }

            const string wanted = normalize_stem(file_name_no_ext);
            if (wanted.empty())
            {
                return "";
            }

            string best;
            size_t best_size = numeric_limits<size_t>::max();
            for (const auto& entry : directory_files.files)
            {
                if (!FileSystem::IsSupportedImageFile(entry.second))
                {
                    continue;
                }

                const string found = normalize_stem(FileSystem::GetFileNameWithoutExtensionFromFilePath(entry.second));
                if (!stems_compatible(wanted, found))
                {
                    continue;
                }

                if (found.size() < best_size || (found.size() == best_size && entry.second < best))
                {
                    best      = entry.second;
                    best_size = found.size();
                }
            }

            return best;
        }

        string resolve_texture_path(const string& original_path, const string& model_directory, TextureFileCache& cache)
        {
            auto it = cache.resolved_paths.find(original_path);
            if (it != cache.resolved_paths.end()) return it->second;
            string resolved = resolve_texture_path_uncached(original_path, model_directory, cache);
            cache.resolved_paths.emplace(original_path, resolved); // Cache misses as well.
            return resolved;
        }

        bool has_any_texture(const shared_ptr<Material>& material)
        {
            for (uint32_t type = 0; type < static_cast<uint32_t>(MaterialTextureType::Max); type++)
            {
                if (material->HasTextureOfType(static_cast<MaterialTextureType>(type)))
                {
                    return true;
                }
            }

            return false;
        }

        string material_short_name(const string& material_name, const string& model_directory)
        {
            string folder = model_directory;
            while (!folder.empty() && (folder.back() == '/' || folder.back() == '\\'))
            {
                folder.pop_back();
            }
            folder = FileSystem::GetFileNameFromFilePath(folder);
            if (folder.empty())
            {
                return material_name;
            }

            const string prefix = folder + "_";
            if (material_name.size() > prefix.size() &&
                material_name.compare(0, prefix.size(), prefix) == 0)
            {
                return material_name.substr(prefix.size());
            }

            return material_name;
        }

        string strip_trailing_digits(const string& stem)
        {
            size_t end = stem.size();
            while (end > 0 && stem[end - 1] >= '0' && stem[end - 1] <= '9')
            {
                end--;
            }

            return (end == 0) ? stem : stem.substr(0, end);
        }

        bool stem_matches_material(const string& material_stem, const string& file_stem)
        {
            if (material_stem.size() < 3 || file_stem.empty())
            {
                return false;
            }
            if (file_stem == material_stem)
            {
                return true;
            }

            return file_stem.size() > material_stem.size() &&
                   file_stem.compare(0, material_stem.size(), material_stem) == 0;
        }

        bool has_authored_color(const shared_ptr<Material>& material)
        {
            const float r = material->GetProperty(MaterialProperty::ColorR);
            const float g = material->GetProperty(MaterialProperty::ColorG);
            const float b = material->GetProperty(MaterialProperty::ColorB);
            const float a = material->GetProperty(MaterialProperty::ColorA);
            const bool near_white =
                fabs(r - 1.0f) < 0.02f &&
                fabs(g - 1.0f) < 0.02f &&
                fabs(b - 1.0f) < 0.02f;

            return !near_white || a < 0.99f;
        }

        void bind_resolved_texture(
            const shared_ptr<Material>& material,
            const MaterialTextureType type,
            const string& path
        )
        {
            if (path.empty() || material->HasTextureOfType(type))
            {
                return;
            }

            if (shared_ptr<RHI_Texture> texture = ResourceCache::GetByPath<RHI_Texture>(path))
            {
                material->SetTexture(type, texture);
            }
            else
            {
                material->SetTexture(type, path);
            }
        }

        void append_adopted(string& adopted, const string& path)
        {
            if (path.empty())
            {
                return;
            }
            if (!adopted.empty())
            {
                adopted += ", ";
            }
            adopted += FileSystem::GetFileNameFromFilePath(path);
        }

        void infer_untextured_surface(const shared_ptr<Material>& material, const string& name_lower)
        {
            auto contains = [&](const char* token) -> bool
            {
                return name_lower.find(token) != string::npos;
            };

            if (contains("glass"))
            {
                material->SetProperty(MaterialProperty::Metalness, 0.0f);
                material->SetProperty(MaterialProperty::Roughness, 0.02f);
                material->SetProperty(MaterialProperty::Clearcoat, 1.0f);
                material->SetProperty(MaterialProperty::Clearcoat_Roughness, 0.04f);
                material->SetProperty(
                    MaterialProperty::Ior,
                    Material::EnumToIor(MaterialIor::Glass)
                );
                if (material->GetProperty(MaterialProperty::ColorA) >= 0.99f)
                {
                    material->SetProperty(MaterialProperty::ColorA, 0.5f);
                }
                return;
            }

            if (contains("chrome") || contains("chrom") || contains("rim") || contains("mirror"))
            {
                material->SetProperty(MaterialProperty::Metalness, 1.0f);
                material->SetProperty(MaterialProperty::Roughness, 0.08f);
                return;
            }

            if (contains("red_light") ||
                contains("tail_light") ||
                contains("run_light") ||
                (contains("break") && contains("light")) ||
                ((contains("rear") || contains("tail")) && contains("headlight")))
            {
                material->SetProperty(MaterialProperty::Roughness, 0.2f);
                material->SetProperty(MaterialProperty::EmissiveFromAlbedo, 0.02f);
                return;
            }

            if (contains("headlight") || contains("head_light"))
            {
                material->SetProperty(MaterialProperty::Roughness, 0.15f);
                material->SetProperty(MaterialProperty::EmissiveFromAlbedo, 1.0f);
                return;
            }

            if (contains("tread") ||
                contains("tire") ||
                contains("tyre") ||
                contains("viper") ||
                contains("wiper"))
            {
                material->SetProperty(MaterialProperty::Metalness, 0.0f);
                material->SetProperty(MaterialProperty::Roughness, 0.9f);
                return;
            }

            if (contains("disk") || contains("disc"))
            {
                material->SetProperty(MaterialProperty::Metalness, 1.0f);
                material->SetProperty(MaterialProperty::Roughness, 0.36f);
                return;
            }

            if ((contains("body") || contains("paint")) && !contains("interior"))
            {
                material->SetProperty(MaterialProperty::Metalness, 0.0f);
                material->SetProperty(MaterialProperty::Roughness, 0.25f);
                material->SetProperty(MaterialProperty::Clearcoat, 1.0f);
                material->SetProperty(MaterialProperty::Clearcoat_Roughness, 0.04f);
                return;
            }

            if (contains("nut") || contains("bolt") || contains("screw"))
            {
                material->SetProperty(MaterialProperty::Metalness, 1.0f);
                material->SetProperty(MaterialProperty::Roughness, 0.4f);
                return;
            }

            if (contains("leather") ||
                contains("seat") ||
                contains("seet") ||
                contains("interior"))
            {
                material->SetProperty(MaterialProperty::Roughness, 0.7f);
                material->SetProperty(MaterialProperty::Sheen, 0.2f);
                return;
            }

            if (contains("carbon"))
            {
                material->SetProperty(MaterialProperty::Roughness, 0.38f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.65f);
                material->SetProperty(MaterialProperty::Clearcoat_Roughness, 0.18f);
                return;
            }

            if (contains("black") || contains("plastic"))
            {
                material->SetProperty(MaterialProperty::Roughness, 0.5f);
                return;
            }

            if (contains("metal") || contains("iron") || contains("radiator"))
            {
                material->SetProperty(MaterialProperty::Metalness, 1.0f);
                material->SetProperty(MaterialProperty::Roughness, 0.3f);
                return;
            }

            if (contains("ceramic"))
            {
                material->SetProperty(MaterialProperty::Roughness, 0.3f);
                return;
            }

            if (contains("tile"))
            {
                material->SetProperty(MaterialProperty::Roughness, 0.4f);
                return;
            }

            if (contains("plaster"))
            {
                material->SetProperty(MaterialProperty::Roughness, 0.65f);
                return;
            }

            if (has_authored_color(material) &&
                material->GetProperty(MaterialProperty::Roughness) >= 0.99f)
            {
                material->SetProperty(MaterialProperty::Roughness, 0.45f);
            }
        }

        // the file is already on this material, the slot is unknown when assimp reports UNKNOWN
        MaterialTextureType slot_from_texture_name(const string& path)
        {
            string stem = FileSystem::GetFileNameWithoutExtensionFromFilePath(path);
            transform(stem.begin(), stem.end(), stem.begin(), ::tolower);

            if (stem.find("opacity") != string::npos || stem.find("alpha") != string::npos)
            {
                return MaterialTextureType::AlphaMask;
            }
            if (stem.find("normal") != string::npos)
            {
                return MaterialTextureType::Normal;
            }
            if (stem.find("rough") != string::npos)
            {
                return MaterialTextureType::Roughness;
            }
            if (stem.find("metal") != string::npos)
            {
                return MaterialTextureType::Metalness;
            }
            if (stem.find("occlusion") != string::npos)
            {
                return MaterialTextureType::Occlusion;
            }
            if (stem.find("height") != string::npos || stem.find("displac") != string::npos)
            {
                return MaterialTextureType::Height;
            }
            if (stem.find("emiss") != string::npos)
            {
                return MaterialTextureType::Emission;
            }

            return MaterialTextureType::Color;
        }

        MaterialTextureType slot_from_assimp(aiTextureType type, const string& path, bool typed_slots)
        {
            // fbx often stores an opacity map as a second diffuse, the filename is the source of truth
            const MaterialTextureType from_name = slot_from_texture_name(path);
            // glTF has explicit texture roles. A packed base colour may be named
            // "diff-alpha", but its RGBA data still belongs in the colour slot.
            if (!typed_slots && from_name != MaterialTextureType::Color)
            {
                return from_name;
            }

            switch (type)
            {
                case aiTextureType_DIFFUSE:
                case aiTextureType_BASE_COLOR:
                case aiTextureType_MAYA_BASE:
                    return MaterialTextureType::Color;
                case aiTextureType_NORMALS:
                case aiTextureType_NORMAL_CAMERA:
                    return MaterialTextureType::Normal;
                case aiTextureType_HEIGHT:
                case aiTextureType_DISPLACEMENT:
                    return MaterialTextureType::Height;
                case aiTextureType_OPACITY:
                case aiTextureType_TRANSMISSION:
                    return MaterialTextureType::AlphaMask;
                case aiTextureType_DIFFUSE_ROUGHNESS:
                case aiTextureType_MAYA_SPECULAR_ROUGHNESS:
                case aiTextureType_SHININESS:
                    return MaterialTextureType::Roughness;
                case aiTextureType_METALNESS:
                    return MaterialTextureType::Metalness;
                case aiTextureType_AMBIENT_OCCLUSION:
                case aiTextureType_LIGHTMAP:
                    return MaterialTextureType::Occlusion;
                case aiTextureType_EMISSIVE:
                case aiTextureType_EMISSION_COLOR:
                    return MaterialTextureType::Emission;
                default:
                    return slot_from_texture_name(path);
            }
        }

        void bind_assimp_textures(
            const string& model_directory,
            TextureFileCache& directory_files,
            const shared_ptr<Material>& material,
            const aiMaterial* material_assimp,
            bool typed_slots
        )
        {
            for (int type = static_cast<int>(aiTextureType_NONE) + 1; type <= AI_TEXTURE_TYPE_MAX; type++)
            {
                const aiTextureType assimp_type = static_cast<aiTextureType>(type);
                // gltf only has these roles, assimp repeats the packed metallic roughness map and the extension
                // maps under other types, guessing a slot from their file names binds them as color
                const bool is_gltf_role =
                    assimp_type == aiTextureType_BASE_COLOR        ||
                    assimp_type == aiTextureType_DIFFUSE           ||
                    assimp_type == aiTextureType_NORMALS           ||
                    assimp_type == aiTextureType_METALNESS         ||
                    assimp_type == aiTextureType_DIFFUSE_ROUGHNESS ||
                    assimp_type == aiTextureType_AMBIENT_OCCLUSION ||
                    assimp_type == aiTextureType_LIGHTMAP          ||
                    assimp_type == aiTextureType_EMISSIVE;
                if (typed_slots && !is_gltf_role)
                {
                    continue;
                }
                const uint32_t count            = material_assimp->GetTextureCount(assimp_type);
                for (uint32_t i = 0; i < count; i++)
                {
                    aiString texture_path;
                    if (material_assimp->GetTexture(assimp_type, i, &texture_path) != AI_SUCCESS)
                    {
                        continue;
                    }

                    const string resolved = resolve_texture_path(texture_path.data, model_directory, directory_files);
                    if (!FileSystem::IsSupportedImageFile(resolved))
                    {
                        continue;
                    }

                    const MaterialTextureType slot = slot_from_assimp(assimp_type, texture_path.data, typed_slots);
                    if (material->GetTexture(slot) != nullptr)
                    {
                        continue;
                    }

                    if (shared_ptr<RHI_Texture> texture = ResourceCache::GetByPath<RHI_Texture>(resolved))
                    {
                        material->SetTexture(slot, texture);
                    }
                    else
                    {
                        material->SetTexture(slot, resolved);
                    }

                    if (slot == MaterialTextureType::Color)
                    {
                        material->SetProperty(MaterialProperty::ColorR, 1.0f);
                        material->SetProperty(MaterialProperty::ColorG, 1.0f);
                        material->SetProperty(MaterialProperty::ColorB, 1.0f);
                        material->SetProperty(MaterialProperty::ColorA, 1.0f);
                    }

                    if (slot == MaterialTextureType::Normal || slot == MaterialTextureType::Height)
                    {
                        if (RHI_Texture* texture = material->GetTexture(slot))
                        {
                            MaterialTextureType proper = slot;
                            proper = (proper == MaterialTextureType::Normal && texture->IsGrayscale())  ? MaterialTextureType::Height : proper;
                            proper = (proper == MaterialTextureType::Height && !texture->IsGrayscale()) ? MaterialTextureType::Normal : proper;
                            if (proper != slot)
                            {
                                material->SetTexture(slot, nullptr);
                                material->SetTexture(proper, texture);
                            }
                        }
                    }
                }
            }
        }

        // pick up maps next to the model by material name, then albedo/normal/roughness for 1-2 material files
        void adopt_sibling_textures(
            const string& model_directory,
            TextureFileCache& directory_files,
            const shared_ptr<Material>& material,
            const string& material_name,
            const uint32_t material_count
        )
        {
            if (has_any_texture(material))
            {
                return;
            }

            build_directory_file_cache(model_directory, directory_files);
            vector<string> keys;
            auto add_key = [&](const string& stem)
            {
                if (stem.size() < 3)
                {
                    return;
                }
                if (stem == "material" || stem == "empty" || stem == "default" || stem == "none")
                {
                    return;
                }
                if (find(keys.begin(), keys.end(), stem) == keys.end())
                {
                    keys.push_back(stem);
                }
            };

            const string short_name = material_short_name(material_name, model_directory);
            add_key(normalize_stem(material_name));
            add_key(normalize_stem(short_name));
            add_key(strip_trailing_digits(normalize_stem(short_name)));

            constexpr uint32_t slot_count = static_cast<uint32_t>(MaterialTextureType::Max);
            vector<string> best_path(slot_count);
            vector<size_t> best_size(slot_count, numeric_limits<size_t>::max());

            for (const auto& entry : directory_files.files)
            {
                if (!FileSystem::IsSupportedImageFile(entry.second))
                {
                    continue;
                }

                const string found = normalize_stem(
                    FileSystem::GetFileNameWithoutExtensionFromFilePath(entry.second)
                );
                bool matched = false;
                for (const string& key : keys)
                {
                    if (stem_matches_material(key, found))
                    {
                        matched = true;
                        break;
                    }
                }
                if (!matched)
                {
                    continue;
                }

                const MaterialTextureType slot = slot_from_texture_name(entry.second);
                const uint32_t index = static_cast<uint32_t>(slot);
                if (found.size() < best_size[index] || (found.size() == best_size[index] && entry.second < best_path[index]))
                {
                    best_path[index] = entry.second;
                    best_size[index] = found.size();
                }
            }

            string adopted;
            for (uint32_t i = 0; i < slot_count; i++)
            {
                if (best_path[i].empty())
                {
                    continue;
                }

                const MaterialTextureType type = static_cast<MaterialTextureType>(i);
                if (type == MaterialTextureType::Packed)
                {
                    continue;
                }

                bind_resolved_texture(material, type, best_path[i]);
                append_adopted(adopted, best_path[i]);
            }

            string name_lower = material_name;
            transform(name_lower.begin(), name_lower.end(), name_lower.begin(), ::tolower);

            auto try_file = [&](const char* file_name, const MaterialTextureType type)
            {
                if (material->HasTextureOfType(type))
                {
                    return;
                }

                const string path = resolve_texture_path(
                    file_name,
                    model_directory,
                    directory_files
                );
                if (path.empty())
                {
                    return;
                }

                bind_resolved_texture(material, type, path);
                append_adopted(adopted, path);
            };

            if (name_lower.find("body") != string::npos || name_lower.find("paint") != string::npos)
            {
                try_file("paint_normal.png", MaterialTextureType::Normal);
                try_file("paint.png", MaterialTextureType::Color);
            }
            if (name_lower.find("logo") != string::npos)
            {
                try_file("logo.png", MaterialTextureType::Color);
            }

            if (!has_any_texture(material) && material_count <= 2)
            {
                struct convention
                {
                    MaterialTextureType type;
                    array<const char*, 3> names;
                };
                static const array<convention, 6> conventions =
                {{
                    { MaterialTextureType::Color,     {{ "albedo",     "basecolor",    "diffuse" }} },
                    { MaterialTextureType::Normal,    {{ "normal",     "normalmap",    nullptr   }} },
                    { MaterialTextureType::Roughness, {{ "roughness",  "rough",        nullptr   }} },
                    { MaterialTextureType::Occlusion, {{ "occlusion",  "ao",           nullptr   }} },
                    { MaterialTextureType::Height,    {{ "height",     "displacement", nullptr   }} },
                    { MaterialTextureType::AlphaMask, {{ "alpha_mask", "opacity",      nullptr   }} }
                }};

                for (const convention& entry : conventions)
                {
                    for (const char* name : entry.names)
                    {
                        if (!name)
                        {
                            continue;
                        }

                        const string path = resolve_texture_path(
                            string(name) + ".png",
                            model_directory,
                            directory_files
                        );
                        if (path.empty())
                        {
                            continue;
                        }

                        bind_resolved_texture(material, entry.type, path);
                        append_adopted(adopted, path);
                        break;
                    }
                }
            }

            if (has_any_texture(material))
            {
                if (material->HasTextureOfType(MaterialTextureType::Color))
                {
                    material->SetProperty(MaterialProperty::ColorR, 1.0f);
                    material->SetProperty(MaterialProperty::ColorG, 1.0f);
                    material->SetProperty(MaterialProperty::ColorB, 1.0f);
                }

                SP_LOG_INFO(
                    "material '%s' in %s imported with no maps, its mtl is missing or empty, adopting the "
                    "textures next to the model: %s",
                    material_name.c_str(),
                    model_directory.c_str(),
                    adopted.c_str()
                );
                return;
            }

            if (has_authored_color(material) ||
                material->GetProperty(MaterialProperty::Metalness) > 0.01f ||
                material->GetProperty(MaterialProperty::Roughness) < 0.99f ||
                material->GetProperty(MaterialProperty::EmissiveFromAlbedo) > 0.0f ||
                material->GetProperty(MaterialProperty::Clearcoat) > 0.0f)
            {
                return;
            }

            if (material_count > 2)
            {
                return;
            }

            SP_LOG_WARNING(
                "material '%s' in %s has no textures at all, it will render flat, name its maps "
                "albedo, normal, roughness or occlusion next to the model to have them picked up",
                material_name.c_str(),
                model_directory.c_str()
            );
        }

        // two materials that answer to the same name are two surfaces the engine can no longer tell
        // apart, anything that resolves a material by name gets whichever one loaded first, so a name
        // that is generic or already taken carries the folder it came from from here on
        string unique_material_name(const string& name, const string& model_directory, const uint32_t material_index)
        {
            string folder = model_directory;
            while (!folder.empty() && (folder.back() == '/' || folder.back() == '\\'))
            {
                folder.pop_back();
            }
            folder = FileSystem::GetFileNameFromFilePath(folder);

            if (folder.empty())
            {
                return name.empty() ? ("material_" + to_string(material_index)) : name;
            }

            const string extension = EXTENSION_MATERIAL;

            auto taken_by_another = [&model_directory, &extension](const string& candidate)
            {
                return !ResourceCache::ReserveMaterialName(candidate, model_directory + candidate + extension);
            };

            // an importer names an unauthored material after itself, every model in the project ends up
            // with the same one, prefixing these is unconditional so the name never depends on load order
            const string lowered = normalize_for_lookup(name);
            const bool generic   = name.empty()                 ||
                                   lowered == "empty"           ||
                                   lowered == "default"         ||
                                   lowered == "default_material" ||
                                   lowered == "defaultmaterial" ||
                                   lowered == "material"        ||
                                   lowered == "none"            ||
                                   lowered == "unnamed";

            if (!generic && !taken_by_another(name))
            {
                return name;
            }

            string candidate = generic ? (folder + "_" + to_string(material_index)) : (folder + "_" + name);
            for (uint32_t suffix = 2; taken_by_another(candidate); suffix++)
            {
                candidate = (generic ? (folder + "_" + to_string(material_index)) : (folder + "_" + name)) + "_" + to_string(suffix);
            }

            if (candidate != name)
            {
                SP_LOG_INFO(
                    "material name '%s' in %s is %s, importing it as '%s' so it stays its own material",
                    name.c_str(),
                    model_directory.c_str(),
                    generic ? "one every unauthored material gets" : "already taken by another material",
                    candidate.c_str()
                );
            }

            return candidate;
        }

        // maps alphaMode and the KHR_materials extensions onto the engine material, color and opacity are written back
        // so the caller still applies them, the engine glass tints by pow(albedo, absorption * path * 50)
        void load_gltf_extensions(const shared_ptr<Material>& material, const aiMaterial* material_assimp, aiColor4D& color, float& opacity, const bool preserve_fabric)
        {
            constexpr float glass_absorption_scale = 50.0f;
            constexpr float thin_shell             = 0.001f;

            aiString alpha_mode("OPAQUE");
            material_assimp->Get(AI_MATKEY_GLTF_ALPHAMODE, alpha_mode);
            float alpha_cutoff = 0.5f;
            material_assimp->Get(AI_MATKEY_GLTF_ALPHACUTOFF, alpha_cutoff);
            const string mode = alpha_mode.C_Str();
            material->SetProperty(MaterialProperty::AlphaBlend, 0.0f);
            if (mode == "MASK")
            {
                opacity = 1.0f;
                material->SetProperty(MaterialProperty::AlphaCutoff, max(alpha_cutoff, 0.001f));
            }
            else if (mode == "BLEND")
            {
                // just under one routes the material to the transparent pass, where the texture alpha multiplies in
                opacity = min(opacity, 0.999f);
                material->SetProperty(MaterialProperty::AlphaCutoff, 0.0f);
                material->SetProperty(MaterialProperty::AlphaBlend, 1.0f);
            }
            else
            {
                opacity = 1.0f;
                material->SetProperty(MaterialProperty::AlphaCutoff, 0.0f);
            }

            float transmission = 0.0f;
            material_assimp->Get(AI_MATKEY_TRANSMISSION_FACTOR, transmission);
            if (transmission > 0.0f)
            {
                material->SetProperty(MaterialProperty::AlphaBlend, 0.0f);
                // alpha 0 reads as sky in the g-buffer, and low alpha is already full glass coverage
                opacity = min(opacity, max(min(1.0f - transmission, 0.99f), 0.02f));
                material->SetProperty(MaterialProperty::Metalness, 0.0f);

                float ior = 1.5f;
                material_assimp->Get(AI_MATKEY_REFRACTI, ior);
                material->SetProperty(MaterialProperty::Ior, ior);

                float thickness            = 0.0f;
                float attenuation_distance = numeric_limits<float>::infinity();
                aiColor3D attenuation_color(1.0f, 1.0f, 1.0f);
                material_assimp->Get(AI_MATKEY_VOLUME_THICKNESS_FACTOR, thickness);
                material_assimp->Get(AI_MATKEY_VOLUME_ATTENUATION_DISTANCE, attenuation_distance);
                material_assimp->Get(AI_MATKEY_VOLUME_ATTENUATION_COLOR, attenuation_color);

                const bool has_volume      = thickness > 0.0f;
                const bool has_attenuation = has_volume && isfinite(attenuation_distance) && attenuation_distance > 0.0f;
                const float shell          = has_volume ? thickness : thin_shell;
                material->SetProperty(MaterialProperty::Thickness, shell);
                material->SetProperty(MaterialProperty::ThinWalled, has_volume ? 0.0f : 1.0f);
                if (has_attenuation)
                {
                    color.r *= attenuation_color.r;
                    color.g *= attenuation_color.g;
                    color.b *= attenuation_color.b;
                    material->SetProperty(MaterialProperty::Absorption, 1.0f / (glass_absorption_scale * attenuation_distance));
                }
                else
                {
                    // the base color tints the transmission once, at normal incidence through the shell
                    material->SetProperty(MaterialProperty::Absorption, 1.0f / (glass_absorption_scale * shell));
                }
            }

            aiColor3D sheen_color(0.0f, 0.0f, 0.0f);
            if (!preserve_fabric && material_assimp->Get(AI_MATKEY_SHEEN_COLOR_FACTOR, sheen_color) == AI_SUCCESS &&
                max(max(sheen_color.r, sheen_color.g), sheen_color.b) > 0.0f)
            {
                float sheen_roughness = 0.0f;
                material_assimp->Get(AI_MATKEY_SHEEN_ROUGHNESS_FACTOR, sheen_roughness);
                material->SetProperty(MaterialProperty::Sheen, 1.0f);
                material->SetProperty(MaterialProperty::SheenColorR, sheen_color.r);
                material->SetProperty(MaterialProperty::SheenColorG, sheen_color.g);
                material->SetProperty(MaterialProperty::SheenColorB, sheen_color.b);
                material->SetProperty(MaterialProperty::SheenRoughness, sheen_roughness);
            }

            float anisotropy = 0.0f;
            if (material_assimp->Get(AI_MATKEY_ANISOTROPY_FACTOR, anisotropy) == AI_SUCCESS && anisotropy > 0.0f)
            {
                float rotation = 0.0f;
                material_assimp->Get(AI_MATKEY_ANISOTROPY_ROTATION, rotation);
                const float turns = rotation / pi_2;
                material->SetProperty(MaterialProperty::Anisotropic, min(anisotropy, 1.0f));
                material->SetProperty(MaterialProperty::AnisotropicRotation, turns - floor(turns));
            }
        }

        shared_ptr<Material> load_material(ImportContext& ctx, const aiMaterial* material_assimp, const uint32_t material_index)
        {
            SP_ASSERT(material_assimp != nullptr);

            aiString name_assimp;
            aiGetMaterialString(material_assimp, AI_MATKEY_NAME, &name_assimp);
            ctx.progress.SetDetail(name_assimp.C_Str());
            const string name          = unique_material_name(
                FileSystem::ToSnakeCase(name_assimp.C_Str()),
                ctx.model_directory,
                material_index
            );
            const string material_path = ctx.model_directory + name + EXTENSION_MATERIAL;

            shared_ptr<Material> material;
            if (FileSystem::Exists(material_path))
            {
                material = ResourceCache::Load<Material>(material_path);
            }

            // a cached material can be shared by meshes importing in parallel, only a fresh one may have its path written
            if (!material)
            {
                material = make_shared<Material>();
                material->SetResourceFilePath(material_path);
            }
            const Material::ScopedEdit edit(*material);

            const string extension = normalize_for_lookup(FileSystem::GetExtensionFromFilePath(ctx.file_path));
            const bool is_gltf = (extension == ".gltf") || (extension == ".glb");
            // The second normal is a fabric weave authored in the material sidecar.
            // Keep its dye and sheen together when reimporting the source garment.
            const bool preserve_fabric = is_gltf && name.rfind("mh_", 0) == 0 &&
                material->GetProperty(MaterialProperty::Sheen) > 0.0f &&
                material->GetTexture(MaterialTextureType::Normal, 1) != nullptr;
            bind_assimp_textures(ctx.model_directory, ctx.directory_files, material, material_assimp, is_gltf);

            // Explicitly named leaf geometry also works when placed outside terrain scatter.
            // Alpha masks alone are not sufficient here: fences and decals use them too.
            if (name.find("_foliage") != string::npos)
            {
                material->SetProperty(MaterialProperty::IsFoliage, 1.0f);
                material->SetProperty(MaterialProperty::SubsurfaceScattering, 0.52f);
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
            }

            // Hair, eyebrows and beard strands use stochastic temporal alpha coverage and Marschner dual-lobe hair shading.
            // Eyelashes are fine single-layer fringe cards and stay smooth alpha-blended when authored as BLEND.
            if (name.find("hair") != string::npos || name.find("eyebrow") != string::npos || name.find("beard") != string::npos || name.find("stubble") != string::npos)
            {
                material->SetProperty(MaterialProperty::IsHair, 1.0f);
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
            }
            else if (name.find("eyelash") != string::npos)
            {
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
            }

            if (material->HasTextureOfType(MaterialTextureType::Color) &&
                material->HasTextureOfType(MaterialTextureType::AlphaMask))
            {
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
            }

            // gltf detection (including .glb binary format)
            material->SetProperty(MaterialProperty::Gltf, is_gltf ? 1.0f : 0.0f);

            // color, prefer gltf base color when the exporter wrote both
            aiColor4D color_diffuse(1.0f, 1.0f, 1.0f, 1.0f);
            if (aiGetMaterialColor(material_assimp, AI_MATKEY_BASE_COLOR, &color_diffuse) != AI_SUCCESS)
            {
                aiGetMaterialColor(material_assimp, AI_MATKEY_COLOR_DIFFUSE, &color_diffuse);
            }

            // opacity
            float opacity = 1.0f;
            const bool has_opacity = aiGetMaterialFloat(material_assimp, AI_MATKEY_OPACITY, &opacity) == AI_SUCCESS;
            opacity = min(opacity, color_diffuse.a);

            // convert name to lowercase once for all comparisons
            string name_lower = name;
            transform(name_lower.begin(), name_lower.end(), name_lower.begin(), ::tolower);

            // detect transparency
            bool is_transparent = opacity < 1.0f;
            if (!is_transparent)
            {
                is_transparent =
                    name_lower.find("glass")       != string::npos ||
                    name_lower.find("transparent") != string::npos ||
                    name_lower.find("bottle")      != string::npos;
            }

            // set appropriate properties for transparents which are not pbr
            const bool has_roughness   = material->HasTextureOfType(MaterialTextureType::Roughness);
            const bool has_metalness   = material->HasTextureOfType(MaterialTextureType::Metalness);
            const bool is_pbr_material = has_roughness && has_metalness;
            if (is_transparent && !is_pbr_material && !is_gltf && !has_opacity && color_diffuse.a == 1.0f)
            {
                opacity = 0.5f;
                material->SetProperty(MaterialProperty::Roughness, 0.0f);
            }

            if (is_gltf)
            {
                load_gltf_extensions(material, material_assimp, color_diffuse, opacity, preserve_fabric);
            }

            // Hair cards always route through the deferred G-buffer with stochastic temporal alpha-to-coverage
            // instead of forward alpha blending, giving exact per-strand depth sorting, soft shadows and Marschner BRDF.
            if (material->GetProperty(MaterialProperty::IsHair) > 0.0f)
            {
                opacity = 1.0f;
                material->SetProperty(MaterialProperty::AlphaBlend, 0.0f);
                if (material->GetProperty(MaterialProperty::AlphaCutoff) <= 0.0f)
                {
                    material->SetProperty(MaterialProperty::AlphaCutoff, 0.10f);
                }
            }

            // set color and opacity
            if (!preserve_fabric)
            {
                material->SetProperty(MaterialProperty::ColorR, color_diffuse.r);
                material->SetProperty(MaterialProperty::ColorG, color_diffuse.g);
                material->SetProperty(MaterialProperty::ColorB, color_diffuse.b);
            }
            material->SetProperty(MaterialProperty::ColorA, opacity);

            float roughness_factor = 1.0f;
            if (aiGetMaterialFloat(material_assimp, AI_MATKEY_ROUGHNESS_FACTOR, &roughness_factor) == AI_SUCCESS)
            {
                material->SetProperty(MaterialProperty::Roughness, roughness_factor);
            }

            float metallic_factor = 0.0f;
            if (aiGetMaterialFloat(material_assimp, AI_MATKEY_METALLIC_FACTOR, &metallic_factor) == AI_SUCCESS)
            {
                material->SetProperty(MaterialProperty::Metalness, metallic_factor);
            }

            float clearcoat_factor = 0.0f;
            if (aiGetMaterialFloat(material_assimp, AI_MATKEY_CLEARCOAT_FACTOR, &clearcoat_factor) == AI_SUCCESS &&
                clearcoat_factor > 0.0f)
            {
                material->SetProperty(MaterialProperty::Clearcoat, clearcoat_factor);
                float clearcoat_roughness = 0.03f;
                aiGetMaterialFloat(
                    material_assimp,
                    AI_MATKEY_CLEARCOAT_ROUGHNESS_FACTOR,
                    &clearcoat_roughness
                );
                material->SetProperty(MaterialProperty::Clearcoat_Roughness, clearcoat_roughness);
            }

            // Calibrated physically-based human skin (UE5 SubsurfaceProfile + DualSpecularGGX), eye (UE5 EyeBxDF),
            // tearline, hair, lash and fabric parameters applied after glTF defaults.
            if (name.find("mh_face") != string::npos)
            {
                // Real Christensen-Burley 2015 human dermis diffusion (d ~= 3.6mm R, 1.35mm G, 0.68mm B) + IOR 1.40 (F0 = 0.028)
                material->SetProperty(MaterialProperty::SubsurfaceScattering, 0.78f);
                material->SetProperty(MaterialProperty::SubsurfaceRadius, 0.0036f);
                material->SetProperty(MaterialProperty::SubsurfaceColorR, 1.00f);
                material->SetProperty(MaterialProperty::SubsurfaceColorG, 0.37f);
                material->SetProperty(MaterialProperty::SubsurfaceColorB, 0.19f);
                material->SetProperty(MaterialProperty::Ior, 1.40f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.0f);
                material->SetProperty(MaterialProperty::Sheen, 0.0f);
            }
            else if (name.find("mh_skin") != string::npos || name.find("_skin") != string::npos || name.find("skin_") != string::npos)
            {
                material->SetProperty(MaterialProperty::SubsurfaceScattering, 0.72f);
                material->SetProperty(MaterialProperty::SubsurfaceRadius, 0.0032f);
                material->SetProperty(MaterialProperty::SubsurfaceColorR, 1.00f);
                material->SetProperty(MaterialProperty::SubsurfaceColorG, 0.37f);
                material->SetProperty(MaterialProperty::SubsurfaceColorB, 0.19f);
                material->SetProperty(MaterialProperty::Ior, 1.40f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.0f);
                material->SetProperty(MaterialProperty::Sheen, 0.0f);
            }
            else if (name.find("mh_hair") != string::npos)
            {
                // Low stochastic alpha cutoff preserves dense crown & temple baby-hair volume so the scalp never peeks through
                material->SetProperty(MaterialProperty::AlphaCutoff, 0.06f);
            }
            else if (name.find("mh_tearline") != string::npos)
            {
                // Whisper-subtle clear wet meniscus along eyelid margin (zero pink stripe on upper lid)
                material->SetProperty(MaterialProperty::ColorR, 0.28f);
                material->SetProperty(MaterialProperty::ColorG, 0.16f);
                material->SetProperty(MaterialProperty::ColorB, 0.15f);
                material->SetProperty(MaterialProperty::ColorA, 0.045f);
                material->SetProperty(MaterialProperty::AlphaBlend, 1.0f);
                material->SetProperty(MaterialProperty::AlphaCutoff, 0.0f);
                material->SetProperty(MaterialProperty::Ior, 1.15f);
                material->SetProperty(MaterialProperty::Roughness, 0.06f);
                material->SetProperty(MaterialProperty::Metalness, 0.0f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.35f);
                material->SetProperty(MaterialProperty::Clearcoat_Roughness, 0.04f);
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
            }
            else if (name.find("mh_eyeshell") != string::npos)
            {
                // Smooth eyelid-socket ambient occlusion shadow shell over the upper eyeball
                material->SetProperty(MaterialProperty::ColorA, 0.999f);
                material->SetProperty(MaterialProperty::AlphaBlend, 1.0f);
                material->SetProperty(MaterialProperty::AlphaCutoff, 0.0f);
                material->SetProperty(MaterialProperty::Ior, 1.02f);
                material->SetProperty(MaterialProperty::Roughness, 0.98f);
                material->SetProperty(MaterialProperty::Metalness, 0.0f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.0f);
            }
            else if (name.find("mh_eyelashes") != string::npos)
            {
                // Smooth forward alpha-blended dark espresso lashes with near-zero Fresnel so they frame the upper eyelid cleanly
                material->SetProperty(MaterialProperty::ColorR, 0.16f);
                material->SetProperty(MaterialProperty::ColorG, 0.12f);
                material->SetProperty(MaterialProperty::ColorB, 0.10f);
                material->SetProperty(MaterialProperty::ColorA, 0.999f);
                material->SetProperty(MaterialProperty::AlphaBlend, 1.0f);
                material->SetProperty(MaterialProperty::AlphaCutoff, 0.0f);
                material->SetProperty(MaterialProperty::Ior, 1.02f);
                material->SetProperty(MaterialProperty::Roughness, 0.88f);
                material->SetProperty(MaterialProperty::Metalness, 0.0f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.0f);
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
            }
            else if (name.find("mh_eyes") != string::npos || name.find("cornea") != string::npos)
            {
                material->SetProperty(MaterialProperty::Ior, 1.38f);
                material->SetProperty(MaterialProperty::Clearcoat, 1.00f);
                material->SetProperty(MaterialProperty::Clearcoat_Roughness, 0.012f);
                material->SetProperty(MaterialProperty::SubsurfaceScattering, 0.38f);
                material->SetProperty(MaterialProperty::SubsurfaceRadius, 0.0014f);
                material->SetProperty(MaterialProperty::SubsurfaceColorR, 1.00f);
                material->SetProperty(MaterialProperty::SubsurfaceColorG, 0.48f);
                material->SetProperty(MaterialProperty::SubsurfaceColorB, 0.36f);
            }
            else if (name.find("mh_caruncle") != string::npos)
            {
                material->SetProperty(MaterialProperty::Ior, 1.38f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.85f);
                material->SetProperty(MaterialProperty::Clearcoat_Roughness, 0.05f);
                material->SetProperty(MaterialProperty::SubsurfaceScattering, 0.68f);
                material->SetProperty(MaterialProperty::SubsurfaceRadius, 0.0012f);
                material->SetProperty(MaterialProperty::SubsurfaceColorR, 1.00f);
                material->SetProperty(MaterialProperty::SubsurfaceColorG, 0.30f);
                material->SetProperty(MaterialProperty::SubsurfaceColorB, 0.24f);
            }
            else if (!preserve_fabric && name.find("mh_shirt") != string::npos)
            {
                material->SetProperty(MaterialProperty::Ior, 1.35f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.0f);
                material->SetProperty(MaterialProperty::Sheen, 0.48f);
                material->SetProperty(MaterialProperty::SheenColorR, 0.56f);
                material->SetProperty(MaterialProperty::SheenColorG, 0.64f);
                material->SetProperty(MaterialProperty::SheenColorB, 0.74f);
                material->SetProperty(MaterialProperty::SheenRoughness, 0.74f);
            }

            aiColor4D emissive(0.0f, 0.0f, 0.0f, 0.0f);
            const bool has_emissive_factor = aiGetMaterialColor(material_assimp, AI_MATKEY_COLOR_EMISSIVE, &emissive) == AI_SUCCESS;
            if (is_gltf)
            {
                // gltf emission is emissiveFactor * emissiveTexture * emissiveStrength, independent of the base color
                const float chroma = has_emissive_factor ? max(max(emissive.r, emissive.g), emissive.b) : 0.0f;
                float strength     = 1.0f;
                aiGetMaterialFloat(material_assimp, AI_MATKEY_EMISSIVE_INTENSITY, &strength);
                material->SetProperty(MaterialProperty::EmissiveFromAlbedo, 0.0f);
                if (chroma > 0.0f)
                {
                    material->SetProperty(MaterialProperty::EmissiveColorR, emissive.r);
                    material->SetProperty(MaterialProperty::EmissiveColorG, emissive.g);
                    material->SetProperty(MaterialProperty::EmissiveColorB, emissive.b);
                    material->SetProperty(MaterialProperty::EmissiveIntensity, max(strength, 0.0f));
                }
                else if (material->HasTextureOfType(MaterialTextureType::Emission))
                {
                    material->SetTexture(MaterialTextureType::Emission, static_cast<RHI_Texture*>(nullptr));
                }
            }
            else if (has_emissive_factor)
            {
                const float chroma = max(max(emissive.r, emissive.g), emissive.b);
                if (chroma > 0.01f)
                {
                    float intensity = 1.0f;
                    aiGetMaterialFloat(material_assimp, AI_MATKEY_EMISSIVE_INTENSITY, &intensity);
                    material->SetProperty(
                        MaterialProperty::EmissiveFromAlbedo,
                        min(chroma * max(intensity, 0.0f), 1.0f)
                    );
                }
            }

            // Double-sided opaque surfaces (leaves, cloth, cards) also need both sides.
            int no_culling = 0;
            if (aiGetMaterialInteger(material_assimp, AI_MATKEY_TWOSIDED, &no_culling) == AI_SUCCESS && no_culling != 0)
            {
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
            }

            // glTF materials are explicit; an untextured material is intentional.
            if (!is_gltf)
            {
                adopt_sibling_textures(ctx.model_directory, ctx.directory_files, material, name, ctx.scene->mNumMaterials);
            }

            if (!is_gltf && !has_any_texture(material) &&
                material_assimp->Get(AI_MATKEY_ROUGHNESS_FACTOR, roughness_factor) != AI_SUCCESS &&
                material_assimp->Get(AI_MATKEY_METALLIC_FACTOR, metallic_factor) != AI_SUCCESS)
            {
                infer_untextured_surface(material, name_lower);
            }

            if (material->HasTextureOfType(MaterialTextureType::AlphaMask))
            {
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
            }

            return material;
        }

        // parallel vertex processing for large meshes
        void process_vertices_parallel(
            const aiMesh* assimp_mesh,
            vector<RHI_Vertex_PosTexNorTan>& vertices
        )
        {
            const uint32_t vertex_count = assimp_mesh->mNumVertices;
            vertices.resize(vertex_count);

            // use parallel loop for meshes with more than 10k vertices
            constexpr uint32_t parallel_threshold = 10000;

            if (vertex_count >= parallel_threshold)
            {
                ThreadPool::ParallelLoop([&](uint32_t start, uint32_t end)
                {
                    for (uint32_t i = start; i < end; i++)
                    {
                        RHI_Vertex_PosTexNorTan& vertex = vertices[i];

                        const aiVector3D& pos = assimp_mesh->mVertices[i];
                        vertex.pos[0] = pos.x;
                        vertex.pos[1] = pos.y;
                        vertex.pos[2] = pos.z;

                        if (assimp_mesh->mNormals)
                        {
                            const aiVector3D& n = assimp_mesh->mNormals[i];
                            vertex.set_normal(math::Vector3(n.x, n.y, n.z));
                        }

                        if (assimp_mesh->mTangents)
                        {
                            const aiVector3D& t = assimp_mesh->mTangents[i];
                            vertex.set_tangent(math::Vector3(t.x, t.y, t.z));
                        }

                        if (assimp_mesh->HasTextureCoords(0))
                        {
                            const auto& uv = assimp_mesh->mTextureCoords[0][i];
                            vertex.set_uv(uv.x, uv.y);
                        }
                    }
                }, vertex_count);
            }
            else
            {
                // sequential for small meshes (avoid thread overhead)
                for (uint32_t i = 0; i < vertex_count; i++)
                {
                    RHI_Vertex_PosTexNorTan& vertex = vertices[i];

                    const aiVector3D& pos = assimp_mesh->mVertices[i];
                    vertex.pos[0] = pos.x;
                    vertex.pos[1] = pos.y;
                    vertex.pos[2] = pos.z;

                    if (assimp_mesh->mNormals)
                    {
                        const aiVector3D& n = assimp_mesh->mNormals[i];
                        vertex.set_normal(math::Vector3(n.x, n.y, n.z));
                    }

                    if (assimp_mesh->mTangents)
                    {
                        const aiVector3D& t = assimp_mesh->mTangents[i];
                        vertex.set_tangent(math::Vector3(t.x, t.y, t.z));
                    }

                    if (assimp_mesh->HasTextureCoords(0))
                    {
                        const auto& tc = assimp_mesh->mTextureCoords[0][i];
                        vertex.set_uv(tc.x, tc.y);
                    }
                }
            }
        }

        // collect all unique bone names across all meshes in the scene
        void collect_bone_names(const aiScene* scene, vector<string>& out_names, unordered_map<string, uint32_t>& out_name_to_index)
        {
            out_names.clear();
            out_name_to_index.clear();

            for (uint32_t mesh_idx = 0; mesh_idx < scene->mNumMeshes; ++mesh_idx)
            {
                const aiMesh* mesh = scene->mMeshes[mesh_idx];
                for (uint32_t bone_idx = 0; bone_idx < mesh->mNumBones; ++bone_idx)
                {
                    const string name = mesh->mBones[bone_idx]->mName.C_Str();
                    if (out_name_to_index.find(name) == out_name_to_index.end())
                    {
                        out_name_to_index[name] = static_cast<uint32_t>(out_names.size());
                        out_names.push_back(name);
                    }
                }
            }
        }

        bool node_has_ancestor_named(const aiNode* node, const char* ancestor_name)
        {
            while (node)
            {
                if (string(node->mName.C_Str()) == ancestor_name)
                {
                    return true;
                }
                node = node->mParent;
            }
            return false;
        }

        int score_joint_node(const aiNode* node)
        {
            if (!node)
            {
                return -1000;
            }

            int score = 0;
            // bones have child joints/ends; mesh instances are usually leaves with meshes
            score += static_cast<int>(node->mNumChildren) * 10;
            if (node->mNumMeshes > 0 && node->mNumChildren == 0)
            {
                score -= 50;
            }
            if (node_has_ancestor_named(node, "Bone") || node_has_ancestor_named(node, "RobotArmature"))
            {
                score += 5;
            }
            return score;
        }

        // Index once instead of walking the entire scene for every bone lookup.
        void index_joint_nodes(const aiNode* node, unordered_map<string, const aiNode*>& nodes)
        {
            auto [it, inserted] = nodes.try_emplace(node->mName.C_Str(), node);
            if (!inserted && score_joint_node(node) > score_joint_node(it->second)) it->second = node;
            for (uint32_t i = 0; i < node->mNumChildren; ++i) index_joint_nodes(node->mChildren[i], nodes);
        }

        // engine world = local * parent_world
        Matrix compute_node_world(const aiNode* node)
        {
            if (!node)
            {
                return Matrix::Identity;
            }

            return to_matrix(node->mTransformation) * compute_node_world(node->mParent);
        }

        // build a skeleton from the scene's bone data
        // includes bone ancestors so skipped nodes are not lost, topo-sorted for pose eval
        shared_ptr<Skeleton> build_skeleton(
            const aiScene* scene,
            unordered_map<string, uint32_t>& out_name_to_index
        )
        {
            out_name_to_index.clear();

            vector<string> weighted_names;
            unordered_map<string, uint32_t> weighted_map;
            collect_bone_names(scene, weighted_names, weighted_map);

            if (weighted_names.empty())
            {
                return nullptr;
            }

            unordered_map<string, const aiNode*> joint_nodes;
            index_joint_nodes(scene->mRootNode, joint_nodes);
            auto find_node = [&](const string& name) -> const aiNode*
            {
                auto it = joint_nodes.find(name);
                return it != joint_nodes.end() ? it->second : nullptr;
            };

            // include weighted bones, animated nodes, and all their ancestors
            unordered_set<string> joint_set(weighted_names.begin(), weighted_names.end());
            if (scene->mAnimations)
            {
                for (uint32_t a = 0; a < scene->mNumAnimations; ++a)
                {
                    const aiAnimation* anim = scene->mAnimations[a];
                    for (uint32_t c = 0; c < anim->mNumChannels; ++c)
                    {
                        const string channel_name = anim->mChannels[c]->mNodeName.C_Str();
                        if (!channel_name.empty())
                        {
                            joint_set.insert(channel_name);
                        }
                    }
                }
            }

            unordered_set<string> with_ancestors = joint_set;
            for (const string& name : joint_set)
            {
                const aiNode* node = find_node(name);
                while (node)
                {
                    const string node_name = node->mName.C_Str();
                    if (!node_name.empty())
                    {
                        with_ancestors.insert(node_name);
                    }
                    node = node->mParent;
                }
            }
            joint_set = move(with_ancestors);

            // stable order: weighted bones first, then the rest
            vector<string> joint_names = weighted_names;
            for (const string& name : joint_set)
            {
                if (weighted_map.find(name) == weighted_map.end())
                {
                    joint_names.push_back(name);
                }
            }

            sort(joint_names.begin() + static_cast<ptrdiff_t>(weighted_names.size()), joint_names.end());
            if (joint_names.size() > static_cast<size_t>(numeric_limits<int16_t>::max()))
            {
                throw runtime_error("Model skeleton exceeds the supported joint count");
            }

            // resolve immediate parent joint for each joint
            const uint32_t unsorted_count = static_cast<uint32_t>(joint_names.size());
            vector<int32_t> unsorted_parents(unsorted_count, -1);
            unordered_map<string, uint32_t> unsorted_index;
            for (uint32_t i = 0; i < unsorted_count; ++i)
            {
                unsorted_index[joint_names[i]] = i;
            }

            for (uint32_t i = 0; i < unsorted_count; ++i)
            {
                const aiNode* node = find_node(joint_names[i]);
                if (!node)
                {
                    continue;
                }

                const aiNode* parent = node->mParent;
                while (parent)
                {
                    auto it = unsorted_index.find(parent->mName.C_Str());
                    if (it != unsorted_index.end())
                    {
                        unsorted_parents[i] = static_cast<int32_t>(it->second);
                        break;
                    }
                    parent = parent->mParent;
                }
            }

            // topological sort, parents before children
            vector<uint32_t> depths(unsorted_count, 0);
            bool changed = true;
            for (uint32_t pass = 0; pass < unsorted_count && changed; ++pass)
            {
                changed = false;
                for (uint32_t i = 0; i < unsorted_count; ++i)
                {
                    if (unsorted_parents[i] < 0)
                    {
                        continue;
                    }

                    const uint32_t parent = static_cast<uint32_t>(unsorted_parents[i]);
                    const uint32_t depth = depths[parent] + 1;
                    if (depth > depths[i])
                    {
                        depths[i] = depth;
                        changed = true;
                    }
                }
            }

            vector<uint32_t> order(unsorted_count);
            for (uint32_t i = 0; i < unsorted_count; ++i)
            {
                order[i] = i;
            }
            stable_sort(order.begin(), order.end(), [&](const uint32_t a, const uint32_t b)
            {
                if (depths[a] != depths[b])
                {
                    return depths[a] < depths[b];
                }
                return a < b;
            });

            vector<string> sorted_names(unsorted_count);
            vector<int16_t> sorted_parents(unsorted_count, -1);
            unordered_map<uint32_t, uint32_t> old_to_new;
            for (uint32_t new_index = 0; new_index < unsorted_count; ++new_index)
            {
                const uint32_t old_index = order[new_index];
                old_to_new[old_index] = new_index;
                sorted_names[new_index] = joint_names[old_index];
            }

            for (uint32_t new_index = 0; new_index < unsorted_count; ++new_index)
            {
                const uint32_t old_index = order[new_index];
                const int32_t old_parent = unsorted_parents[old_index];
                if (old_parent >= 0)
                {
                    sorted_parents[new_index] = static_cast<int16_t>(old_to_new[static_cast<uint32_t>(old_parent)]);
                }
            }

            auto skeleton = make_shared<Skeleton>();
            const uint16_t joint_count = static_cast<uint16_t>(unsorted_count);
            skeleton->Allocate(joint_count);
            skeleton->joint_names = sorted_names;

            for (uint32_t i = 0; i < joint_count; ++i)
            {
                out_name_to_index[sorted_names[i]] = i;
                skeleton->m_mutable_parents[i] = sorted_parents[i];

                const aiNode* bone_node = find_node(sorted_names[i]);
                if (!bone_node)
                {
                    skeleton->bind_local_matrices[i] = Matrix::Identity;
                    continue;
                }

                // prefer immediate node local when parent joint is the direct parent
                if (sorted_parents[i] >= 0)
                {
                    const aiNode* parent_joint_node = find_node(
                        sorted_names[static_cast<uint32_t>(sorted_parents[i])]
                    );

                    if (parent_joint_node && bone_node->mParent == parent_joint_node)
                    {
                        skeleton->bind_local_matrices[i] = to_matrix(bone_node->mTransformation);
                    }
                    else
                    {
                        // bake skipped nodes between parent joint and this joint
                        const Matrix bone_world = compute_node_world(bone_node);
                        const Matrix parent_world = parent_joint_node
                            ? compute_node_world(parent_joint_node)
                            : Matrix::Identity;
                        skeleton->bind_local_matrices[i] = bone_world * parent_world.Inverted();
                    }
                }
                else
                {
                    // root joint, use its node local only, not the full scene chain
                    skeleton->bind_local_matrices[i] = to_matrix(bone_node->mTransformation);
                }
            }

            skeleton->FinalizeBindPose();

            SP_LOG_INFO(
                "Skeleton built with %u joints (%u weighted)",
                joint_count,
                static_cast<uint32_t>(weighted_names.size())
            );

            return skeleton;
        }

        // extract bone weights for a single mesh into a SkeletalMeshSection
        void extract_bone_weights(
            const aiMesh* assimp_mesh,
            const unordered_map<string, uint32_t>& bone_name_to_index,
            const uint32_t sub_mesh_index,
            SkeletalMeshSection& section)
        {
            section.sub_mesh_index = sub_mesh_index;
            section.vertex_count       = assimp_mesh->mNumVertices;
            section.influences.resize(assimp_mesh->mNumVertices);

            // track how many influences each vertex has accumulated
            vector<uint32_t> influence_counts(assimp_mesh->mNumVertices, 0);

            for (uint32_t bone_idx = 0; bone_idx < assimp_mesh->mNumBones; ++bone_idx)
            {
                const aiBone* bone = assimp_mesh->mBones[bone_idx];
                auto it = bone_name_to_index.find(bone->mName.C_Str());
                if (it == bone_name_to_index.end())
                {
                    continue;
                }

                const uint16_t global_bone_index = static_cast<uint16_t>(it->second);

                for (uint32_t weight_idx = 0; weight_idx < bone->mNumWeights; ++weight_idx)
                {
                    const aiVertexWeight& vw = bone->mWeights[weight_idx];
                    const uint32_t vertex_id = vw.mVertexId;

                    if (vertex_id >= assimp_mesh->mNumVertices)
                    {
                        continue;
                    }

                    SkeletalVertexInfluence& influence = section.influences[vertex_id];
                    uint32_t& count = influence_counts[vertex_id];

                    // store up to 4 influences per vertex
                    if (count < 4)
                    {
                        influence.bone_indices[count] = global_bone_index;
                        influence.bone_weights[count] = vw.mWeight;
                        ++count;
                    }
                }
            }

            // normalize weights so they sum to 1
            for (uint32_t v = 0; v < assimp_mesh->mNumVertices; ++v)
            {
                SkeletalVertexInfluence& influence = section.influences[v];
                float total = 0.0f;
                for (uint32_t w = 0; w < 4; ++w)
                {
                    total += influence.bone_weights[w];
                }

                if (total > 0.0f)
                {
                    const float inv = 1.0f / total;
                    for (uint32_t w = 0; w < 4; ++w)
                    {
                        influence.bone_weights[w] *= inv;
                    }
                }
            }

            // collect inverse bind matrices for bones used by this section
            section.inverse_bind_matrices.resize(bone_name_to_index.size(), Matrix::Identity);
            for (uint32_t bone_idx = 0; bone_idx < assimp_mesh->mNumBones; ++bone_idx)
            {
                const aiBone* bone = assimp_mesh->mBones[bone_idx];
                auto it = bone_name_to_index.find(bone->mName.C_Str());
                if (it != bone_name_to_index.end())
                {
                    section.inverse_bind_matrices[it->second] = to_matrix(bone->mOffsetMatrix);
                }
            }


        }

        Vector3 sample_vector_keys(const aiVectorKey* keys, const uint32_t count, const double time_ticks)
        {
            if (!keys || count == 0)
            {
                return Vector3::Zero;
            }

            if (count == 1 || time_ticks <= keys[0].mTime)
            {
                return to_vector3(keys[0].mValue);
            }

            if (time_ticks >= keys[count - 1].mTime)
            {
                return to_vector3(keys[count - 1].mValue);
            }

            const uint32_t next = static_cast<uint32_t>(lower_bound(keys + 1, keys + count, time_ticks,
                [](const auto& key, double time) { return key.mTime < time; }) - keys);

            const uint32_t prev = next - 1;
            const double span = keys[next].mTime - keys[prev].mTime;
            const float t = span > 0.0
                ? static_cast<float>((time_ticks - keys[prev].mTime) / span)
                : 0.0f;

            return Vector3::Lerp(to_vector3(keys[prev].mValue), to_vector3(keys[next].mValue), t);
        }

        Quaternion sample_rotation_keys(const aiQuatKey* keys, const uint32_t count, const double time_ticks)
        {
            if (!keys || count == 0)
            {
                return Quaternion::Identity;
            }

            if (count == 1 || time_ticks <= keys[0].mTime)
            {
                return to_quaternion(keys[0].mValue);
            }

            if (time_ticks >= keys[count - 1].mTime)
            {
                return to_quaternion(keys[count - 1].mValue);
            }

            const uint32_t next = static_cast<uint32_t>(lower_bound(keys + 1, keys + count, time_ticks,
                [](const auto& key, double time) { return key.mTime < time; }) - keys);

            const uint32_t prev = next - 1;
            const double span = keys[next].mTime - keys[prev].mTime;
            const float t = span > 0.0
                ? static_cast<float>((time_ticks - keys[prev].mTime) / span)
                : 0.0f;

            return Quaternion::Lerp(to_quaternion(keys[prev].mValue), to_quaternion(keys[next].mValue), t);
        }

        // convert an assimp animation to the engine's AnimationClip format
        AnimationClip convert_animation(
            const aiAnimation* anim,
            const unordered_map<string, uint32_t>& bone_name_to_index,
            const uint32_t joint_count,
            const string& clip_name)
        {
            AnimationClip clip;
            clip.name = clip_name;

            const double ticks_per_second = anim->mTicksPerSecond > 0.0 ? anim->mTicksPerSecond : 25.0;
            clip.duration_seconds = static_cast<float>(anim->mDuration / ticks_per_second);
            clip.sample_rate      = static_cast<float>(ticks_per_second);
            clip.joint_count      = joint_count;

            // densify to uniform samples so runtime can index by time * sample_rate
            const uint32_t frame_count = max(
                2u,
                static_cast<uint32_t>(std::lround(static_cast<double>(clip.duration_seconds) * static_cast<double>(clip.sample_rate))) + 1u
            );
            // Samples span the complete clip, including a fractional final tick.
            // Runtime indexes by seconds * sample_rate, so use the actual spacing.
            if (clip.duration_seconds > 0.0f)
                clip.sample_rate = static_cast<float>(frame_count - 1) / clip.duration_seconds;

            // initialize base pose to identity, evaluate starts from skeleton bind
            clip.base_local_positions.resize(joint_count, Vector3::Zero);
            clip.base_local_rotations.resize(joint_count, Quaternion::Identity);
            clip.base_local_scales.resize(joint_count, Vector3::One);

            for (uint32_t ch = 0; ch < anim->mNumChannels; ++ch)
            {
                const aiNodeAnim* channel = anim->mChannels[ch];
                const string channel_name = channel->mNodeName.C_Str();
                auto it = bone_name_to_index.find(channel_name);
                if (it == bone_name_to_index.end())
                {
                    continue;
                }

                const uint32_t bone_index = it->second;
                clip.sampled_bones.push_back(bone_index);

                // position keys
                if (channel->mNumPositionKeys == 1)
                {
                    ConstantPosition cp;
                    cp.bone_index = bone_index;
                    cp.value      = to_vector3(channel->mPositionKeys[0].mValue);
                    clip.position_stream.constants.push_back(cp);
                    clip.base_local_positions[bone_index] = cp.value;
                }
                else if (channel->mNumPositionKeys > 1)
                {
                    AnimChannel ac;
                    ac.bone_index   = bone_index;
                    ac.first_sample = static_cast<uint32_t>(clip.position_stream.values.size());
                    ac.sample_count = frame_count;
                    clip.position_stream.channels.push_back(ac);

                    for (uint32_t frame = 0; frame < frame_count; ++frame)
                    {
                        const double time_ticks = frame_count > 1
                            ? (static_cast<double>(frame) / static_cast<double>(frame_count - 1)) * anim->mDuration
                            : 0.0;
                        clip.position_stream.values.push_back(
                            sample_vector_keys(channel->mPositionKeys, channel->mNumPositionKeys, time_ticks)
                        );
                    }

                    clip.base_local_positions[bone_index] = clip.position_stream.values[ac.first_sample];
                }

                // rotation keys
                if (channel->mNumRotationKeys == 1)
                {
                    ConstantRotation cr;
                    cr.bone_index = bone_index;
                    cr.value      = to_quaternion(channel->mRotationKeys[0].mValue);
                    clip.rotation_stream.constants.push_back(cr);
                    clip.base_local_rotations[bone_index] = cr.value;
                }
                else if (channel->mNumRotationKeys > 1)
                {
                    AnimChannel ac;
                    ac.bone_index   = bone_index;
                    ac.first_sample = static_cast<uint32_t>(clip.rotation_stream.values.size());
                    ac.sample_count = frame_count;
                    clip.rotation_stream.channels.push_back(ac);

                    for (uint32_t frame = 0; frame < frame_count; ++frame)
                    {
                        const double time_ticks = frame_count > 1
                            ? (static_cast<double>(frame) / static_cast<double>(frame_count - 1)) * anim->mDuration
                            : 0.0;
                        clip.rotation_stream.values.push_back(
                            sample_rotation_keys(channel->mRotationKeys, channel->mNumRotationKeys, time_ticks)
                        );
                    }

                    clip.base_local_rotations[bone_index] = clip.rotation_stream.values[ac.first_sample];
                }

                // scale keys
                if (channel->mNumScalingKeys == 1)
                {
                    ConstantScale cs;
                    cs.bone_index = bone_index;
                    cs.value      = to_vector3(channel->mScalingKeys[0].mValue);
                    clip.scale_stream.constants.push_back(cs);
                    clip.base_local_scales[bone_index] = cs.value;
                }
                else if (channel->mNumScalingKeys > 1)
                {
                    AnimChannel ac;
                    ac.bone_index   = bone_index;
                    ac.first_sample = static_cast<uint32_t>(clip.scale_stream.values.size());
                    ac.sample_count = frame_count;
                    clip.scale_stream.channels.push_back(ac);

                    for (uint32_t frame = 0; frame < frame_count; ++frame)
                    {
                        const double time_ticks = frame_count > 1
                            ? (static_cast<double>(frame) / static_cast<double>(frame_count - 1)) * anim->mDuration
                            : 0.0;
                        clip.scale_stream.values.push_back(
                            sample_vector_keys(channel->mScalingKeys, channel->mNumScalingKeys, time_ticks)
                        );
                    }

                    clip.base_local_scales[bone_index] = clip.scale_stream.values[ac.first_sample];
                }
            }

            return clip;
        }

        // parallel index processing for large meshes
        void process_indices_parallel(
            const aiMesh* assimp_mesh,
            vector<uint32_t>& indices
        )
        {
            const uint32_t face_count = assimp_mesh->mNumFaces;
            const uint32_t index_count = face_count * 3;
            indices.resize(index_count);

            constexpr uint32_t parallel_threshold = 5000;

            if (face_count >= parallel_threshold)
            {
                ThreadPool::ParallelLoop([&](uint32_t start, uint32_t end)
                {
                    for (uint32_t face_index = start; face_index < end; face_index++)
                    {
                        const aiFace& face           = assimp_mesh->mFaces[face_index];
                        const uint32_t indices_index = face_index * 3;
                        indices[indices_index + 0]   = face.mIndices[0];
                        indices[indices_index + 1]   = face.mIndices[1];
                        indices[indices_index + 2]   = face.mIndices[2];
                    }
                }, face_count);
            }
            else
            {
                for (uint32_t face_index = 0; face_index < face_count; face_index++)
                {
                    const aiFace& face           = assimp_mesh->mFaces[face_index];
                    const uint32_t indices_index = face_index * 3;
                    indices[indices_index + 0]   = face.mIndices[0];
                    indices[indices_index + 1]   = face.mIndices[1];
                    indices[indices_index + 2]   = face.mIndices[2];
                }
            }
        }
    }

    namespace
    {
        struct CachedImportNode
        {
            uint32_t parent         = UINT32_MAX;
            uint32_t name_offset    = 0;
            uint32_t name_length    = 0;
            uint32_t sub_mesh_index = UINT32_MAX;
            uint32_t mat_offset     = 0;
            uint32_t mat_length     = 0;
            Vector3 position        = Vector3::Zero;
            Quaternion rotation     = Quaternion::Identity;
            Vector3 scale           = Vector3::One;
        };

        bool compute_import_cache_key(const string& file_path, const string& model_directory, uint32_t mesh_flags, uint64_t& out_key)
        {
            error_code ec;
            const auto source_size  = filesystem::file_size(file_path, ec);
            if (ec) return false;
            const auto source_mtime = filesystem::last_write_time(file_path, ec).time_since_epoch().count();
            if (ec) return false;

            string rel = FileSystem::GetRelativePath(file_path);
            for (char& c : rel)
            {
                if (c == '\\') c = '/';
                else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
            }

            generated_cache::Hash h;
            h.Add(uint32_t(1)); // imported_models cache format version
            h.Add(sizeof(CachedImportNode));
            h.Add(sizeof(RHI_Vertex_PosTexNorTan));
            h.Add(sizeof(GeometryRange));
            h.Add(sizeof(Sb_MeshletBounds));
            h.Add(GeometryPage::max_corners);
            h.Add(rel);
            h.Add(mesh_flags & ~static_cast<uint32_t>(MeshFlags::ImportBackground));
            h.Add(static_cast<uint64_t>(source_size));
            h.Add(static_cast<int64_t>(source_mtime));

            // Include companion binary/material definition files (.bin for .gltf, .mtl for .obj)
            // so editing external buffers automatically invalidates the cached import.
            string ext = FileSystem::GetExtensionFromFilePath(file_path);
            for (char& c : ext) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
            if ((ext == ".gltf" || ext == ".obj") && !model_directory.empty())
            {
                const char* companion_ext = (ext == ".gltf") ? ".bin" : ".mtl";
                vector<string> companions;
                for (const auto& entry : filesystem::directory_iterator(model_directory, ec))
                {
                    if (ec) break;
                    if (!entry.is_regular_file(ec)) continue;
                    string entry_ext = entry.path().extension().string();
                    for (char& c : entry_ext) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
                    if (entry_ext == companion_ext) companions.push_back(entry.path().string());
                }
                sort(companions.begin(), companions.end());
                h.Add(static_cast<uint64_t>(companions.size()));
                for (const string& comp : companions)
                {
                    const auto comp_size  = filesystem::file_size(comp, ec);
                    const auto comp_mtime = filesystem::last_write_time(comp, ec).time_since_epoch().count();
                    if (ec) return false;
                    h.Add(filesystem::path(comp).filename().string());
                    h.Add(static_cast<uint64_t>(comp_size));
                    h.Add(static_cast<int64_t>(comp_mtime));
                }
            }

            out_key = h.value;
            return true;
        }

        bool read_cached_nodes(const string& resources, uint64_t key, filesystem::path& mesh_path,
                               vector<CachedImportNode>& nodes, vector<char>& strings)
        {
            if (resources.empty()) return false;
            const auto meta_path = generated_cache::Path(resources, "imported_models", key);
            mesh_path = meta_path;
            mesh_path.replace_extension(".mesh");

            error_code ec;
            if (!filesystem::is_regular_file(mesh_path, ec) || ec) return false;

            if (!generated_cache::Load(meta_path, key, nodes, strings) || nodes.empty()) return false;
            for (size_t i = 0; i < nodes.size(); ++i)
            {
                const auto& n = nodes[i];
                if (i == 0 && n.parent != UINT32_MAX) return false;
                if (i > 0 && n.parent >= i) return false;
                if (uint64_t(n.name_offset) + n.name_length > strings.size()) return false;
                if (uint64_t(n.mat_offset) + n.mat_length > strings.size()) return false;
            }
            return true;
        }

        bool try_load_cached_import(Mesh* mesh_in, const string& model_name, const string& resources, uint64_t key, World::EntityBatch& entity_batch)
        {
            filesystem::path mesh_path;
            vector<CachedImportNode> nodes;
            vector<char> strings;
            if (!read_cached_nodes(resources, key, mesh_path, nodes, strings)) return false;

            // Validate metadata and pre-load all referenced materials before touching the scene.
            unordered_map<string, shared_ptr<Material>> loaded_materials;
            for (const auto& n : nodes)
            {
                if (n.mat_length > 0)
                {
                    string mat_path(strings.data() + n.mat_offset, n.mat_length);
                    if (loaded_materials.find(mat_path) == loaded_materials.end())
                    {
                        if (!FileSystem::IsFile(mat_path)) return false;
                        shared_ptr<Material> mat = ResourceCache::Load<Material>(mat_path);
                        if (!mat) return false;
                        loaded_materials.emplace(move(mat_path), move(mat));
                    }
                }
            }

            uint32_t version = 0;
            if (!mesh_in->LoadNativeCpu(mesh_path.string(), &version) || version < 8 || mesh_in->GetSubMeshCount() == 0)
            {
                return false;
            }

            const uint32_t submesh_count = mesh_in->GetSubMeshCount();
            for (const auto& n : nodes)
            {
                if (n.sub_mesh_index != UINT32_MAX && n.sub_mesh_index >= submesh_count)
                {
                    return false;
                }
            }

            mesh_in->SetObjectName(model_name);
            vector<Entity*> entities(nodes.size(), nullptr);
            for (size_t i = 0; i < nodes.size(); ++i)
            {
                const auto& n = nodes[i];
                Entity* entity = World::CreateEntity();
                entities[i] = entity;
                if (i == 0)
                {
                    mesh_in->SetRootEntity(entity);
                    entity->SetActive(false);
                }
                entity->SetObjectName(string(strings.data() + n.name_offset, n.name_length));
                entity->SetParent(n.parent == UINT32_MAX ? nullptr : entities[n.parent]);
                entity->SetPositionLocal(n.position);
                entity->SetRotationLocal(n.rotation);
                entity->SetScaleLocal(n.scale);
                if (n.sub_mesh_index != UINT32_MAX)
                {
                    Render* render = entity->AddComponent<Render>();
                    render->SetMesh(mesh_in, n.sub_mesh_index);
                    if (n.mat_length > 0)
                    {
                        string mat_path(strings.data() + n.mat_offset, n.mat_length);
                        render->SetMaterial(loaded_materials.at(mat_path));
                    }
                }
            }

            mesh_in->CreateGpuBuffers();
            mesh_in->GetRootEntity()->SetActive(true);
            entity_batch.Commit();
            return true;
        }

        void save_cached_import(Mesh* mesh_in, const string& resources, uint64_t key)
        {
            if (resources.empty() || !mesh_in || !mesh_in->GetRootEntity() || mesh_in->GetSubMeshCount() == 0) return;
            if (mesh_in->GetSkeleton() || !mesh_in->GetAnimationClips().empty()) return;

            vector<CachedImportNode> nodes;
            vector<char> strings;
            bool valid = true;

            auto append_str = [&](const string& s, uint32_t& offset, uint32_t& length)
            {
                offset = static_cast<uint32_t>(strings.size());
                length = static_cast<uint32_t>(s.size());
                strings.insert(strings.end(), s.begin(), s.end());
            };

            function<void(Entity*, uint32_t)> visit = [&](Entity* entity, uint32_t parent)
            {
                if (!valid || !entity) return;
                if (entity->GetComponent<Light>())
                {
                    valid = false;
                    return;
                }

                CachedImportNode node;
                node.parent   = parent;
                node.position = entity->GetPositionLocal();
                node.rotation = entity->GetRotationLocal();
                node.scale    = entity->GetScaleLocal();
                append_str(entity->GetObjectName(), node.name_offset, node.name_length);

                if (Render* render = entity->GetComponent<Render>())
                {
                    node.sub_mesh_index = render->GetSubMeshIndex();
                    if (Material* mat = render->GetMaterial())
                    {
                        const string mat_path = mat->GetResourceFilePath();
                        if (mat_path.empty() || !FileSystem::IsFile(mat_path))
                        {
                            valid = false;
                            return;
                        }
                        append_str(mat_path, node.mat_offset, node.mat_length);
                    }
                }

                const uint32_t index = static_cast<uint32_t>(nodes.size());
                nodes.push_back(node);
                for (Entity* child : entity->GetChildren())
                {
                    visit(child, index);
                }
            };

            visit(mesh_in->GetRootEntity(), UINT32_MAX);
            if (!valid || nodes.empty()) return;

            const auto meta_path = generated_cache::Path(resources, "imported_models", key);
            auto mesh_path = meta_path;
            mesh_path.replace_extension(".mesh");

            error_code ec;
            filesystem::create_directories(meta_path.parent_path(), ec);
            if (ec) return;

            // Write the native .mesh sidecar before the metadata .bin so any reader
            // seeing a valid .bin is guaranteed to find a completed .mesh alongside it.
            mesh_in->SaveToFile(mesh_path.string());
            if (!filesystem::is_regular_file(mesh_path, ec) || ec) return;
            generated_cache::Save(meta_path, key, nodes, strings);
        }
    }

    // Feed the world loader's existing queue so one large model doesn't import
    // all its materials on a single worker while the rest of the pool waits.
    vector<string> ModelImporter::GetCachedMaterials(const string& file_path, uint32_t flags)
    {
        uint64_t key = 0;
        if ((flags & static_cast<uint32_t>(MeshFlags::PostProcessSkipCache)) ||
            !compute_import_cache_key(file_path, FileSystem::GetDirectoryFromFilePath(file_path), flags, key))
            return {};
        filesystem::path mesh_path;
        vector<CachedImportNode> nodes;
        vector<char> strings;
        if (!read_cached_nodes(World::GetResourceDirectory(), key, mesh_path, nodes, strings)) return {};
        vector<string> paths;
        for (const auto& n : nodes)
            if (n.mat_length) paths.emplace_back(strings.data() + n.mat_offset, n.mat_length);
        return paths;
    }

    bool ModelImporter::Load(Mesh* mesh_in, const string& file_path)
    {
        World::EntityBatch entity_batch;
        SP_ASSERT_MSG(mesh_in != nullptr, "Invalid parameter");

        if (!FileSystem::IsFile(file_path))
        {
            SP_LOG_ERROR("Provided file path doesn't point to an existing file");
            return false;
        }

        // initialize import context
        // background preloads during play (player body, traffic, pedestrians) must not put the engine into loading
        const bool is_background_import =
            (mesh_in->GetFlags() & static_cast<uint32_t>(MeshFlags::ImportBackground)) != 0 ||
            (Engine::IsFlagSet(EngineMode::Playing) && !ProgressTracker::IsLoading(ProgressType::World));
        ImportContext ctx;
        ctx.progress = ProgressTracker::Begin(ProgressType::ModelImporter,
            FileSystem::GetFileNameFromFilePath(file_path), "Reading model",
            is_background_import ? ProgressMode::Background : ProgressMode::Loading);
        ctx.file_path       = file_path;
        ctx.model_name      = FileSystem::ToSnakeCase(
            FileSystem::GetFileNameWithoutExtensionFromFilePath(file_path)
        );
        ctx.model_directory = FileSystem::GetDirectoryFromFilePath(file_path);
        ctx.mesh            = mesh_in;

        const string world_resources = World::GetResourceDirectory();
        uint64_t import_cache_key = 0;
        const bool can_cache_import = !world_resources.empty() &&
            !(mesh_in->GetFlags() & static_cast<uint32_t>(MeshFlags::PostProcessSkipCache)) &&
            compute_import_cache_key(file_path, ctx.model_directory, mesh_in->GetFlags(), import_cache_key);
        if (can_cache_import && try_load_cached_import(mesh_in, ctx.model_name, world_resources, import_cache_key, entity_batch))
        {
            return true;
        }

        // set up the importer
        Importer importer;
        {
            // remove points and lines
            importer.SetPropertyInteger(AI_CONFIG_PP_SBP_REMOVE, aiPrimitiveType_LINE | aiPrimitiveType_POINT);

            // remove cameras
            importer.SetPropertyInteger(AI_CONFIG_PP_RVC_FLAGS, aiComponent_CAMERAS);

            // enable progress tracking
            importer.SetPropertyBool(AI_CONFIG_GLOB_MEASURE_TIME, true);
            importer.SetProgressHandler(new AssimpProgress(ctx.progress));
        }

        // import flags
        uint32_t import_flags = 0;
        {
            import_flags |= aiProcess_ValidateDataStructure;
            import_flags |= aiProcess_Triangulate;
            import_flags |= aiProcess_SortByPType;

            // switch to engine conventions
            import_flags |= aiProcess_MakeLeftHanded;
            import_flags |= aiProcess_FlipUVs;
            import_flags |= aiProcess_FlipWindingOrder;

            // generate missing normals or uvs
            import_flags |= aiProcess_CalcTangentSpace;
            import_flags |= aiProcess_GenUVCoords;

            // Assimp preserves supplied normals. Normals are optional in glTF too.
            if (ctx.mesh->GetFlags() & static_cast<uint32_t>(MeshFlags::ImportGenerateSmoothNormals))
            {
                import_flags |= aiProcess_GenSmoothNormals;
            }
            else
            {
                import_flags |= aiProcess_GenNormals;
            }

            // limit bone weights to 4 per vertex
            import_flags |= aiProcess_LimitBoneWeights;

            // Combining is deferred until we know whether the scene is animated.

            // aiProcess_JoinIdenticalVertices is deliberately off, meshoptimizer welds identical vertices faster in optimize()
            if (ctx.mesh->GetFlags() & static_cast<uint32_t>(MeshFlags::ImportRemoveRedundantData))
            {
                import_flags |= aiProcess_RemoveRedundantMaterials;
                import_flags |= aiProcess_FindDegenerates;
                import_flags |= aiProcess_FindInvalidData;
                import_flags |= aiProcess_FindInstances;
            }
        }


        // read the 3d model file from drive
        ctx.scene = importer.ReadFile(file_path, import_flags);
        if (ctx.scene && ctx.scene->mRootNode) warn_dense_nodes(ctx);
        if (ctx.scene && (ctx.mesh->GetFlags() & static_cast<uint32_t>(MeshFlags::ImportCombineMeshes)))
        {
            bool has_bones = false;
            for (uint32_t i = 0; i < ctx.scene->mNumMeshes; ++i)
                has_bones |= ctx.scene->mMeshes[i]->HasBones();
            // PreTransformVertices removes animation and skinning information.
            if (!has_bones && !ctx.scene->HasAnimations())
                ctx.scene = importer.ApplyPostProcessing(aiProcess_OptimizeMeshes | aiProcess_PreTransformVertices);
        }
        if (ctx.scene && ctx.scene->mRootNode)
        {
            ctx.mesh->SetObjectName(ctx.model_name);
            // extract skeleton before parsing nodes so bone indices are available during mesh parsing
            ParseSkeleton(ctx);

            ctx.progress.SetStep("Building scene hierarchy");

            // recursively parse nodes (sequential, just creates entities and collects mesh jobs)
            ParseNode(ctx, ctx.scene->mRootNode);

            // sub-mesh slots are reserved up front so each parallel ParseMesh writes a deterministic index
            if (!ctx.mesh_jobs.empty())
            {
                const uint32_t mesh_job_count = static_cast<uint32_t>(ctx.mesh_jobs.size());
                ctx.progress.SetStep("Building mesh geometry");
                ctx.mesh->ReserveSubMeshes(mesh_job_count);
                // Start expensive meshes first and claim work dynamically, avoiding
                // a long tail when one worker's chunk contains all the large meshes.
                vector<uint32_t> work_order(mesh_job_count);
                for (uint32_t i = 0; i < mesh_job_count; ++i) work_order[i] = i;
                stable_sort(work_order.begin(), work_order.end(), [&ctx](uint32_t a, uint32_t b)
                {
                    return ctx.mesh_jobs[a].assimp_mesh->mNumFaces > ctx.mesh_jobs[b].assimp_mesh->mNumFaces;
                });
                for (const MeshJob& job : ctx.mesh_jobs)
                {
                    const uint32_t index = job.assimp_mesh->mMaterialIndex;
                    if (index >= ctx.scene->mNumMaterials) continue;
                    auto [it, inserted] = ctx.materials.try_emplace(index);
                    if (inserted) it->second = load_material(ctx, ctx.scene->mMaterials[index], index);
                }
                atomic<uint32_t> next_job{0};
                atomic<uint32_t> completed_jobs{0};
                auto process_jobs = [&](uint32_t, uint32_t)
                {
                    for (;;)
                    {
                        const uint32_t index = next_job.fetch_add(1, memory_order_relaxed);
                        if (index >= mesh_job_count) break;
                        const MeshJob& job = ctx.mesh_jobs[work_order[index]];
                        ParseMesh(ctx, job.assimp_mesh, job.sub_mesh_index);
                        ctx.progress.SetFraction(static_cast<float>(completed_jobs.fetch_add(1) + 1) / static_cast<float>(mesh_job_count));
                    }
                };
                // A single large mesh can use the inner vertex/index parallel loops.
                if (mesh_job_count == 1) process_jobs(0, 1);
                else ThreadPool::ParallelLoop(process_jobs, mesh_job_count);

                // Finalize shared state after all appends. Read the actual LOD 0
                // offset; other meshes may have appended their LODs in between.
                ctx.progress.SetStep("Loading materials and skinning");
                for (MeshJob& job : ctx.mesh_jobs)
                {
                    if (job.skin.vertex_count != 0)
                    {
                        if (!ctx.mesh->GetSkeletalMeshBinding())
                            ctx.mesh->SetSkeletalMeshBinding(make_unique<SkeletalMeshBinding>());
                        job.skin.vertex_input_offset = ctx.mesh->GetSubMesh(job.sub_mesh_index).root.vertex_offset;
                        ctx.mesh->GetSkeletalMeshBinding()->AddSection(move(job.skin));
                    }

                    shared_ptr<Material> material;
                    const uint32_t material_index = job.assimp_mesh->mMaterialIndex;
                    if (material_index < ctx.scene->mNumMaterials)
                    {
                        material = ctx.materials.at(material_index);
                    }
                    for (Entity* entity : job.entities)
                    {
                        Render* render = entity->AddComponent<Render>();
                        render->SetMesh(ctx.mesh, job.sub_mesh_index);
                        if (material) render->SetMaterial(material);
                    }
                }
            }

            // extract animation clips
            ctx.progress.SetStep("Building animation clips");
            ParseAnimations(ctx);

            if (can_cache_import)
            {
                save_cached_import(ctx.mesh, world_resources, import_cache_key);
            }

            // update model geometry
            ctx.progress.SetStep("Uploading geometry to GPU");
            ctx.mesh->CreateGpuBuffers();

            // make the root entity active since it's now thread-safe
            ctx.mesh->GetRootEntity()->SetActive(true);
        }
        else
        {
            SP_LOG_ERROR("%s", importer.GetErrorString());
        }

        // Importer and progress are released by their scope guards, including on exceptions.
        const bool success = ctx.scene && ctx.scene->mRootNode;
        if (success) entity_batch.Commit();
        return success;
    }

    void ModelImporter::ParseNode(ImportContext& ctx, const aiNode* node, Entity* parent_entity)
    {
        // create an entity that will match this node
        Entity* entity = World::CreateEntity();

        // set root entity to mesh
        const bool is_root_node = parent_entity == nullptr;
        if (is_root_node)
        {
            ctx.mesh->SetRootEntity(entity);
            entity->SetActive(false);
        }

        // name the entity
        const string node_name = is_root_node ? ctx.model_name : node->mName.C_Str();
        entity->SetObjectName(node_name);

        // update progress tracking
        ctx.progress.SetDetail(entity->GetObjectName());

        // set parent
        entity->SetParent(parent_entity);

        // apply node transformation
        set_entity_transform(node, entity);

        // mesh components
        if (node->mNumMeshes > 0)
        {
            ParseNodeMeshes(ctx, node, entity);
        }

        // light component
        if (ctx.mesh->GetFlags() & static_cast<uint32_t>(MeshFlags::ImportLights))
        {
            ParseNodeLight(ctx, node, entity);
        }

        // children nodes
        for (uint32_t i = 0; i < node->mNumChildren; i++)
        {
            ParseNode(ctx, node->mChildren[i], entity);
        }

    }

    void ModelImporter::ParseNodeMeshes(ImportContext& ctx, const aiNode* assimp_node, Entity* node_entity)
    {
        SP_ASSERT_MSG(assimp_node->mNumMeshes != 0, "No meshes to process");

        for (uint32_t i = 0; i < assimp_node->mNumMeshes; i++)
        {
            Entity* entity     = node_entity;
            aiMesh* node_mesh  = ctx.scene->mMeshes[assimp_node->mMeshes[i]];
            string node_name   = assimp_node->mName.C_Str();

            // if this node has more than one mesh, create an entity for each
            if (assimp_node->mNumMeshes > 1)
            {
                entity = World::CreateEntity();
                entity->SetParent(node_entity);
                node_name += "_" + to_string(i + 1);
            }

            if (entity != ctx.mesh->GetRootEntity()) entity->SetObjectName(node_name);

            // collect the job, ParseMesh runs later in parallel after the tree walk completes,
            // the sub-mesh index is assigned here from the current jobs count so it's deterministic and matches assimp's traversal order
            auto [it, inserted] = ctx.mesh_to_job.try_emplace(node_mesh, static_cast<uint32_t>(ctx.mesh_jobs.size()));
            if (inserted) ctx.mesh_jobs.push_back({ node_mesh, {}, it->second });
            ctx.mesh_jobs[it->second].entities.push_back(entity);
        }
    }

    void ModelImporter::ParseNodeLight(ImportContext& ctx, const aiNode* node, Entity* new_entity)
    {
        for (uint32_t i = 0; i < ctx.scene->mNumLights; i++)
        {
            if (ctx.scene->mLights[i]->mName == node->mName)
            {
                const aiLight* light_assimp = ctx.scene->mLights[i];

                Light* light = new_entity->AddComponent<Light>();

                // disable shadows (to avoid tanking the framerate)
                light->SetFlag(LightFlags::Shadows, false);
                light->SetFlag(LightFlags::Volumetric, false);

                // type first so constructor side effects do not leave an infinite/max bbox
                switch (light_assimp->mType)
                {
                    case aiLightSource_DIRECTIONAL:
                        light->SetLightType(LightType::Directional);
                        break;
                    case aiLightSource_POINT:
                    case aiLightSource_AREA:
                        light->SetLightType(LightType::Point);
                        break;
                    case aiLightSource_SPOT:
                        light->SetLightType(LightType::Spot);
                        break;
                    default:
                        light->SetLightType(LightType::Point);
                        break;
                }

                // local transform, only orient lights that have a meaningful direction
                light->GetEntity()->SetPositionLocal(to_vector3(light_assimp->mPosition));
                if (light_assimp->mType == aiLightSource_DIRECTIONAL || light_assimp->mType == aiLightSource_SPOT)
                {
                    const Vector3 direction = to_vector3(light_assimp->mDirection);
                    if (direction.LengthSquared() > epsilon)
                    {
                        light->GetEntity()->SetRotationLocal(Quaternion::FromLookRotation(direction));
                    }
                }

                // color
                light->SetColor(to_color(light_assimp->mColorDiffuse));
            }
        }
    }

    void ModelImporter::ParseMesh(ImportContext& ctx, aiMesh* assimp_mesh, const uint32_t sub_mesh_index)
    {
        SP_ASSERT(assimp_mesh != nullptr);
        vector<RHI_Vertex_PosTexNorTan> vertices;
        vector<uint32_t> indices;
        process_vertices_parallel(assimp_mesh, vertices);
        process_indices_parallel(assimp_mesh, indices);

        if (vertices.empty() || indices.empty()) return;
        if (assimp_mesh->HasBones() && !ctx.bone_name_to_index.empty())
        {
            auto& skin = ctx.mesh_jobs[sub_mesh_index].skin;
            extract_bone_weights(assimp_mesh, ctx.bone_name_to_index, sub_mesh_index, skin);
            // Assimp leaves vertices split by face. Weld the packed attributes and
            // all four influences together so seams and animated poses stay exact.
            meshopt_Stream streams[] = {
                { vertices.data(), sizeof(vertices[0]), sizeof(vertices[0]) },
                { skin.influences.data(), sizeof(skin.influences[0]), sizeof(skin.influences[0]) }
            };
            vector<uint32_t> remap(vertices.size());
            const size_t count = meshopt_generateVertexRemapMulti(remap.data(), indices.data(), indices.size(),
                vertices.size(), streams, 2);
            if (count < vertices.size())
            {
                meshopt_remapIndexBuffer(indices.data(), indices.data(), indices.size(), remap.data());
                meshopt_remapVertexBuffer(vertices.data(), vertices.data(), vertices.size(), sizeof(vertices[0]), remap.data());
                meshopt_remapVertexBuffer(skin.influences.data(), skin.influences.data(), skin.influences.size(),
                    sizeof(skin.influences[0]), remap.data());
                vertices.resize(count);
                skin.influences.resize(count);
                skin.vertex_count = static_cast<uint32_t>(count);
            }
        }
        // Small rigid parts such as tires can arrive with more triangles than
        // an entire vehicle. Preserve seams and bound the error at the finest
        // resolution before the same surface feeds streaming and ray tracing.
        const bool preserve_source = (ctx.mesh->GetFlags() & static_cast<uint32_t>(MeshFlags::PreserveSourceGeometry)) != 0;
        if (!preserve_source && !ctx.mesh->GetSkeleton() && !assimp_mesh->mNumAnimMeshes && indices.size() >= 25000u * 3u)
        {
            const BoundingBox local(vertices.data(), static_cast<uint32_t>(vertices.size()));
            const auto& owners = ctx.mesh_jobs[sub_mesh_index].entities;
            const bool small = !owners.empty() && all_of(owners.begin(), owners.end(), [&](Entity* owner)
            {
                const Vector3 size = (local * owner->GetMatrix()).GetSize();
                return max({size.x, size.y, size.z}) <= 1.0f;
            });
            if (small)
            {
                geometry_processing::weld_and_optimize(vertices, indices);
                geometry_processing::simplify(indices, vertices, 4096u * 3u, true, false, false, 0.00035f);
            }
        }
        if (preserve_source && !ctx.mesh->GetSkeleton() && !assimp_mesh->mNumAnimMeshes)
        {
            // A raster hit and a ray leaving it must agree on the surface of a preserved scan.
            if (ctx.mesh->GetFlags() & static_cast<uint32_t>(MeshFlags::PostProcessOptimize))
                geometry_processing::weld_and_optimize(vertices, indices);
            ctx.mesh->AddResidentGeometry(vertices, indices, sub_mesh_index);
        }
        else
        {
            ctx.mesh->AddGeometry(vertices, indices, sub_mesh_index);
        }
    }

    void ModelImporter::ParseSkeleton(ImportContext& ctx)
    {
        // check if any mesh has bones
        bool has_bones = false;
        for (uint32_t i = 0; i < ctx.scene->mNumMeshes; ++i)
        {
            if (ctx.scene->mMeshes[i]->mNumBones > 0)
            {
                has_bones = true;
                break;
            }
        }

        if (!has_bones)
        {
            return;
        }

        // build the skeleton and populate the bone name map (same indices)
        shared_ptr<Skeleton> skeleton = build_skeleton(ctx.scene, ctx.bone_name_to_index);
        if (!skeleton)
        {
            return;
        }

        ctx.mesh->SetSkeleton(skeleton);
    }

    void ModelImporter::ParseAnimations(ImportContext& ctx)
    {
        if (!ctx.scene->mAnimations || ctx.scene->mNumAnimations == 0)
        {
            return;
        }

        if (ctx.bone_name_to_index.empty())
        {
            return;
        }

        const uint32_t joint_count = static_cast<uint32_t>(ctx.bone_name_to_index.size());

        for (uint32_t i = 0; i < ctx.scene->mNumAnimations; ++i)
        {
            const aiAnimation* anim = ctx.scene->mAnimations[i];
            const string anim_name = anim->mName.length > 0 ? anim->mName.C_Str() : ("animation_" + to_string(i));
            AnimationClip clip = convert_animation(anim, ctx.bone_name_to_index, joint_count, anim_name);

            ctx.mesh->AddAnimationClip(move(clip));
        }

        SP_LOG_INFO("Loaded %u animation clip(s)", ctx.scene->mNumAnimations);
    }
}
