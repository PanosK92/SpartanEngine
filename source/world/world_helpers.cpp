/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============================
#include "pch.h"
#include "world_helpers.h"
#include "../profiling/profiler.h"
#include "world.h"
#include "entity.h"
#include "prefab.h"
#include "../../third_party/pugixml/pugixml.hpp"
#include "components/render.h"
#include "components/physics.h"
#include "components/terrain.h"
#include "components/terrain_common.h"
#include "components/camera.h"
#include "terrain/terrain_habitat.h"
#include "terrain/river_network.h"
#include "../core/thread_pool.h"
#include <cstring>
#include <future>
#include <numeric>
#include <random>
#include "../core/stopwatch.h"
#include "../rendering/renderer.h"
#include "../rendering/materials/material.h"
#include "../rendering/resources/geometry_buffer.h"
#include "../resource/resource_cache.h"
#include "../geometry/generated_cache.h"
#include "../geometry/mesh.h"
#include "../geometry/geometry_generation.h"
#include "../geometry/geometry_processing.h"
#include "../rhi/texture.h"
//==========================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        // long lived meshes and materials owned by the builders, kept alive beyond any single entity
        // procedural grass references a mesh and material from renderer state rather than a render component
        vector<shared_ptr<Mesh>> builder_meshes;
        vector<shared_ptr<Material>> builder_materials;

        // spawned props carry this, the mesh prototypes they are cloned from never do
        const char* terrain_prop_tag = "terrain_prop";
        // the variant root of every tree layer, each instance under it is one tree that can be knocked over
        const char* terrain_tree_tag = "terrain_tree";

        bool is_terrain_prop_name(const string& name)
        {
            return name == "tree" || name == "rock" || name == "flower";
        }

        // stops at the first match, removal already takes the descendants with it
        //
        // the name test is only trusted inside a terrain subtree, the tree and rock mesh prototypes sit
        // at world root under the same names and deleting one of those would take the source with it
        void collect_terrain_prop_roots(Entity* entity, bool inside_terrain, vector<Entity*>& out)
        {
            if (!entity)
            {
                return;
            }

            if (entity->HasTag(terrain_prop_tag) ||
                (inside_terrain && is_terrain_prop_name(entity->GetObjectName())))
            {
                out.push_back(entity);
                return;
            }

            inside_terrain = inside_terrain || entity->GetComponent<Terrain>() != nullptr;

            for (Entity* child : entity->GetChildren())
            {
                collect_terrain_prop_roots(child, inside_terrain, out);
            }
        }
    }

    // props are tile children now, so tile teardown takes them with it, but a world saved before that
    // holds prop roots parked elsewhere in the hierarchy, this sweeps the whole world so a regenerate
    // can never inherit a stale set
    //
    // the walk goes through the scene graph rather than World::GetEntities, that list does not include
    // entities created this frame and props spawned by a previous generate can still be sitting in it
    void WorldHelpers::RemoveTerrainProps()
    {
        vector<Entity*> roots;
        World::GetRootEntities(roots);

        vector<Entity*> doomed;
        doomed.reserve(64);
        for (Entity* root : roots)
        {
            collect_terrain_prop_roots(root, false, doomed);
        }

        for (Entity* entity : doomed)
        {
            World::RemoveEntity(entity);
        }

        // grass and micro detail have no entities to sweep, they are renderer passes fed by the height
        // map and the prop mask, so removing props has to turn them off or they keep drawing over bare terrain
        Renderer::DisableGpuScatter();

        if (!doomed.empty())
        {
            SP_LOG_INFO("biome props: removed %zu stale prop roots", doomed.size());
        }
    }

    namespace
    {
        // generated foliage meshes and folder materials, cached so a respawn does not rebuild them
        unordered_map<string, shared_ptr<Mesh>> builtin_meshes;

        // prefab scatter paths, the mesh its parts render and the id of the prototype that carries them
        unordered_map<string, pair<Mesh*, uint64_t>> prefab_meshes;
        // Scatter keeps render parts only. Retain the authored trunk dimensions
        // before removing the prefab's standalone physics node.
        unordered_map<uint64_t, Vector3> trunk_capsules;
        unordered_map<string, shared_ptr<Material>> scatter_materials;

        shared_ptr<Mesh> build_grass_blade_mesh()
        {
            shared_ptr<Mesh> mesh = make_shared<Mesh>();
            mesh->SetObjectName("grass_blade");
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);

            vector<RHI_Vertex_PosTexNorTan> vertices;
            vector<uint32_t> indices;
            geometry_generation::generate_foliage_grass_blade(&vertices, &indices, 6);
            mesh->ReserveSubMeshes(2);
            mesh->AddVirtualGeometry(vertices, indices, 0, true);

            // the mid distance blade, half the segments of the one above
            // the grass mesh shader switches a group of blades to it past r.grass_lod_distance, see grass_mesh.hlsl
            vector<RHI_Vertex_PosTexNorTan> vertices_mid;
            vector<uint32_t> indices_mid;
            geometry_generation::generate_foliage_grass_blade(&vertices_mid, &indices_mid, 3);
            mesh->AddResidentGeometry(vertices_mid, indices_mid, 1);
            mesh->CreateGpuBuffers();

            return mesh;
        }

        // a stone chip, the smallest thing the gpu rings scatter, three lods because the near ring
        // carries thousands of them and the far ring only needs a silhouette
        shared_ptr<Mesh> build_pebble_mesh()
        {
            shared_ptr<Mesh> mesh = make_shared<Mesh>();
            mesh->SetObjectName("pebble");
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);

            vector<RHI_Vertex_PosTexNorTan> vertices;
            vector<uint32_t> indices;
            geometry_generation::generate_pebble(&vertices, &indices, 1, 7u);
            mesh->ReserveSubMeshes(1);
            mesh->AddVirtualGeometry(vertices, indices, 0, true);
            mesh->CreateGpuBuffers();

            return mesh;
        }

        shared_ptr<Mesh> build_flower_mesh()
        {
            shared_ptr<Mesh> mesh   = make_shared<Mesh>();
            const string cache_path = string("models/flower/standard_flower") + EXTENSION_MESH;
            if (FileSystem::Exists(cache_path))
            {
                mesh->LoadFromFile(cache_path);
            }
            if (mesh->GetVertexCount() > 0)
            {
                return mesh;
            }

            mesh->SetObjectName("flower");
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);

            vector<RHI_Vertex_PosTexNorTan> vertices;
            vector<uint32_t> indices;
            geometry_generation::generate_foliage_flower(&vertices, &indices, 3, 6, 3);
            mesh->ReserveSubMeshes(1);
            mesh->AddVirtualGeometry(vertices, indices, 0, true);
            mesh->SetResourceFilePath(cache_path);
            FileSystem::CreateDirectory_(FileSystem::GetDirectoryFromFilePath(cache_path));
            mesh->SaveToFile(cache_path);
            mesh->CreateGpuBuffers();

            return mesh;
        }

        uint32_t scatter_import_flags()
        {
            return Mesh::GetDefaultFlags() | static_cast<uint32_t>(MeshFlags::ImportCombineMeshes) |
                static_cast<uint32_t>(MeshFlags::PreserveSourceGeometry);
        }

        // Prefab templates edit shared prototype tables. Resolve those and the
        // built-in procedural meshes on the scene thread in authored order.
        template<typename Visitor>
        void visit_scatter_models(const string& primary, const string& variants, const Visitor& visit)
        {
            auto model = [&](string path)
            {
                const size_t first = path.find_first_not_of(" \t\r\n");
                if (first == string::npos) return;
                path = path.substr(first, path.find_last_not_of(" \t\r\n") - first + 1);
                if (path.rfind("builtin/", 0) != 0 && !FileSystem::IsEnginePrefabFile(path)) visit(path);
            };
            model(primary);
            size_t begin = 0;
            while (begin < variants.size())
            {
                const size_t end = variants.find(';', begin);
                model(variants.substr(begin, end == string::npos ? end : end - begin));
                if (end == string::npos) break;
                begin = end + 1;
            }
        }

        // builtin/ is one of the generated foliage meshes, anything else is an asset path
        Mesh* resolve_scatter_mesh(const string& path)
        {
            if (path.rfind("builtin/", 0) == 0)
            {
                auto it = builtin_meshes.find(path);
                if (it != builtin_meshes.end())
                {
                    return it->second.get();
                }

                shared_ptr<Mesh> mesh;
                if (path == "builtin/grass_blade")
                {
                    mesh = build_grass_blade_mesh();
                }
                else if (path == "builtin/flower")
                {
                    mesh = build_flower_mesh();
                }
                else if (path == "builtin/pebble")
                {
                    mesh = build_pebble_mesh();
                }

                if (!mesh)
                {
                    return nullptr;
                }

                builder_meshes.push_back(mesh);
                builtin_meshes[path] = mesh;

                return mesh.get();
            }

            // a prefab (the tree creator exports these) becomes the prototype of the mesh its parts render,
            // only the renderable parts survive, a collider child would spawn a body at every tile origin
            if (FileSystem::GetExtensionFromFilePath(path) == EXTENSION_PREFAB)
            {
                auto it = prefab_meshes.find(path);
                if (it != prefab_meshes.end())
                {
                    Entity* cached = World::GetEntityById(it->second.second);
                    if (cached && it->second.first->GetRootEntity() == cached)
                    {
                        return it->second.first;
                    }
                    prefab_meshes.erase(it);
                }

                Entity* prototype = World::CreateEntity();
                prototype->SetObjectName(FileSystem::GetFileNameWithoutExtensionFromFilePath(path));
                prototype->SetTransient(true);
                prototype->SetActive(false);
                if (!Prefab::LoadFromFile(path, prototype))
                {
                    World::RemoveEntity(prototype);
                    return nullptr;
                }

                Mesh* mesh = nullptr;
                vector<Entity*> doomed;
                for (Entity* child : prototype->GetChildren())
                {
                    Render* render = child->GetComponent<Render>();
                    if (!render || !render->GetMesh())
                    {
                        if (Physics* body = child->GetComponent<Physics>(); body && body->GetBodyType() == BodyType::Capsule && child->GetObjectName() == "trunk_collider")
                            trunk_capsules[prototype->GetObjectId()] = child->GetScaleLocal();
                        doomed.push_back(child);
                        continue;
                    }
                    if (!mesh)
                    {
                        mesh = render->GetMesh();
                    }
                }
                for (Entity* child : doomed)
                {
                    World::RemoveEntity(child);
                }
                if (prototype->GetComponent<Physics>())
                {
                    prototype->RemoveComponent<Physics>();
                }

                if (!mesh)
                {
                    World::RemoveEntity(prototype);
                    return nullptr;
                }

                mesh->SetRootEntity(prototype);
                prefab_meshes[path] = { mesh, prototype->GetObjectId() };
                return mesh;
            }

            shared_ptr<Mesh> mesh = ResourceCache::Load<Mesh>(path, scatter_import_flags());

            return mesh ? mesh.get() : nullptr;
        }

        // one material from a folder of conventionally named textures, the same convention the
        // surface layers use, this is how a scatter layer overrides whatever the asset imported
        shared_ptr<Material> resolve_folder_material(const string& folder)
        {
            auto it = scatter_materials.find(folder);
            if (it != scatter_materials.end())
            {
                return it->second;
            }

            const string base   = folder.back() == '/' ? folder : folder + "/";
            const string albedo = base + "albedo.png";
            if (!FileSystem::Exists(albedo))
            {
                SP_LOG_WARNING("terrain scatter: no albedo.png in %s", base.c_str());
                return nullptr;
            }

            shared_ptr<Material> material = make_shared<Material>();
            material->SetPersistent(false);
            material->SetTexture(MaterialTextureType::Color, albedo);

            auto optional_path = [&base](const char* file) -> string
            {
                const string path = base + file;
                return FileSystem::Exists(path) ? path : string{};
            };
            if (const string normal_path = optional_path("normal.png"); !normal_path.empty())
            {
                material->SetTexture(MaterialTextureType::Normal, normal_path);
            }
            if (const string alpha_path = optional_path("alpha_mask.png"); !alpha_path.empty())
            {
                material->SetTexture(MaterialTextureType::AlphaMask, alpha_path);
            }
            const string height = optional_path("height.png");
            material->SetPackedSources(
                0,
                optional_path("occlusion.png"),
                optional_path("roughness.png"),
                string{},
                height
            );

            string name        = base.substr(0, base.size() - 1);
            const size_t slash = name.find_last_of('/');
            if (slash != string::npos)
            {
                name = name.substr(slash + 1);
            }
            // The gravel chip uses one scan across a pebble. Keep its packed
            // relief below 1% of a UV tile, independent of the terrain layer.
            if (name == "gravel" && !height.empty())
            {
                material->SetProperty(MaterialProperty::Height, 0.12f);
            }
            material->SetObjectName(name);
            material->SetResourceName(name + string(EXTENSION_MATERIAL));

            scatter_materials[folder] = material;
            builder_materials.push_back(material);

            return material;
        }

        // the generated foliage meshes carry no imported material, they need the shader flags that
        // make a blade bend and a flower face the light
        shared_ptr<Material> resolve_builtin_material(const string& mesh_path)
        {
            auto it = scatter_materials.find(mesh_path);
            if (it != scatter_materials.end())
            {
                return it->second;
            }

            shared_ptr<Material> material = make_shared<Material>();
            material->SetPersistent(false);
            material->SetColor(Color::standard_white);
            material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));

            if (mesh_path == "builtin/grass_blade")
            {
                material->SetProperty(MaterialProperty::IsGrassBlade, 1.0f);
                material->SetProperty(MaterialProperty::IsFoliage, 1.0f);
                material->SetProperty(MaterialProperty::Roughness, 0.85f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.0f);
                material->SetProperty(MaterialProperty::Clearcoat_Roughness, 0.5f);
                material->SetProperty(MaterialProperty::SubsurfaceScattering, 0.55f);
                material->SetObjectName("grass_blade");
                material->SetResourceName("grass_blade" + string(EXTENSION_MATERIAL));
                material = ResourceCache::Cache(material);
            }
            else if (mesh_path == "builtin/pebble")
            {
                // a chip is a solid, none of the foliage flags apply, and it is only ever this grey
                // when the layer has no material folder to take its maps from
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::Back));
                material->SetProperty(MaterialProperty::Roughness, 0.82f);
                // stone is far darker than it looks, a light grey chip reads as painted plastic against
                // any ground, this is roughly the albedo of dry granite
                material->SetProperty(MaterialProperty::ColorR, 0.18f);
                material->SetProperty(MaterialProperty::ColorG, 0.17f);
                material->SetProperty(MaterialProperty::ColorB, 0.16f);
                material->SetObjectName("pebble");
                material->SetResourceName("pebble" + string(EXTENSION_MATERIAL));
            }
            else
            {
                material->SetProperty(MaterialProperty::IsFlower, 1.0f);
                material->SetProperty(MaterialProperty::IsFoliage, 1.0f);
                material->SetProperty(MaterialProperty::Roughness, 0.72f);
                material->SetProperty(MaterialProperty::Clearcoat, 0.0f);
                material->SetProperty(MaterialProperty::SubsurfaceScattering, 0.65f);
                material->SetObjectName("flower");
                material->SetResourceName("flower" + string(EXTENSION_MATERIAL));
            }

            scatter_materials[mesh_path] = material;
            builder_materials.push_back(material);

            return material;
        }

        // a cutout is what the importer bound, leaf detail and no collision follow that map
        bool is_foliage_material(Material* material)
        {
            // Solid modelled leaves need the same wind, translucency and collision
            // treatment as cutouts. Our asset convention explicitly names these.
            return material->GetProperty(MaterialProperty::IsFoliage) != 0.0f ||
                material->GetProperty(MaterialProperty::IsGrassBlade) != 0.0f ||
                material->GetProperty(MaterialProperty::IsFlower) != 0.0f ||
                material->HasTextureOfType(MaterialTextureType::AlphaMask) ||
                material->GetObjectName().find("_foliage") != string::npos;
        }

        BoundingBox scatter_mesh_bounds(Mesh* mesh)
        {
            // Scatter resets the imported node transforms; use the same raw submesh space here.
            BoundingBox bounds;
            for (uint32_t i = 0; i < mesh->GetSubMeshCount(); ++i)
            {
                const auto& sub = mesh->GetSubMesh(i);
                if (sub.HasGeometry()) bounds.Merge(sub.root.aabb);
            }
            return bounds;
        }

        uint32_t count_mesh_renderables(Entity* root)
        {
            if (!root)
            {
                return 1;
            }

            vector<Entity*> parts;
            parts.push_back(root);
            root->GetDescendants(&parts);

            uint32_t count = 0;
            for (Entity* part : parts)
            {
                Render* render = part->GetComponent<Render>();
                if (render && render->GetMesh())
                {
                    count++;
                }
            }

            return max(count, 1u);
        }

        vector<Mesh*> resolve_scatter_palette(Mesh* primary, const TerrainScatterLayer& layer)
        {
            vector<Mesh*> meshes = { primary };
            size_t begin = 0;
            while (begin < layer.mesh_variants.size())
            {
                const size_t end = layer.mesh_variants.find(';', begin);
                string path = layer.mesh_variants.substr(begin, end == string::npos ? end : end-begin);
                const size_t first = path.find_first_not_of(" \t\r\n");
                if (first != string::npos)
                {
                    path = path.substr(first, path.find_last_not_of(" \t\r\n")-first+1);
                    if (Mesh* mesh = resolve_scatter_mesh(path))
                    {
                        if (find(meshes.begin(), meshes.end(), mesh) == meshes.end()) meshes.push_back(mesh);
                    }
                    else SP_LOG_WARNING("terrain scatter '%s': variant missing at %s", layer.name.c_str(), path.c_str());
                }
                if (end == string::npos) break;
                begin = end+1;
            }
            return meshes;
        }

        // clone the prototype onto every tile that has instances and hand that tile's transforms to
        // each renderable it carries, the hierarchy is kept because bark and leaves are two materials
        // a scatter is judged by how fast the ground you are looking at fills in, not by how fast the
        // far side of the map does, so the tiles are ranked from a probe a little ahead of the eye
        vector<uint32_t> build_tile_order(const vector<Entity*>& tiles)
        {
            const uint32_t tile_count = static_cast<uint32_t>(tiles.size());

            vector<uint32_t> order;
            order.reserve(tile_count);
            for (uint32_t tile_index = 0; tile_index < tile_count; tile_index++)
            {
                order.push_back(tile_index);
            }

            Camera* camera = World::GetCamera();
            if (!camera || !camera->GetEntity())
            {
                return order;
            }

            // pushing the probe forward breaks ties in favour of what is in front of the camera while
            // still leaving it a circle, so turning around does not re-order much
            const Vector3 eye   = camera->GetEntity()->GetPosition();
            const Vector3 probe = eye + camera->GetEntity()->GetForward() * 64.0f;

            vector<float> distance(tile_count, numeric_limits<float>::max());
            for (uint32_t tile_index = 0; tile_index < tile_count; tile_index++)
            {
                if (!tiles[tile_index])
                {
                    continue;
                }

                // the tile origin is a corner, the nearest point of its box is what the camera sees
                Vector3 point = tiles[tile_index]->GetPosition();
                if (Render* render = tiles[tile_index]->GetComponent<Render>())
                {
                    point = render->GetBoundingBox().GetClosestPoint(probe);
                }

                distance[tile_index] = (point - probe).LengthSquared();
            }

            sort(order.begin(), order.end(), [&distance](const uint32_t a, const uint32_t b)
            {
                return distance[a] < distance[b];
            });

            return order;
        }

        // how far the ground creeps over a prop, taken from the prop rather than authored per layer, so
        // a new scatter slot lands somewhere sensible without anyone tuning it and a layer that rolls a
        // nine to one size range still beds its small end
        // soil banks against the narrow side of whatever it meets, a trunk takes a hand's width where a
        // boulder takes half a metre, and nothing takes more than the terrain's own band
        float derive_terrain_blend(const float prop_extent_min, const float terrain_band)
        {
            if (prop_extent_min <= 0.0f || terrain_band <= 0.0f)
            {
                return 1.0f;
            }

            float band = clamp(prop_extent_min * 0.18f, 0.015f, terrain_band);

            // a chip that is mostly band is a coloured smudge rather than a stone, nothing gives up more
            // than this much of itself to the ground
            band = min(band, prop_extent_min * 0.4f);

            return clamp(band / terrain_band, 0.0f, 1.0f);
        }

        // the shortest side of the mesh is what the ground has to climb, a slab lying flat wants its own
        // thickness and not its footprint, and a trunk wants its own width and not the canopy above it
        float mesh_extent_min(const BoundingBox& aabb, const float instance_scale)
        {
            const Vector3 size = aabb.GetSize();
            return min(min(size.x, size.y), size.z) * instance_scale;
        }

        // scatter shorter than this in every direction is tiny stuff, debris and flowers, it never
        // enters the tlas and casts through screen space depth only
        constexpr float scatter_ray_traced_extent_min = 1.5f;

        float mesh_extent_max(const BoundingBox& aabb, const float instance_scale)
        {
            const Vector3 size = aabb.GetSize();
            return max(max(size.x, size.y), size.z) * instance_scale;
        }

        // two layers can point at one mesh at very different scales, boulders and rock debris both draw
        // rock_2 two hundred times apart, and a shared material means whichever attaches last decides the
        // ground band for both. the first layer keeps the imported material. cloning and pushing that
        // copy through SetMaterial was wiping the fbx maps, trees have no second layer so they just
        // lost their bark and leaves
        unordered_map<uint64_t, string> scatter_material_owners;
        unordered_map<string, shared_ptr<Material>> scatter_layer_materials;

        shared_ptr<Material> resolve_layer_material(Material* source, const string& layer_name, bool isolate)
        {
            if (!source)
            {
                return nullptr;
            }

            const uint64_t id = source->GetObjectId();
            auto owner        = scatter_material_owners.find(id);
            if (owner == scatter_material_owners.end())
            {
                scatter_material_owners[id] = layer_name;
                if (!isolate) return nullptr;
            }
            else if (owner->second == layer_name && !isolate)
            {
                return nullptr;
            }

            const string key = layer_name + "|" + to_string(id);
            auto it          = scatter_layer_materials.find(key);
            if (it != scatter_layer_materials.end())
            {
                return it->second;
            }

            const string file_name = layer_name + "_" + source->GetObjectName() + EXTENSION_MATERIAL;
            shared_ptr<Material> owned = source->Clone(file_name);

            string directory = FileSystem::GetDirectoryFromFilePath(source->GetResourceFilePath());
            if (directory.empty())
            {
                directory = "materials/";
            }
            owned->SetResourceFilePath(directory + file_name);
            owned->SetPersistent(false);
            // the foliage checks read the name, a copy that renames itself stops being a leaf
            owned->SetObjectName(source->GetObjectName());

            scatter_layer_materials[key] = owned;
            builder_materials.push_back(owned);

            return owned;
        }

        // A tile shares one footprint index across all layers and model variants.
        // Clamping also keeps pads that extend beyond the edge of the tile.
        struct ScatterTile
        {
            Matrix world, inverse;
            Vector3 offset;
            terrain_common::PlatformGrid grid;

            void Build(Entity* tile, const vector<Terrain::PlatformFootprint>& footprints)
            {
                world = tile->GetMatrix();
                inverse = world.Inverted();
                offset = tile->GetPositionLocal();
                Render* render = tile->GetComponent<Render>();
                grid.Build(render ? render->GetBoundingBox() : BoundingBox(), footprints);
            }
        };

        struct ScatterPart
        {
            vector<Instance> packed;
            vector<Instance> filtered;
            double scale_sum = 0.0;
            bool unchanged = true;
        };

        // The parts of one layer on one tile as they go to disk, all variants one after the other.
        void save_scatter_parts(const filesystem::path& path, uint64_t key, const ScatterPart* parts, uint32_t variant_count, float coverage)
        {
            vector<Instance> packed, filtered;
            vector<double> scales;
            vector<uint32_t> counts; // packed, filtered and unchanged of every variant
            for (uint32_t i = 0; i < variant_count; ++i)
            {
                const ScatterPart& part = parts[i];
                packed.insert(packed.end(), part.packed.begin(), part.packed.end());
                filtered.insert(filtered.end(), part.filtered.begin(), part.filtered.end());
                scales.push_back(part.scale_sum);
                counts.insert(counts.end(), {static_cast<uint32_t>(part.packed.size()), static_cast<uint32_t>(part.filtered.size()), part.unchanged ? 1u : 0u});
            }
            generated_cache::Save(path, key, packed, filtered, scales, counts, vector<float>{coverage});
        }

        bool load_scatter_parts(const filesystem::path& path, uint64_t key, vector<ScatterPart>& parts, uint32_t variant_count, float& coverage, size_t& placed)
        {
            vector<uint8_t> bytes;
            span<const Instance> packed, filtered;
            span<const double> scales;
            span<const uint32_t> counts;
            span<const float> coverages;
            if (!generated_cache::LoadView(path, key, bytes, packed, filtered, scales, counts, coverages) ||
                scales.size() != variant_count || counts.size() != size_t(variant_count) * 3 || coverages.size() != 1 || !std::isfinite(coverages[0]))
            {
                return false;
            }
            size_t packed_total = 0, filtered_total = 0;
            for (uint32_t i = 0; i < variant_count; ++i)
            {
                packed_total   += counts[i * 3];
                filtered_total += counts[i * 3 + 1];
            }
            if (packed_total != packed.size() || filtered_total != filtered.size())
            {
                return false;
            }
            placed   = packed.size();
            coverage = coverages[0];
            parts.resize(variant_count);
            for (uint32_t i = 0; i < variant_count; ++i)
            {
                ScatterPart& part = parts[i];
                part.packed.assign(packed.begin(), packed.begin() + counts[i * 3]);
                part.filtered.assign(filtered.begin(), filtered.begin() + counts[i * 3 + 1]);
                part.scale_sum = scales[i];
                part.unchanged = counts[i * 3 + 2] != 0;
                packed   = packed.subspan(counts[i * 3]);
                filtered = filtered.subspan(counts[i * 3 + 1]);
            }
            return true;
        }

        // Preserve the original index for variant selection. Packing during the split
        // avoids a second copy of every 64-byte placement matrix on the island.
        void prepare_scatter_tile(const vector<Matrix>& transforms, const TerrainScatterLayer& layer,
            uint32_t tile_index, uint32_t variant_count, ScatterPart* parts,
            Terrain* prefilter_terrain = nullptr, const ScatterTile* tile = nullptr)
        {
            if (transforms.empty()) return;
            // Leave room for the random split to vary around the mean so that
            // half of the tile buffers don't have to grow just before completion.
            const size_t mean = transforms.size() / variant_count;
            const size_t estimate = min(transforms.size(), mean + 8 + static_cast<size_t>(3 * sqrt(double(mean))));
            for (uint32_t i = 0; i < variant_count; ++i)
            {
                parts[i].packed.reserve(estimate);
                if (prefilter_terrain) parts[i].filtered.reserve(estimate);
            }
            const bool follow_surface = (layer.flags & TerrainScatterFlags_FollowSurface) && !layer.mountain_rocks;
            for (uint32_t i = 0; i < transforms.size(); ++i)
            {
                const uint32_t variant = variant_count == 1 ? 0 : terrain_habitat::variant(tile_index, i, layer.seed, variant_count);
                ScatterPart& part = parts[variant];
                Instance local;
                local.SetMatrix(transforms[i]);
                part.packed.push_back(local);
                part.scale_sum += static_cast<double>(local.scale_y);
                if (!prefilter_terrain) continue;

                if (!tile->grid.KeepInstance(*prefilter_terrain, tile->world, tile->inverse, tile->offset,
                                             follow_surface ? &layer : nullptr, local))
                    continue;
                part.filtered.push_back(local);
            }

            // Keep one allocation where the seed and the visible transforms are
            // identical. Compare here while the worker still has both arrays hot.
            if (prefilter_terrain)
            {
                for (uint32_t i = 0; i < variant_count; ++i)
                {
                    auto& part = parts[i];
                    part.unchanged = part.packed.size() == part.filtered.size() &&
                        (part.packed.empty() || memcmp(part.packed.data(), part.filtered.data(), part.packed.size() * sizeof(Instance)) == 0);
                    if (part.unchanged) vector<Instance>().swap(part.filtered);
                }
            }
        }

        void attach_scatter_variant(
            Mesh* mesh,
            const TerrainScatterLayer& layer,
            const vector<Entity*>& tiles,
            vector<ScatterPart>& parts_by_tile,
            uint32_t variant, uint32_t variant_count,
            const vector<uint32_t>& tile_order,
            const uint32_t order_begin,
            const uint32_t order_end,
            const float terrain_band,
            vector<Render*>* bounds_pending,
            Terrain* prefilter_terrain
        )
        {
            const bool defer_bounds = bounds_pending != nullptr;
            Entity* prototype = mesh->GetRootEntity();
            if (prototype)
            {
                prototype->SetTransient(true);
            }

            shared_ptr<Material> material_override;
            if (!layer.material_folder.empty())
            {
                material_override = resolve_folder_material(layer.material_folder);
            }
            else if (!prototype)
            {
                material_override = resolve_builtin_material(layer.mesh_path);
            }

            // trees and rocks read as the silhouette of an island from across the map, a radial
            // cutoff pops whole hillsides of them in and out, so 0 means no limit at all and the gpu
            // instance cull drops each one on its own once it projects under two pixels
            const float render_distance = layer.render_distance > 0.0f ?
                layer.render_distance :
                numeric_limits<float>::max();
            const bool casts_shadows = (layer.flags & TerrainScatterFlags_CastShadows) != 0;
            const uint32_t span = order_end - order_begin;

            double scale_sum     = 0.0;
            uint32_t scale_count = 0;
            for (uint32_t k = 0; k < span; ++k)
            {
                const auto& part = parts_by_tile[k * variant_count + variant];
                scale_sum   += part.scale_sum;
                scale_count += static_cast<uint32_t>(part.packed.size());
            }
            const float scale_typical = scale_count > 0 ? static_cast<float>(scale_sum / static_cast<double>(scale_count)) : 1.0f;

            struct ResolvedScatterMaterial
            {
                bool initialized = false;
                bool foliage     = false;
                shared_ptr<Material> owned;
            };
            unordered_map<Material*, ResolvedScatterMaterial> resolved_materials;

            for (uint32_t order_index = order_begin; order_index < order_end; order_index++)
            {
                const uint32_t k          = order_index - order_begin;
                const uint32_t tile_index = tile_order[order_index];
                Entity* tile              = tiles[tile_index];
                auto& instances = parts_by_tile[k * variant_count + variant];
                if (!tile || instances.packed.empty())
                {
                    continue;
                }

                vector<Entity*> parts;
                if (prototype)
                {
                    Entity* entity = prototype->Clone();
                    entity->SetObjectName(layer.name);
                    entity->SetTransient(true);
                    entity->AddTag(terrain_prop_tag);
                    if (layer.flags & TerrainScatterFlags_Canopy)
                        entity->AddTag(terrain_tree_tag);
                    entity->SetParent(tile);
                    entity->SetActive(true);

                    parts.push_back(entity);
                    entity->GetDescendants(&parts);

                    // instances are tile local, every node must sit at the tile origin so the gpu
                    // ends up doing instance times tile
                    for (Entity* part : parts)
                    {
                        part->SetTransient(true);
                        part->SetPositionLocal(Vector3::Zero);
                        part->SetRotationLocal(Quaternion::Identity);
                        part->SetScaleLocal(Vector3::One);
                    }
                }
                else
                {
                    Entity* entity = World::CreateEntity();
                    entity->SetObjectName(layer.name);
                    entity->SetTransient(true);
                    entity->AddTag(terrain_prop_tag);
                    if (layer.flags & TerrainScatterFlags_Canopy)
                        entity->AddTag(terrain_tree_tag);
                    entity->SetParent(tile);
                    entity->AddComponent<Render>()->SetMesh(mesh);
                    parts.push_back(entity);
                }

                shared_ptr<const vector<Instance>> seed;

                // One representative canopy per plant, never one per submesh.
                Entity* acoustic_part = nullptr;
                Entity* trunk_part = nullptr;
                Render* previous_part = nullptr;
                float acoustic_area = 0.0f;
                bool representative_is_foliage = false;
                for (Entity* part : parts)
                {
                    Render* render = part->GetComponent<Render>();
                    if (!render || !render->GetMesh())
                    {
                        continue;
                    }

                    if (material_override)
                    {
                        render->SetMaterial(material_override);
                    }

                    // Scene calibration must not save over imported materials or
                    // leak into another world using the same plant asset.
                    // Cache per source material so 256 tiles do not re-resolve and re-apply 10 properties 256 times.
                    Material* source_material = render->GetMaterial();
                    auto& resolved_entry = resolved_materials[source_material];
                    if (!resolved_entry.initialized)
                    {
                        resolved_entry.initialized = true;
                        const bool calibrated = layer.foliage_tint[0] >= 0.0f || layer.foliage_scattering != 0.35f;
                        resolved_entry.owned = resolve_layer_material(source_material, layer.name, calibrated);
                        Material* material = resolved_entry.owned ? resolved_entry.owned.get() : source_material;
                        if (material)
                        {
                            resolved_entry.foliage = is_foliage_material(material);
                            if (resolved_entry.foliage)
                            {
                                material->SetPropertyRuntime(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
                                material->SetPropertyRuntime(MaterialProperty::IsFoliage, 1.0f);
                                material->SetPropertyRuntime(MaterialProperty::SubsurfaceScattering, max(material->GetProperty(MaterialProperty::SubsurfaceScattering), max(layer.foliage_scattering, 0.52f)));
                                if (layer.foliage_tint[0] >= 0.0f && layer.foliage_tint[1] >= 0.0f && layer.foliage_tint[2] >= 0.0f)
                                {
                                    material->SetPropertyRuntime(MaterialProperty::ColorR, layer.foliage_tint[0]);
                                    material->SetPropertyRuntime(MaterialProperty::ColorG, layer.foliage_tint[1]);
                                    material->SetPropertyRuntime(MaterialProperty::ColorB, layer.foliage_tint[2]);
                                }
                            }

                            // Wood and leaves share the same anchored sway. The shader adds
                            // fine flutter only to cutouts, so the canopy stays attached.
                            if (layer.flags & TerrainScatterFlags_Wind)
                            {
                                material->SetPropertyRuntime(MaterialProperty::WindAnimation, 1.0f);
                            }

                            material->SetPropertyRuntime(MaterialProperty::ColorVariationFromInstance,
                                (layer.flags & TerrainScatterFlags_ColorVariation) ? 1.0f : 0.0f);

                            // how far the ground creeps over this prop, sized off this part's own mesh so a
                            // trunk gets the trunk's band and not the canopy's, the layer value trims it
                            const float extent = mesh_extent_min(render->GetGeometryBounds(), scale_typical);
                            material->SetPropertyRuntime(
                                MaterialProperty::TerrainBlend,
                                layer.blend_height * derive_terrain_blend(extent, terrain_band)
                            );
                            material->SetPropertyRuntime(MaterialProperty::TerrainBlendSharpness, layer.blend_sharpness);
                            material->SetPropertyRuntime(MaterialProperty::TerrainCoating, resolved_entry.foliage ? 0.0f : layer.coating);
                            material->SetPropertyRuntime(MaterialProperty::TerrainCoatingScale, layer.coating_scale);
                        }
                    }
                    if (resolved_entry.owned)
                    {
                        render->SetMaterial(resolved_entry.owned);
                    }
                    const bool foliage = resolved_entry.foliage;

                    if (previous_part)
                        render->SetInstances(previous_part->GetSceneData().instances.Get(), !defer_bounds, previous_part);
                    else
                    {
                        render->TakeInstances(move(instances.unchanged ? instances.packed : instances.filtered), !defer_bounds);
                        // Retain the original seed even if all live instances were removed.
                        if (prefilter_terrain)
                        {
                            seed = instances.unchanged ? render->GetSceneData().instances.Snapshot()
                                : make_shared<const vector<Instance>>(move(instances.packed));
                        }
                    }
                    previous_part = render;
                    // an empty list draws one copy at the tile origin, so a batch without survivors is hidden
                    part->SetActive(render->HasInstancing());
                    if (prefilter_terrain)
                        prefilter_terrain->RecordPropInstanceSeed(part->GetObjectId(), seed);
                    if (defer_bounds) bounds_pending->push_back(render);
                    if (layer.flags & (TerrainScatterFlags_Canopy | TerrainScatterFlags_Scrub))
                    {
                        const Vector3 size = render->GetBoundingBoxMesh().GetSize();
                        const float area = size.x * size.z;
                        const bool crown = foliage && (layer.flags & TerrainScatterFlags_Canopy);
                        if ((crown && !representative_is_foliage) || (crown == representative_is_foliage && area > acoustic_area))
                        {
                            representative_is_foliage = crown;
                            acoustic_area = area;
                            acoustic_part = part;
                        }
                    }
                    render->SetMaxRenderDistance(render_distance);
                    render->SetMaxShadowDistance(layer.shadow_distance);
                    render->SetFlag(RenderFlags::CastsShadows, casts_shadows);
                    // trees and boulders enter the tlas per instance so ray traced shadows can replace
                    // the atlas, tiny props are dense and read fine with screen space shadows alone
                    const bool tiny = mesh_extent_max(render->GetGeometryBounds(), scale_typical) < scatter_ray_traced_extent_min;
                    const bool grass_like =
                        render->GetMaterial() &&
                        (render->GetMaterial()->GetProperty(MaterialProperty::IsGrassBlade) != 0.0f ||
                         render->GetMaterial()->GetProperty(MaterialProperty::IsFlower) != 0.0f);
                    render->SetFlag(RenderFlags::ExcludeFromRayTracing, !casts_shadows || tiny || grass_like);

                    if (render->GetMeshletCount() == 0)
                    {
                        SP_LOG_WARNING(
                            "terrain scatter '%s': '%s' has no meshlets, the opaque path will skip it",
                            layer.name.c_str(),
                            part->GetObjectName().c_str()
                        );
                    }

                    if (!(layer.flags & TerrainScatterFlags_Collision) || foliage)
                        continue;
                    if (layer.flags & TerrainScatterFlags_Canopy)
                    {
                        // Bark meshes include the branch network. Its convex hull
                        // would fill the space between the trunk and the crown.
                        const string& name = part->GetObjectName();
                        if (!trunk_part || name == "bark" || name == "trunk")
                            trunk_part = part;
                    }
                    else
                    {
                        Physics* physics = part->AddComponent<Physics>();
                        physics->SetUseConvexHull(true);
                        physics->SetBodyType(BodyType::Mesh);
                    }
                }
                if (trunk_part)
                {
                    const auto it = trunk_capsules.find(prototype ? prototype->GetObjectId() : 0);
                    const float height = trunk_part->GetComponent<Render>()->GetGeometryBounds().GetSize().y;
                    // Unauthored trees use the same slenderness estimate as the breakage model.
                    const float radius = it != trunk_capsules.end() ? max(it->second.x, it->second.z) * .5f : max(height / 140.f, .03f);
                    const float length = it != trunk_capsules.end() ? it->second.y : clamp(height * .5f, 1.f, 4.f);
                    trunk_part->AddComponent<Physics>()->SetInstanceCapsule(radius, length);
                }
                if (acoustic_part)
                    acoustic_part->AddTag((layer.flags & TerrainScatterFlags_Canopy) ? "terrain_canopy" : "terrain_scrub");
            }

            // the prototype stays in the world as a template, hide it so it does not draw at the origin
            if (prototype)
            {
                prototype->SetActive(false);
            }
        }

        void attach_scatter_layer(const vector<Mesh*>& palette, const TerrainScatterLayer& layer,
            const vector<Entity*>& tiles, vector<ScatterPart>& parts,
            const vector<uint32_t>& tile_order, uint32_t order_begin, uint32_t order_end,
            float terrain_band, vector<Render*>* bounds_pending = nullptr, Terrain* prefilter_terrain = nullptr)
        {
            const uint32_t variant_count = static_cast<uint32_t>(palette.size());
            for (uint32_t variant = 0; variant < variant_count; ++variant)
                attach_scatter_variant(palette[variant], layer, tiles, parts, variant, variant_count, tile_order,
                    order_begin, order_end, terrain_band, bounds_pending, prefilter_terrain);
        }

        // one gpu scatter slot, there are no entities for this, the populate pass reads the height map
        // and a channel of the biome mask every frame. grass takes slot 0, micro detail takes the rest
        bool enable_gpu_scatter(Terrain* terrain, const TerrainScatterLayer& layer, const uint32_t slot)
        {
            RHI_Texture* height_map = terrain->GetHeightMapGpu();
            if (!height_map)
            {
                SP_LOG_WARNING("terrain scatter '%s': no r32 height map, gpu scatter disabled", layer.name.c_str());
                return false;
            }

            // a layer that gates on a mask channel cannot run without the mask, a layer that ignores it
            // does not care, which is what lets micro detail cover ground no biome claimed
            RHI_Texture* prop_mask = terrain->GetPropMask();
            if (!prop_mask && (layer.mask_channel >= 0 || layer.ground_mask != 0))
            {
                SP_LOG_WARNING("terrain scatter '%s': no biome mask, gpu scatter disabled", layer.name.c_str());
                return false;
            }

            Mesh* mesh = resolve_scatter_mesh(layer.mesh_path);

            shared_ptr<Material> material;
            bool meadow_override = false;
            if (!layer.material_folder.empty())
            {
                material = resolve_folder_material(layer.material_folder);
                const bool blade = layer.mesh_path == "builtin/grass_blade";
                if (material && (blade || layer.mesh_path == "builtin/flower"))
                {
                    // A folder replaces the surface maps, but the generated mesh
                    // still needs its native UVs, bend, two-sided lighting and SSS.
                    // Clone copies prepared bindings, so pack the source first.
                    material->PrepareForGpu();
                    material = resolve_layer_material(material.get(), layer.name, true);
                    material->SetPropertyRuntime(MaterialProperty::IsFoliage, 1.0f);
                    material->SetPropertyRuntime(blade ? MaterialProperty::IsGrassBlade : MaterialProperty::IsFlower, 1.0f);
                    material->SetPropertyRuntime(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
                    material->SetPropertyRuntime(MaterialProperty::SubsurfaceScattering, blade ? 0.55f : 0.65f);
                    material->SetPropertyRuntime(MaterialProperty::Height, blade ? 0.12f : 0.16f);
                    meadow_override = true;
                }
            }
            if (!material && mesh)
            {
                // inherit the imported gltf/prefab material when no folder override is given so ferns,
                // herbs and ground foliage keep their leaf textures and alpha-test settings on gpu scatter
                if (Entity* prototype = mesh->GetRootEntity())
                {
                    prototype->SetTransient(true);
                    vector<Entity*> parts;
                    parts.push_back(prototype);
                    prototype->GetDescendants(&parts);
                    for (Entity* part : parts)
                    {
                        if (Render* render = part->GetComponent<Render>())
                        {
                            if (Material* mat = render->GetMaterial())
                            {
                                material = resolve_layer_material(mat, layer.name, true);
                                break;
                            }
                        }
                    }
                }
            }
            const bool builtin = layer.mesh_path.rfind("builtin/", 0) == 0;
            if (!material && builtin && layer.mesh_path != "builtin/pebble")
            {
                material = resolve_builtin_material(layer.mesh_path);
            }
            if (!material && layer.kind == TerrainScatterKind::Detail)
            {
                // a chip only needs stone, so any of the ground materials will do, this is what keeps
                // micro detail textured on a project that never made a gravel folder
                for (const char* folder : { "surfaces/rock", "surfaces/dirt" })
                {
                    material = resolve_folder_material(folder);
                    if (material)
                    {
                        break;
                    }
                }
            }
            if (!material)
            {
                // a generated mesh carries no imported material, the flags that make a blade bend or a
                // chip read as stone live in the builtin set
                const char* fallback = layer.kind == TerrainScatterKind::Detail ? "builtin/pebble" : "builtin/grass_blade";
                material             = resolve_builtin_material(builtin ? layer.mesh_path : string(fallback));
            }

            if (!mesh || !material)
            {
                SP_LOG_WARNING("terrain scatter '%s': no mesh or material, gpu scatter disabled", layer.name.c_str());
                return false;
            }

            // GPU grass uses the same scene-local foliage calibration as mesh scatter.
            // Keep the builtin material intact for worlds that use the default palette.
            const bool calibrated = layer.foliage_tint[0] >= 0.0f || layer.foliage_scattering != 0.35f;
            if (calibrated && is_foliage_material(material.get()))
            {
                if (!meadow_override)
                {
                    material = resolve_layer_material(material.get(), layer.name, true);
                }
                material->SetProperty(MaterialProperty::SubsurfaceScattering, layer.foliage_scattering);
                if (layer.foliage_tint[0] >= 0.0f && layer.foliage_tint[1] >= 0.0f && layer.foliage_tint[2] >= 0.0f)
                {
                    material->SetProperty(MaterialProperty::ColorR, layer.foliage_tint[0]);
                    material->SetProperty(MaterialProperty::ColorG, layer.foliage_tint[1]);
                    material->SetProperty(MaterialProperty::ColorB, layer.foliage_tint[2]);
                }
            }

            Renderer::GpuScatterParams params;
            for (uint32_t ring = 0; ring < 3; ring++)
            {
                params.ring_radii_m[ring] = layer.grass_ring_radius[ring];
                params.cell_size_m[ring]  = layer.grass_cell_size[ring];
            }
            params.height_min = terrain->GetSeaLevel() + layer.height_min;
            params.height_max = terrain->GetSeaLevel() + layer.height_max;
            params.max_slope_deg = layer.slope_max;
            // the slope floor, bias and height fade used to stop at the mesh placer, so the gpu kinds
            // ignored three of the authored fields
            params.min_slope_deg = layer.slope_min;
            params.slope_bias    = layer.slope_bias;
            params.height_fade   = layer.height_fade;
            // a mask channel of -1 turns the gate off, which is what detail wants, a chip belongs anywhere
            params.biome_min_weight = layer.mask_channel >= 0 ? layer.mask_min : -1.0f;
            params.mask_channel = layer.mask_channel >= 0 ? static_cast<uint32_t>(layer.mask_channel) : 0u;
            // the ground type gate used to stop at the mesh layers, so ticking sand on grass or pebbles
            // changed a value the gpu never saw
            params.ground_mask = layer.ground_mask;
            params.density = clamp(layer.density, 0.01f, 1.0f);
            // the gpu rolls one size per instance the same way the cpu placer does
            params.size_min = layer.mesh_scale * min(layer.size_min, layer.size_max);
            params.size_max = layer.mesh_scale * max(layer.size_min, layer.size_max);
            // a generated chip has a planar uv over the whole texture, so without this every chip in the
            // field is stamped with the same image of a whole gravel bed and the field reads as plastic;
            // foliage/flower meshes keep their authored leaf atlas uvs intact and use gentle lean
            const bool textured = material->HasTextureOfType(MaterialTextureType::Color);
            const bool foliage  = is_foliage_material(material.get()) || material->GetProperty(MaterialProperty::IsFlower) != 0.0f;
            if (foliage)
            {
                material->SetPropertyRuntime(MaterialProperty::ColorVariationFromInstance, 1.0f);
            }
            // Only a procedural chip has planar UVs. Scanned stones must
            // sample their own unwrapped albedo, normal and relief together.
            const bool chip = layer.mesh_path == "builtin/pebble";
            params.uv_patch     = (chip && textured && !foliage) ? 0.22f : 0.0f;
            // Fallen leaves need the same stable contact as stones. Even
            // a few degrees of extra tilt can lift a whole edge off the soil.
            const bool follow_surface = (layer.flags & TerrainScatterFlags_FollowSurface) != 0;
            params.tilt_deg     = layer.kind == TerrainScatterKind::Detail && !follow_surface ? (chip ? 18.0f : 6.0f) : 0.0f;
            params.surface_offset = layer.surface_offset;
            params.solid        = layer.kind == TerrainScatterKind::Detail && (!foliage || follow_surface);
            params.sink         = layer.sink;
            params.habitat      = layer.habitat;
            params.sea_level    = terrain->ResolveSeaLevelWorld();
            params.terrain_world_mapping = terrain->GetWorldMapping();

            // the gpu kinds reuse the clump fields as a procedural patch field. patch size alone says
            // whether there are pockets at all, gating it on coverage as well meant zero coverage and
            // full coverage both came out as an even spread, so the slider was dead at both ends and
            // only did anything in the middle, which is exactly what it felt like to author
            //
            // the floor keeps it away from that dead zone from below, at this end the pockets are tiny
            // and the compensation below is already at its ceiling
            params.patch_coverage = clamp(layer.clump_coverage, 0.05f, 1.0f);
            params.patch_size_m   = max(layer.clump_radius, 0.0f);
            params.patch_edge     = clamp(layer.clump_raggedness, 0.0f, 1.0f);
            params.patch_invert   = layer.clump_invert;

            // how far the ground creeps over this prop, sized off the chip itself, the size range here
            // already carries mesh_scale so this is the world extent the ground has to climb
            float extent = 0.0f;
            if (mesh->GetSubMeshCount() > 0 && mesh->GetSubMesh(0).HasGeometry())
            {
                extent = mesh_extent_min(mesh->GetSubMesh(0).root.aabb, (params.size_min + params.size_max) * 0.5f);
            }
            material->SetPropertyRuntime(
                MaterialProperty::TerrainBlend,
                layer.blend_height * derive_terrain_blend(extent, terrain->GetBlendHeight())
            );
            material->SetPropertyRuntime(MaterialProperty::TerrainBlendSharpness, layer.blend_sharpness);

            const float extent_x = static_cast<float>(terrain->GetWidth()  - 1) * static_cast<float>(terrain->GetScale());
            const float extent_z = static_cast<float>(terrain->GetHeight() - 1) * static_cast<float>(terrain->GetScale());
            params.terrain_extent_m = Vector2(extent_x, extent_z);

            Renderer::EnableGpuScatter(slot, mesh, material.get(), height_map, params, prop_mask);

            return true;
        }
    }

    void WorldHelpers::RefreshTerrainGpuScatter(Terrain* terrain)
    {
        if (!terrain || !terrain->GetSpawnBiomeProps())
        {
            Renderer::DisableGpuScatter();
            return;
        }

        bool gpu_slot_pushed[renderer_max_gpu_scatter_slots] = {};
        uint32_t detail_slot_next                            = 1;
        array<TerrainScatterLayer, terrain_scatter_max>& layers = terrain->GetScatterLayers();

        for (uint32_t layer_index = 0; layer_index < terrain_scatter_max; layer_index++)
        {
            TerrainScatterLayer& layer = layers[layer_index];
            if (!terrain->IsScatterActive(layer))
            {
                continue;
            }

            if (layer.kind != TerrainScatterKind::Grass && layer.kind != TerrainScatterKind::Detail)
            {
                continue;
            }

            uint32_t slot = 0;
            if (layer.kind == TerrainScatterKind::Detail)
            {
                if (detail_slot_next >= renderer_max_gpu_scatter_slots)
                {
                    continue;
                }
                slot = detail_slot_next++;
            }
            else if (gpu_slot_pushed[0])
            {
                if (detail_slot_next >= renderer_max_gpu_scatter_slots)
                {
                    continue;
                }
                slot = detail_slot_next++;
            }

            if (enable_gpu_scatter(terrain, layer, slot))
            {
                gpu_slot_pushed[slot] = true;
            }
        }

        for (uint32_t slot = 0; slot < renderer_max_gpu_scatter_slots; slot++)
        {
            if (!gpu_slot_pushed[slot])
            {
                Renderer::DisableGpuScatter(slot);
            }
        }
    }

    void WorldHelpers::CollectScatterImports(const pugi::xml_node& terrain,
        const function<void(const string&, uint32_t)>& enqueue)
    {
        if (!terrain.attribute("spawn_biome_props").as_bool(true)) return;
        uint32_t index = 0;
        for (auto layer = terrain.child("scatter").child("layer"); layer && index < terrain_scatter_max;
             layer = layer.next_sibling("layer"), ++index)
        {
            if (!layer.attribute("enabled").as_bool(false) || layer.attribute("mesh_path").as_string()[0] == '\0') continue;
            visit_scatter_models(layer.attribute("mesh_path").as_string(), layer.attribute("mesh_variants").as_string(),
                [&](const string& path)
                {
                    if (FileSystem::IsSupportedModelFile(path) && !FileSystem::IsEngineMeshFile(path))
                        enqueue(path, scatter_import_flags());
                });
        }
    }

    void WorldHelpers::PopulateRivers(Terrain* terrain)
    {
        const shared_ptr<const RiverNetwork> network = terrain ? terrain->GetRiverNetwork() : nullptr;
        if (!network || !terrain->HasHeightfield())
        {
            return;
        }

        const Stopwatch timer;
        static const string river_prop_tag = "river_prop";
        const uint32_t axis = max(terrain->GetTileCountAxis(), 1u);
        vector<Entity*> tiles(axis * axis, nullptr);
        for (Entity* child : terrain->GetEntity()->GetChildren())
        {
            const int index = Terrain::ParseTileIndex(child);
            if (index < 0 || static_cast<size_t>(index) >= tiles.size())
            {
                continue;
            }
            tiles[index] = child;
            const vector<Entity*> props = child->GetChildren();
            for (Entity* prop : props)
            {
                if (prop && prop->HasTag(river_prop_tag))
                {
                    World::RemoveEntity(prop);
                }
            }
        }

        const TerrainGridMapping mapping = terrain->GetGridMapping();
        const Vector3 origin             = terrain->GetEntity()->GetPosition();
        terrain->GetEntity()->GetMatrix(); // settles the transform before the workers read it
        const float cells_x              = static_cast<float>(terrain->GetDenseWidth() - 1);
        const float cells_z              = static_cast<float>(terrain->GetDenseHeight() - 1);
        uint32_t total                   = 0;

        // the grass mask holds the channel itself, so the stones ask the roads directly
        constexpr float road_cell = 16.0f;
        unordered_map<uint64_t, vector<Vector3>> roads;
        auto road_key = [](float x, float z)
        {
            return (static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(floorf(x / road_cell)))) << 32) | static_cast<uint32_t>(static_cast<int32_t>(floorf(z / road_cell)));
        };
        const vector<Vector3> road_discs = terrain->CollectRoadsAlongRivers();
        auto on_road = [&](float x, float z, float margin)
        {
            for (int32_t j = -1; j <= 1; ++j)
            {
                for (int32_t i = -1; i <= 1; ++i)
                {
                    const auto cell = roads.find(road_key(x + i * road_cell, z + j * road_cell));
                    if (cell == roads.end())
                    {
                        continue;
                    }
                    for (const Vector3& disc : cell->second)
                    {
                        const float dx    = disc.x - x;
                        const float dz    = disc.y - z;
                        const float reach = disc.z + margin;
                        if (dx * dx + dz * dz < reach * reach)
                        {
                            return true;
                        }
                    }
                }
            }
            return false;
        };

        // The places are worked out once and kept on disk under everything they depend on. Raise the version when the rules below change.
        struct Models
        {
            vector<Mesh*> palette;
            vector<BoundingBox> sizes;
        };
        vector<Models> models(network->GetScatter().size());
        generated_cache::Hash key;
        key.Add(uint32_t(1)); // version
        key.Add(terrain->GetGroundSignature(true));
        key.Add(axis);
        key.Add(mapping);
        key.Add(origin);
        key.Add(generated_cache::HashBytes(road_discs.data(), road_discs.size() * sizeof(Vector3)));
        for (const Entity* tile : tiles)
        {
            key.Add(tile != nullptr);
            key.Add(tile ? tile->GetPositionLocal() : Vector3::Zero);
        }
        for (size_t i = 0; i < models.size(); ++i)
        {
            const RiverNetwork::Scatter& scatter = network->GetScatter()[i];
            visit_scatter_models("", scatter.model, [&](const string& path)
            {
                if (Mesh* mesh = resolve_scatter_mesh(path))
                {
                    models[i].palette.push_back(mesh);
                    models[i].sizes.push_back(scatter_mesh_bounds(mesh));
                }
            });
            key.Add(scatter.zone);
            for (const float value : { scatter.density, scatter.scale_min, scatter.scale_max, scatter.cluster, scatter.sink, scatter.tilt })
            {
                key.Add(value);
            }
            key.Add(scatter.foliage);
            key.Add(models[i].sizes.size());
            for (const BoundingBox& bounds : models[i].sizes)
            {
                key.Add(bounds.GetMin());
                key.Add(bounds.GetMax());
            }
        }
        const auto saved = generated_cache::Path(World::GetResourceDirectory(), "river_props", key.value);
        vector<Instance> saved_instances; // all parts of all layers, one after the other
        vector<uint32_t> saved_counts;    // instances in every part
        vector<double> saved_scales;      // and the sum of their scales
        bool known = generated_cache::Load(saved, key.value, saved_instances, saved_counts, saved_scales) && saved_counts.size() == saved_scales.size();
        if (known)
        {
            size_t part_count = 0;
            for (const Models& model : models)
            {
                part_count += tiles.size() * model.palette.size();
            }
            known = saved_counts.size() == part_count && accumulate(saved_counts.begin(), saved_counts.end(), size_t(0)) == saved_instances.size();
        }
        if (!known)
        {
            saved_instances.clear();
            saved_counts.clear();
            saved_scales.clear();
            for (const Vector3& disc : road_discs)
            {
                roads[road_key(disc.x, disc.y)].push_back(disc);
            }
        }
        size_t next_part     = 0;
        size_t next_instance = 0;

        mt19937 generator(9173);
        uniform_real_distribution<float> unit(0.0f, 1.0f);
        for (size_t layer_index = 0; layer_index < models.size(); ++layer_index)
        {
            const RiverNetwork::Scatter& scatter = network->GetScatter()[layer_index];
            const vector<Mesh*>& palette         = models[layer_index].palette;
            const vector<BoundingBox>& sizes     = models[layer_index].sizes;
            if (palette.empty())
            {
                SP_LOG_WARNING("river scatter '%s' has no model", scatter.name.c_str());
                continue;
            }

            const uint32_t variants = static_cast<uint32_t>(palette.size());
            vector<ScatterPart> parts(tiles.size() * variants);
            if (known)
            {
                for (ScatterPart& part : parts)
                {
                    const auto first = saved_instances.begin() + next_instance;
                    part.packed.assign(first, first + saved_counts[next_part]);
                    part.scale_sum = saved_scales[next_part];
                    next_instance += saved_counts[next_part++];
                }
            }
            const bool in_bed  = scatter.zone == "bed";
            const bool on_bank = scatter.zone == "bank";

            // Every candidate takes the same eight random numbers. They are drawn in order here, so placing
            // the candidates on every core gives the same river as placing them one after the other.
            struct Candidate
            {
                const RiverNetwork::River* river;
                float along, pick, reach, size, yaw, lean, side;
                uint32_t variant;
            };
            struct Placed
            {
                Instance instance;
                float scale;
                uint32_t part;
            };
            vector<Candidate> candidates;
            for (const RiverNetwork::River& river : network->GetRivers())
            {
                if (known)
                {
                    break;
                }
                const float length   = river.points.back().distance;
                const uint32_t count = static_cast<uint32_t>(length * scatter.density * 0.01f);
                candidates.reserve(candidates.size() + count);
                for (uint32_t i = 0; i < count; ++i)
                {
                    Candidate& candidate = candidates.emplace_back();
                    candidate.river      = &river;
                    candidate.along      = unit(generator) * length;
                    candidate.pick       = unit(generator);
                    candidate.reach      = unit(generator);
                    candidate.size       = unit(generator);
                    candidate.yaw        = unit(generator) * pi_2;
                    candidate.lean       = (unit(generator) * 2.0f - 1.0f) * scatter.tilt * deg_to_rad;
                    candidate.side       = unit(generator) < 0.5f ? -1.0f : 1.0f;
                    candidate.variant    = min(static_cast<uint32_t>(unit(generator) * static_cast<float>(variants)), variants - 1);
                }
            }

            SP_PROFILE_CPU_START("river_place");
            constexpr size_t batch_size = 2048;
            vector<vector<Placed>> batches((candidates.size() + batch_size - 1) / batch_size);
            auto place_batch = [&](size_t batch)
            {
                const size_t batch_end = min((batch + 1) * batch_size, candidates.size());
                for (size_t i = batch * batch_size; i < batch_end; ++i)
                {
                    const auto& [river, along, pick, reach, size, yaw, lean, side, variant] = candidates[i];
                    const auto& points = river->points;

                    const auto upper = lower_bound(points.begin() + 1, points.end() - 1, along, [](const RiverNetwork::Point& point, float value) { return point.distance < value; });
                    const RiverNetwork::Point& b = *upper;
                    const RiverNetwork::Point& a = *(upper - 1);
                    const float t      = clamp((along - a.distance) / max(b.distance - a.distance, 1e-3f), 0.0f, 1.0f);
                    const float radius = lerp(a.radius, b.radius, t);
                    const float bar    = RiverNetwork::BarWidth(a, side);
                    float lateral      = 0.0f;
                    if (in_bed)       lateral = reach * 0.92f * radius;
                    else if (on_bank) lateral = radius + bar * 0.8f + reach * 4.0f;
                    else              lateral = radius - 0.25f + reach * (bar + 0.5f);

                    // a slow wave along the bank gathers some things in groups and leaves gaps between them
                    const float wave = 0.5f + 0.5f * sinf(along * 0.21f + side * 1.7f + 2.0f * sinf(along * 0.083f));
                    if (pick < scatter.cluster * (1.0f - wave * wave))
                    {
                        continue;
                    }

                    const Vector2 axis_side = a.Side();
                    const float x = lerp(a.position.x, b.position.x, t) + axis_side.x * side * lateral;
                    const float z = lerp(a.position.z, b.position.z, t) + axis_side.y * side * lateral;
                    auto height_at = [&](float px, float pz, RiverNetwork::Shape& shape)
                    {
                        float ground = 0.0f;
                        terrain->SampleHeightBase(px + origin.x, pz + origin.z, ground);
                        shape = network->Evaluate(px, pz, ground - origin.y);
                        return shape.height;
                    };
                    RiverNetwork::Shape shape, scratch;
                    float y = height_at(x, z, shape);
                    if (on_road(x, z, in_bed ? 1.0f : 2.5f) || (!in_bed && shape.edge < -0.5f) || (on_bank && (shape.sediment > 0.45f || shape.edge < 0.4f)) || (in_bed && shape.edge > 0.0f))
                    {
                        continue;
                    }

                    // the ground is drawn from metre wide cells that cut straight across a hollow, so a small stone sits on that
                    const float west  = height_at(x - 0.5f, z, scratch);
                    const float east  = height_at(x + 0.5f, z, scratch);
                    const float south = height_at(x, z - 0.5f, scratch);
                    const float north = height_at(x, z + 0.5f, scratch);
                    y = max(y, (west + east + south + north) * 0.25f);

                    const bool lies_flat = scatter.scale_max > 0.45f && !scatter.foliage;
                    const Vector3 normal = !lies_flat ? Vector3::Up : Vector3(west - east, 1.0f, south - north).Normalized();
                    const float scale    = lerp(scatter.scale_min, scatter.scale_max, size * size);
                    const BoundingBox& bounds = sizes[variant];
                    const float height   = max(bounds.GetSize().y, 0.01f) * scale;
                    const Quaternion upright = !lies_flat ? Quaternion::Identity : Quaternion::FromRotation(Vector3::Up, normal);
                    const Quaternion rotation = upright * Quaternion::FromAxisAngle(Vector3::Up, yaw) * Quaternion::FromAxisAngle(Vector3::Right, lean);

                    const uint32_t tile_x = min(static_cast<uint32_t>(clamp((x + mapping.offset_x) / mapping.scale_x / cells_x, 0.0f, 1.0f) * static_cast<float>(axis)), axis - 1);
                    const uint32_t tile_z = min(static_cast<uint32_t>(clamp((z + mapping.offset_z) / mapping.scale_z / cells_z, 0.0f, 1.0f) * static_cast<float>(axis)), axis - 1);
                    const uint32_t tile   = tile_z * axis + tile_x;
                    if (!tiles[tile])
                    {
                        continue;
                    }

                    const Vector3 offset = tiles[tile]->GetPositionLocal();
                    const Vector3 place(x - offset.x, y - bounds.GetMin().y * scale - scatter.sink * height - offset.y, z - offset.z);
                    Instance instance;
                    instance.SetMatrix(Matrix(place, rotation, Vector3(scale, scale, scale)));
                    batches[batch].push_back({ instance, scale, tile * variants + variant });
                }
            };
            if (!batches.empty())
            {
                atomic<size_t> next_batch{ 0 };
                ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
                {
                    for (size_t batch = next_batch.fetch_add(1); batch < batches.size(); batch = next_batch.fetch_add(1))
                        place_batch(batch);
                }, static_cast<uint32_t>(batches.size()));
            }
            for (const vector<Placed>& batch : batches)
            {
                for (const Placed& placed : batch)
                {
                    ScatterPart& part = parts[placed.part];
                    part.packed.push_back(placed.instance);
                    part.scale_sum += placed.scale;
                }
            }
            for (const ScatterPart& part : parts)
            {
                total += static_cast<uint32_t>(part.packed.size());
                if (!known)
                {
                    saved_instances.insert(saved_instances.end(), part.packed.begin(), part.packed.end());
                    saved_counts.push_back(static_cast<uint32_t>(part.packed.size()));
                    saved_scales.push_back(part.scale_sum);
                }
            }
            SP_PROFILE_CPU_END();

            TerrainScatterLayer layer;
            layer.name            = scatter.name;
            layer.mesh_path       = scatter.model;
            layer.render_distance = scatter.distance;
            layer.shadow_distance = min(scatter.distance, 90.0f);
            layer.blend_height    = 0.0f; // that blend reads the coarse ground, which lies elsewhere in a carved channel
            layer.flags           = (scatter.shadows ? TerrainScatterFlags_CastShadows : 0) | (scatter.collision ? TerrainScatterFlags_Collision : 0) |
                (scatter.foliage ? TerrainScatterFlags_ColorVariation | TerrainScatterFlags_Wind : 0);
            layer.coating         = 0.0f; // the current washes the soil off
            const bool tinted = scatter.tint != Vector3::One;
            if (tinted)
            {
                layer.foliage_scattering = 0.36f; // off its default, which gives the layer its own copy of the material
            }
            vector<uint32_t> order(tiles.size());
            iota(order.begin(), order.end(), 0u);
            SP_PROFILE_CPU_START("river_attach");
            attach_scatter_layer(palette, layer, tiles, parts, order, 0, static_cast<uint32_t>(order.size()), terrain->GetBlendHeight());
            SP_PROFILE_CPU_END();

            // the biome pass strips its props from rivers and roads, these belong here
            for (Entity* tile : tiles)
            {
                if (!tile) continue;
                for (Entity* prop : tile->GetChildren())
                {
                    if (prop && prop->GetObjectName() == scatter.name && prop->HasTag(terrain_prop_tag))
                    {
                        prop->RemoveTag(terrain_prop_tag);
                        prop->AddTag(river_prop_tag);
                        vector<Entity*> pieces = { prop };
                        prop->GetDescendants(&pieces);
                        for (Entity* piece : pieces)
                        {
                            Render* render = piece->GetComponent<Render>();
                            if (tinted && render && render->GetMaterial())
                            {
                                render->GetMaterial()->SetPropertyRuntime(MaterialProperty::ColorR, scatter.tint.x);
                                render->GetMaterial()->SetPropertyRuntime(MaterialProperty::ColorG, scatter.tint.y);
                                render->GetMaterial()->SetPropertyRuntime(MaterialProperty::ColorB, scatter.tint.z);
                            }
                        }
                    }
                }
            }
        }
        // a world as it loads, not every step of an edit
        if (!known && World::IsPreparing())
        {
            generated_cache::Save(saved, key.value, saved_instances, saved_counts, saved_scales);
        }
        SP_LOG_INFO("%s %u stones and plants along the rivers, %.2f ms", known ? "Loaded" : "Placed", total, timer.GetElapsedTimeMs());
    }

    void WorldHelpers::PopulateTerrainBiomeProps(Terrain* terrain)
    {
        auto step = BeginTerrainBiomeProps(terrain);
        while (!step())
        {
        }
    }

    std::function<bool()> WorldHelpers::BeginTerrainBiomeProps(Terrain* terrain)
    {
        if (!terrain || !terrain->GetEntity())
        {
            return [] { return true; };
        }

        Entity* terrain_entity = terrain->GetEntity();

        // drop previous biome prop roots so reloads do not stack instances
        RemoveTerrainProps();

        if (!terrain->GetSpawnBiomeProps())
        {
            Renderer::DisableGpuScatter();
            return [] { return true; };
        }

        terrain->RebuildPropMask();

        if (World::IsPreparing())
        {
            // Imports own independent inactive hierarchies. Join before walking
            // or publishing the scene, then retain the authored palette order.
            // Built-in meshes use the owning thread's procedural resource maps.
            vector<string> paths;
            unordered_set<string> unique_paths;
            for (const TerrainScatterLayer& layer : terrain->GetScatterLayers())
            {
                if (!terrain->IsScatterActive(layer)) continue;
                visit_scatter_models(layer.mesh_path, layer.mesh_variants, [&](const string& path)
                {
                    if (unique_paths.insert(path).second && !ResourceCache::GetByPath<Mesh>(path))
                        paths.push_back(path);
                });
            }
            if (!paths.empty())
            {
                const Stopwatch imports;
                atomic<uint32_t> next = 0;
                ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
                {
                    for (uint32_t i = next.fetch_add(1); i < paths.size(); i = next.fetch_add(1))
                        resolve_scatter_mesh(paths[i]);
                }, static_cast<uint32_t>(paths.size()));
                SP_LOG_INFO("Vegetation asset imports: %zu assets, %.2f ms", paths.size(), imports.GetElapsedTimeMs());
            }
        }

        // tiles, every prop is parented to one so tile culling and tile teardown take it along
        const uint32_t tile_axis  = max(terrain->GetTileCountAxis(), 1u);
        const uint32_t tile_count = tile_axis * tile_axis;
        vector<Entity*> tiles(tile_count, nullptr);
        for (Entity* child : terrain_entity->GetChildren())
        {
            const int tile_index = Terrain::ParseTileIndex(child);
            if (tile_index >= 0 && static_cast<uint32_t>(tile_index) < tile_count)
            {
                tiles[static_cast<uint32_t>(tile_index)] = child;
            }
        }

        // resolved once, every layer walks the tiles in the same camera first order
        const vector<uint32_t> tile_order = build_tile_order(tiles);
        vector<uint64_t> tile_ids(tile_count, 0);
        for (uint32_t i = 0; i < tile_count; ++i)
        {
            tile_ids[i] = tiles[i] ? tiles[i]->GetObjectId() : 0;
        }

        // one of these per layer that has a mesh and passed its gates, placement only touches per tile
        // buckets so it parallelises, the entities it feeds are built on this thread so the scene graph
        // is only ever mutated in one order, the transforms stay tile local and inherit the tile offset
        struct scatter_job
        {
            TerrainScatterLayer* layer  = nullptr;
            Mesh* mesh                  = nullptr;
            vector<Mesh*> palette;
            uint32_t slots_per_instance = 1;
            vector<vector<Matrix>> transforms;
            vector<ScatterPart> parts;
            vector<float> coverage;
            vector<uint64_t> cache_keys;
            vector<uint8_t> cache_hits;
            uint32_t hits = 0, misses = 0;
            BoundingBox bounds;
            size_t placed               = 0;
            size_t placed_batch         = 0;
            float coverage_sum          = 0.0f;
            uint32_t finished           = 0; // tiles that came from disk as they stand
        };
        vector<scatter_job> jobs;
        jobs.reserve(terrain_scatter_max);

        // Cache readers own only keys and decoded data. No terrain, entity or
        // component pointers escape to a worker if the editor cancels the load.
        struct scatter_read
        {
            uint64_t key = 0;
            uint64_t placed_key = 0; // of the finished parts, a load asks for those first
            uint32_t variants = 1;
            vector<Matrix> transforms;
            vector<ScatterPart> parts;
            float coverage = 0.0f;
            size_t placed = 0;
            bool hit = false;
            bool finished = false;
        };
        struct scatter_batch
        {
            vector<scatter_read> reads;
            Stopwatch timer;
        };
        const bool prefilter_active = World::IsPreparing();
        vector<Terrain::PlatformFootprint> prefilter_pads;
        if (prefilter_active)
        {
            terrain->ClearPropSeeds();
            prefilter_pads = terrain->GetPlatformFootprints();
        }

        auto step = [terrain, tiles = std::move(tiles), tile_ids = std::move(tile_ids), tile_order, tile_count,
                jobs = std::move(jobs), gpu_slot_pushed = std::array<bool, renderer_max_gpu_scatter_slots>{},
                detail_slot_next = 1u, next_layer = 0u, order_done = 0u, scatter_ms = 0.0, attach_ms = 0.0,
                pack_ms = 0.0, bounds_ms = 0.0, ground_keys = vector<uint64_t>{}, ground_key_all = uint64_t(0),
                pending = shared_ptr<scatter_batch>{}, ready = shared_future<void>{},
                prefilter_active, prefilter_pads = std::move(prefilter_pads)]() mutable -> bool
        {
            if (!terrain->GetSpawnBiomeProps())
            {
                RemoveTerrainProps();
                Renderer::DisableGpuScatter();
                return true;
            }
            // Authored models are already resident on world load. Resolve
            // the palette in one pass, keeping interactive rebuilds sliced.
            const uint32_t layer_end = prefilter_active ? terrain_scatter_max : min(next_layer + 1, terrain_scatter_max);
            while (next_layer < layer_end)
            {
                TerrainScatterLayer& layer = terrain->GetScatterLayers()[next_layer++];
                layer.instance_count       = 0;
                layer.coverage             = 0.0f;

                if (!terrain->IsScatterActive(layer))
                {
                    continue;
                }

                if (layer.kind == TerrainScatterKind::Grass || layer.kind == TerrainScatterKind::Detail)
                {
                    uint32_t slot = 0;
                    if (layer.kind == TerrainScatterKind::Detail)
                    {
                        if (detail_slot_next >= renderer_max_gpu_scatter_slots)
                        {
                            SP_LOG_WARNING(
                                "terrain scatter '%s': every gpu detail slot is taken, this layer stays off",
                                layer.name.c_str()
                            );
                            continue;
                        }
                        slot = detail_slot_next++;
                    }
                    else if (gpu_slot_pushed[0])
                    {
                        // two grass layers would fight over slot 0, the second one borrows a detail slot
                        if (detail_slot_next >= renderer_max_gpu_scatter_slots)
                        {
                            SP_LOG_WARNING(
                                "terrain scatter '%s': every gpu scatter slot is taken, this layer stays off",
                                layer.name.c_str()
                            );
                            continue;
                        }
                        slot = detail_slot_next++;
                    }

                    if (enable_gpu_scatter(terrain, layer, slot))
                    {
                        gpu_slot_pushed[slot] = true;
                    }
                    continue;
                }

                Mesh* mesh = resolve_scatter_mesh(layer.mesh_path);
                if (!mesh)
                {
                    SP_LOG_WARNING(
                        "terrain scatter '%s': no mesh at %s",
                        layer.name.c_str(),
                        layer.mesh_path.c_str()
                    );
                    continue;
                }

                scatter_job& job       = jobs.emplace_back();
                job.layer              = &layer;
                job.mesh               = mesh;
                job.palette            = resolve_scatter_palette(mesh, layer);
                for (Mesh* variant : job.palette)
                {
                    job.bounds.Merge(scatter_mesh_bounds(variant));
                    job.slots_per_instance = max(job.slots_per_instance, count_mesh_renderables(variant->GetRootEntity()));
                }
                job.transforms.resize(tile_count);
                job.coverage.resize(tile_count, 0.0f);
                job.cache_keys.resize(tile_count);
                job.cache_hits.resize(tile_count);
            }
            if (next_layer < terrain_scatter_max) return false;

            // a batch of tiles is finished across every layer before the next batch starts and the first
            // batch is tiny, so the ground the camera is on gets its trees and its rocks in a few
            // milliseconds and the map grows outward from there, a pass per layer over every tile would
            // leave the terrain bare until the last tile of the last layer was done
            if (order_done < tile_count && !jobs.empty())
            {
                const uint32_t batch_limit = prefilter_active ? 16u : 4u;
                const uint32_t batch_size  = min(batch_limit, tile_count - order_done);
                const uint32_t order_end   = order_done + batch_size;

                vector<uint32_t> batch_tiles(tile_order.begin() + order_done, tile_order.begin() + order_end);
                // An editor deletion can occur between steps. Resolve only this
                // batch's parents again before touching their scene nodes.
                for (uint32_t tile_index : batch_tiles)
                {
                    tiles[tile_index] = tile_ids[tile_index] ? World::GetEntityById(tile_ids[tile_index]) : nullptr;
                }
                const string resources = World::GetResourceDirectory();
                auto read_batch = [&](uint32_t first)
                {
                    const uint32_t size = min(batch_limit, tile_count - first);
                    pending = make_shared<scatter_batch>();
                    const uint32_t count = static_cast<uint32_t>(jobs.size()) * size;
                    pending->reads.resize(count);
                    if (prefilter_active && ground_keys.empty())
                    {
                        ground_keys.resize(tile_count);
                        for (Entity* tile : tiles)
                        {
                            if (tile) tile->GetMatrix(); // settled before the workers read it
                        }
                        ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
                        {
                            for (uint32_t tile = begin; tile < end; ++tile)
                            {
                                if (tiles[tile]) ground_keys[tile] = terrain->GetScatterGroundKey(tile, tiles[tile]);
                            }
                        }, tile_count);
                        // rock formations reach into other tiles
                        ground_key_all = generated_cache::HashBytes(ground_keys.data(), ground_keys.size() * sizeof(uint64_t));
                    }
                    ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
                    {
                        for (uint32_t work = begin; work < end; ++work)
                        {
                            const auto& job = jobs[work / size];
                            const uint32_t tile = tile_order[first + work % size];
                            auto& read = pending->reads[work];
                            read.variants = static_cast<uint32_t>(job.palette.size());
                            if (!tile_ids[tile]) continue;
                            if (prefilter_active)
                                read.placed_key = terrain->GetScatterPlacedKey(tile, *job.layer, &job.bounds, (job.layer->mountain_rocks ? ground_key_all : ground_keys[tile]) + read.variants);
                            // the key of the raw transforms takes longer to work out, so only when they are needed
                            if (!prefilter_active || !generated_cache::Contains(generated_cache::Path(resources, "scatter_placed", read.placed_key), read.placed_key))
                                read.key = terrain->GetScatterCacheKey(tile, *job.layer, &job.bounds);
                        }
                    }, count);
                    auto load = [data = pending, resources, count]()
                    {
                        ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
                        {
                            vector<float> coverage;
                            for (uint32_t work = begin; work < end; ++work)
                            {
                                auto& read = data->reads[work];
                                if (!read.key && read.placed_key)
                                {
                                    read.finished = load_scatter_parts(generated_cache::Path(resources, "scatter_placed", read.placed_key), read.placed_key,
                                        read.parts, read.variants, read.coverage, read.placed);
                                    continue;
                                }
                                if (!read.key) continue;
                                coverage.clear();
                                read.hit = generated_cache::Load(generated_cache::Path(resources, "scatter", read.key), read.key,
                                    read.transforms, coverage) && coverage.size() == 1 && std::isfinite(coverage[0]);
                                if (read.hit) read.coverage = coverage[0];
                            }
                        }, count);
                    };
                    if (prefilter_active)
                        ready = ThreadPool::AddTask(std::move(load)).share();
                    else
                        load();
                };
                if (!pending) read_batch(order_done);
                if (ready.valid())
                {
                    if (ready.wait_for(chrono::milliseconds(prefilter_active ? 20 : 0)) != future_status::ready)
                        return false;
                    ready.get();
                    ready = {};
                }
                for (uint32_t work = 0; work < pending->reads.size(); ++work)
                {
                    auto& job = jobs[work / batch_size];
                    const uint32_t tile = batch_tiles[work % batch_size];
                    auto& read = pending->reads[work];
                    // the file was there and could not be read, place these again
                    if (!read.finished && !read.key && tiles[tile]) read.key = terrain->GetScatterCacheKey(tile, *job.layer, &job.bounds);
                    job.cache_keys[tile] = read.key;
                    job.cache_hits[tile] = read.hit || read.finished;
                    if (read.finished)
                    {
                        job.coverage[tile] = read.coverage;
                        ++job.finished;
                    }
                    if (read.hit)
                    {
                        job.transforms[tile] = std::move(read.transforms);
                        job.coverage[tile] = read.coverage;
                    }
                }
                vector<uint32_t> missing;
                for (uint32_t tile : batch_tiles)
                {
                    bool needs_triangles = false;
                    for (auto& job : jobs)
                    {
                        if (job.cache_hits[tile]) ++job.hits;
                        else { ++job.misses; needs_triangles = true; }
                    }
                    if (needs_triangles) missing.push_back(tile);
                }
                const auto temporary_tiles = terrain->EnsurePlacementData(missing);

                // Every (layer, tile) pair has independent deterministic output.
                // Dispatch them together instead of repeatedly using only four
                // workers while the rest of the pool sits idle between layers.
                auto place = [&jobs, &tiles, &tile_order, &resources, terrain, order_done, batch_size](uint32_t begin, uint32_t end)
                {
                    for (uint32_t work = begin; work < end; ++work)
                    {
                        scatter_job& job = jobs[work / batch_size];
                        const uint32_t tile_index = tile_order[order_done + work % batch_size];
                        if (tiles[tile_index] && !job.cache_hits[tile_index])
                        {
                            terrain->FindTransforms(tile_index, *job.layer, job.transforms[tile_index],
                                &job.coverage[tile_index], &job.bounds);
                            const uint64_t key = job.cache_keys[tile_index];
                            generated_cache::Save(generated_cache::Path(resources, "scatter", key), key,
                                job.transforms[tile_index], vector<float>{job.coverage[tile_index]});
                        }
                    }
                };
                if (!missing.empty()) ThreadPool::ParallelLoop(place, static_cast<uint32_t>(jobs.size()) * batch_size);
                // Every layer has sampled these tiles. Only the resulting transforms are needed now.
                terrain->ReleasePlacementData(temporary_tiles);

                for (scatter_job& job : jobs)
                {
                    job.placed_batch = 0;
                    for (uint32_t order_index = order_done; order_index < order_end; order_index++)
                    {
                        const uint32_t tile_index = tile_order[order_index];
                        const auto& read          = pending->reads[size_t(&job - jobs.data()) * batch_size + order_index - order_done];
                        job.placed_batch         += read.finished ? read.placed : job.transforms[tile_index].size();
                        job.coverage_sum         += job.coverage[tile_index];
                    }
                    job.placed += job.placed_batch;
                }

                // the tiles done so far are a fair sample of the map, guessing the total from them keeps the
                // instance buffer from growing once per batch, and the guess can never sit under what is
                // already placed because there are always at least as many tiles left as sampled
                uint64_t slots_projected = 1;
                uint64_t extra_parts = 0;
                for (const scatter_job& job : jobs)
                {
                    const uint64_t projected = (static_cast<uint64_t>(job.placed) * tile_count) / order_end;
                    slots_projected += projected;
                    extra_parts += projected * (job.slots_per_instance - 1);
                }
                // Sibling parts share one range beyond the prefix indexed by the wind cache.
                slots_projected += min<uint64_t>(extra_parts, TREE_WIND_CACHE_CAPACITY);
                // Loading builds the global buffer once after all instances are
                // known. Extrapolating a dense early tile wastes hundreds of MB.
                if (!World::IsPreparing()) GeometryBuffer::Reserve(0, 0, 0, 0, 0, static_cast<uint32_t>(slots_projected));

                // Join bounds work once for the entire tile batch. Per-variant
                // joins repeatedly leave most workers idle on small plant sets.
                scatter_ms += pending->timer.GetElapsedTimeMs();
                const auto reads = std::move(pending);
                pending.reset();
                const Stopwatch pack_timer;
                vector<ScatterTile> filters(prefilter_active ? batch_size : 0);
                if (prefilter_active)
                {
                    for (uint32_t k = 0; k < batch_size; ++k)
                        if (Entity* tile = any_of(jobs.begin(), jobs.end(), [&](const scatter_job& job) { return !reads->reads[size_t(&job - jobs.data()) * batch_size + k].finished; }) ? tiles[batch_tiles[k]] : nullptr)
                            filters[k].Build(tile, prefilter_pads);
                }
                for (auto& job : jobs) job.parts.resize(batch_size * job.palette.size());
                // Claim work across layers. Otherwise each tiny variant starts and
                // joins a separate parallel loop and waits on its densest tile.
                ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
                {
                    for (uint32_t work = begin; work < end; ++work)
                    {
                        auto& job = jobs[work / batch_size];
                        const uint32_t k = work % batch_size;
                        const uint32_t tile = batch_tiles[k];
                        if (!tiles[tile]) continue;
                        const uint32_t variants = static_cast<uint32_t>(job.palette.size());
                        ScatterPart* parts = job.parts.data() + k * variants;
                        auto& read = reads->reads[work];
                        if (read.finished)
                        {
                            move(read.parts.begin(), read.parts.end(), parts);
                            continue;
                        }
                        prepare_scatter_tile(job.transforms[tile], *job.layer, tile, variants, parts,
                            prefilter_active ? terrain : nullptr, prefilter_active ? &filters[k] : nullptr);
                        vector<Matrix>().swap(job.transforms[tile]);
                        if (read.placed_key)
                        {
                            save_scatter_parts(generated_cache::Path(resources, "scatter_placed", read.placed_key), read.placed_key, parts, variants, job.coverage[tile]);
                        }
                    }
                }, static_cast<uint32_t>(jobs.size()) * batch_size);
                pack_ms += pack_timer.GetElapsedTimeMs();

                // Keep only one batch in flight. While this thread publishes
                // entities in order, workers can read the next batch's bakes.
                if (prefilter_active && order_end < tile_count)
                {
                    read_batch(order_end);
                    scatter_ms += pending->timer.GetElapsedTimeMs();
                }
                const Stopwatch attach_timer;
                vector<Render*> bounds_pending;
                for (scatter_job& job : jobs)
                {
                    if (job.placed_batch == 0)
                    {
                        continue;
                    }

                    attach_scatter_layer(
                        job.palette,
                        *job.layer,
                        tiles,
                        job.parts,
                        tile_order,
                        order_done,
                        order_end,
                        terrain->GetBlendHeight(),
                        World::IsPreparing() ? &bounds_pending : nullptr,
                        prefilter_active ? terrain : nullptr
                    );
                    job.parts.clear();

                    // the editor reads this while the scatter runs, keeping it live makes the props count
                    // climb instead of jumping once at the end
                    job.layer->instance_count = static_cast<uint32_t>(job.placed);
                }

                attach_ms += attach_timer.GetElapsedTimeMs();
                const Stopwatch bounds_timer;
                Render::RefreshBounds(bounds_pending);
                bounds_ms += bounds_timer.GetElapsedTimeMs();
                if (pending) pending->timer.Start(); // only count unhidden read time
                order_done += batch_size;
                return false;
            }

            for (const scatter_job& job : jobs)
            {
                job.layer->instance_count = static_cast<uint32_t>(job.placed);
                job.layer->coverage       = job.coverage_sum / static_cast<float>(tile_count);
                SP_LOG_INFO("Scatter bake '%s': %u hits (%u finished), %u misses (missing/stale/invalid)",
                    job.layer->name.c_str(), job.hits, job.finished, job.misses);

                if (job.placed == 0)
                {
                    SP_LOG_WARNING(
                        "terrain scatter '%s': the rules accepted no ground, loosen the slope, height or mask gates",
                        job.layer->name.c_str()
                    );
                    continue;
                }

                SP_LOG_INFO(
                    "terrain scatter '%s': %zu instances, rules accepted %.1f%% of the surface",
                    job.layer->name.c_str(),
                    job.placed,
                    job.layer->coverage * 100.0f
                );
            }

            // a slot nobody claimed this pass has to be switched off, otherwise it keeps drawing the mesh
            // and the rules it was given the last time round
            for (uint32_t slot = 0; slot < renderer_max_gpu_scatter_slots; slot++)
            {
                if (!gpu_slot_pushed[slot])
                {
                    Renderer::DisableGpuScatter(slot);
                }
            }

            const Stopwatch finalization;
            terrain->OnBiomePropsPopulated(prefilter_active);
            SP_LOG_INFO("Vegetation preparation: scatter %.2f ms, pack/filter %.2f ms, entities %.2f ms, bounds %.2f ms, finalization %.2f ms",
                scatter_ms, pack_ms, attach_ms, bounds_ms, finalization.GetElapsedTimeMs());
            return true;
        };

        // The editor gets a frame after every batch. A load has nothing to show in between and only keeps its screen
        // alive, a whole frame per batch took longer than the batches themselves.
        return [step = std::move(step), prefilter_active]() mutable -> bool
        {
            constexpr double slice_ms = 120.0;
            const Stopwatch slice;
            do
            {
                if (step()) return true;
            }
            while (prefilter_active && World::IsPreparing() && slice.GetElapsedTimeMs() < slice_ms);
            return false;
        };
    }

    void WorldHelpers::RepopulateTerrainProps(Terrain* terrain, const vector<uint32_t>& tile_indices)
    {
        if (!terrain || !terrain->GetEntity() || tile_indices.empty() || !terrain->GetSpawnBiomeProps())
        {
            return;
        }

        Entity* terrain_entity    = terrain->GetEntity();
        const uint32_t tile_axis  = max(terrain->GetTileCountAxis(), 1u);
        const uint32_t tile_count = tile_axis * tile_axis;

        // only the tiles asked for, everything else keeps the props it has
        vector<Entity*> tiles(tile_count, nullptr);
        for (Entity* child : terrain_entity->GetChildren())
        {
            const int tile_index = Terrain::ParseTileIndex(child);
            if (tile_index < 0 || static_cast<uint32_t>(tile_index) >= tile_count)
            {
                continue;
            }

            if (find(tile_indices.begin(), tile_indices.end(), static_cast<uint32_t>(tile_index)) != tile_indices.end())
            {
                tiles[static_cast<uint32_t>(tile_index)] = child;
            }
        }

        // the old props on these tiles go first, and their seeds with them, so a pad passing over
        // later cannot bring back an instance that no longer exists
        array<TerrainScatterLayer, terrain_scatter_max>& layers = terrain->GetScatterLayers();
        size_t removed_roots = 0;
        for (uint32_t tile_index : tile_indices)
        {
            Entity* tile = tile_index < tile_count ? tiles[tile_index] : nullptr;
            if (!tile)
            {
                continue;
            }

            // the name test is safe here, a tile subtree holds no mesh prototypes
            vector<Entity*> doomed;
            for (Entity* child : tile->GetChildren())
            {
                if (child && (child->HasTag(terrain_prop_tag) || is_terrain_prop_name(child->GetObjectName())))
                {
                    doomed.push_back(child);
                }
            }

            for (Entity* prop : doomed)
            {
                // the layer count comes down by what this root held, one instanced part is enough
                // to read it, every part of a clone carries the same instance list
                for (TerrainScatterLayer& layer : layers)
                {
                    if (layer.name != prop->GetObjectName())
                    {
                        continue;
                    }

                    vector<Entity*> parts;
                    parts.push_back(prop);
                    prop->GetDescendants(&parts);
                    for (Entity* part : parts)
                    {
                        Render* render = part ? part->GetComponent<Render>() : nullptr;
                        if (render && render->HasInstancing())
                        {
                            const uint32_t count = render->GetInstanceCount();
                            layer.instance_count = layer.instance_count > count ? layer.instance_count - count : 0;
                            break;
                        }
                    }
                    break;
                }

                terrain->ForgetPropSeeds(prop);
                World::RemoveEntity(prop);
                removed_roots++;
            }
        }

        // the scatter rules read the placement triangles, and those still describe the ground
        // from before the edit
        terrain->RefreshPlacementData(tile_indices);

        struct scatter_job
        {
            TerrainScatterLayer* layer = nullptr;
            Mesh* mesh                 = nullptr;
            vector<Mesh*> palette;
            BoundingBox bounds;
            vector<vector<Matrix>> transforms;
            size_t placed              = 0;
        };
        vector<scatter_job> jobs;
        jobs.reserve(terrain_scatter_max);

        for (uint32_t layer_index = 0; layer_index < terrain_scatter_max; layer_index++)
        {
            TerrainScatterLayer& layer = layers[layer_index];
            if (!terrain->IsScatterActive(layer))
            {
                continue;
            }

            // grass and detail are gpu passes over the height map, they follow the edit on their own
            if (layer.kind == TerrainScatterKind::Grass || layer.kind == TerrainScatterKind::Detail)
            {
                continue;
            }

            Mesh* mesh = resolve_scatter_mesh(layer.mesh_path);
            if (!mesh)
            {
                continue;
            }

            scatter_job& job = jobs.emplace_back();
            job.layer        = &layer;
            job.mesh         = mesh;
            job.palette      = resolve_scatter_palette(mesh, layer);
            for (Mesh* variant : job.palette) job.bounds.Merge(scatter_mesh_bounds(variant));
            job.transforms.resize(tile_count);
        }

        if (jobs.empty())
        {
            terrain->OnBiomePropsRepopulated(tile_indices);
            return;
        }

        const uint32_t order_count = static_cast<uint32_t>(tile_indices.size());
        for (scatter_job& job : jobs)
        {
            auto place = [&job, &tiles, &tile_indices, terrain](uint32_t start_index, uint32_t end_index)
            {
                for (uint32_t order_index = start_index; order_index < end_index; order_index++)
                {
                    const uint32_t tile_index = tile_indices[order_index];
                    if (tile_index >= tiles.size() || !tiles[tile_index])
                    {
                        continue;
                    }

                    terrain->FindTransforms(tile_index, *job.layer, job.transforms[tile_index], nullptr, &job.bounds);
                }
            };
            ThreadPool::ParallelLoop(place, order_count);

            for (uint32_t tile_index : tile_indices)
            {
                if (tile_index < tile_count)
                {
                    job.placed += job.transforms[tile_index].size();
                }
            }
        }

        for (scatter_job& job : jobs)
        {
            if (job.placed == 0)
            {
                continue;
            }

            const uint32_t variants = static_cast<uint32_t>(job.palette.size());
            vector<ScatterPart> parts(order_count * variants);
            ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
            {
                for (uint32_t k = begin; k < end; ++k)
                {
                    const uint32_t tile = tile_indices[k];
                    if (tile < tile_count && tiles[tile])
                        prepare_scatter_tile(job.transforms[tile], *job.layer, tile, variants, parts.data() + k * variants);
                }
            }, order_count);
            attach_scatter_layer(
                job.palette,
                *job.layer,
                tiles,
                parts,
                tile_indices,
                0,
                order_count,
                terrain->GetBlendHeight()
            );

            job.layer->instance_count += static_cast<uint32_t>(job.placed);
        }

        SP_LOG_INFO(
            "terrain scatter: re-placed %u tiles, %zu prop roots replaced",
            order_count,
            removed_roots
        );

        terrain->OnBiomePropsRepopulated(tile_indices);
    }

    void WorldHelpers::Clear()
    {
        // procedural grass references a mesh and a material owned by these vectors,
        // the caller is expected to disable it first so the renderer drops its references
        builtin_meshes.clear();
        prefab_meshes.clear();
        trunk_capsules.clear();
        scatter_materials.clear();
        scatter_material_owners.clear();
        scatter_layer_materials.clear();
        builder_meshes.clear();
        builder_materials.clear();
    }
}
