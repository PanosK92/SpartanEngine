/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ========================================
#include "pch.h"
#include <sol/sol.hpp>
#include "scripting.h"
#include "scripting_internal.h"
#include "visual/visual_api_reflection.h"
#include "../world/entity.h"
#include "../world/components/render.h"
#include "../geometry/mesh.h"
#include "../rendering/materials/material.h"
#include "../rendering/renderer.h"
#include "../resource/resource_cache.h"
//===================================================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan::scripting
{
    namespace
    {
        void register_mesh(sol::state_view State)
        {
            visual::enumeration<MeshFlags>(State, "MeshFlags", {
                {"ImportRemoveRedundantData",       MeshFlags::ImportRemoveRedundantData},
                {"ImportLights",                    MeshFlags::ImportLights},
                {"ImportCombineMeshes",             MeshFlags::ImportCombineMeshes},
                {"ImportGenerateSmoothNormals",     MeshFlags::ImportGenerateSmoothNormals},
                {"PostProcessNormalizeScale",       MeshFlags::PostProcessNormalizeScale},
                {"PostProcessOptimize",             MeshFlags::PostProcessOptimize},
                {"PreserveSourceGeometry",          MeshFlags::PreserveSourceGeometry},
                // Older project packages mask these Lua constants while loading character meshes.
                // Both are inert. All static meshes are cooked from the authored surface.
                {"PostProcessGenerateLods",         static_cast<MeshFlags>(0)},
                {"PostProcessPreserveLod0",         static_cast<MeshFlags>(0)},
                {"PostProcessPreserveTerrainEdges", MeshFlags::PostProcessPreserveTerrainEdges}
            });

            visual::usertype<Mesh>(State, "Mesh",
                "SaveToFile",               &Mesh::SaveToFile,
                "LoadFromFile",             &Mesh::LoadFromFile,
                "Clear",                    &Mesh::Clear,
                "GetVertexCount",           &Mesh::GetVertexCount,
                "GetIndexCount",            &Mesh::GetIndexCount,
                "GetRootEntity",            &Mesh::GetRootEntity,
                "GetDefaultFlags",          &Mesh::GetDefaultFlags,
                // a visual only copy of the root hierarchy that draws its own skinned instance, so several animators can share one model
                "InstantiateSkinned", [](Mesh& self) -> Entity*
                {
                    Entity* template_root = self.GetRootEntity();
                    if (!template_root)
                    {
                        return nullptr;
                    }

                    std::shared_ptr<Mesh> instance = self.CreateSkinnedInstance();
                    if (!instance)
                    {
                        return nullptr;
                    }

                    Entity* root = template_root->CloneVisualOnly();
                    if (!root)
                    {
                        return nullptr;
                    }
                    instance->SetRootEntity(root);

                    // the renders hold the instance alive from here on
                    std::vector<Entity*> nodes = { root };
                    root->GetDescendants(&nodes);
                    for (Entity* node : nodes)
                    {
                        Render* render = node ? node->GetComponent<Render>() : nullptr;
                        if (render && render->GetMesh() == &self)
                        {
                            render->SetMesh(instance.get(), render->GetSubMeshIndex());
                        }
                    }

                    return root;
                }
            );
        }

        void register_render(sol::state_view State)
        {
            visual::enumeration<MeshType>(State, "MeshType", {
                {"Cube",     MeshType::Cube},
                {"Quad",     MeshType::Quad},
                {"Sphere",   MeshType::Sphere},
                {"Cylinder", MeshType::Cylinder},
                {"Cone",     MeshType::Cone},
                {"Max",      MeshType::Max}
            });

            visual::enumeration<RenderFlags>(State, "RenderFlags", {
                {"CastsShadows",             RenderFlags::CastsShadows},
                {"ExcludeFromRayTracing",    RenderFlags::ExcludeFromRayTracing},
                {"ExcludeFromPrimaryCamera", RenderFlags::ExcludeFromPrimaryCamera}
            });

            visual::usertype<Render>(State, "Render",
                sol::base_classes,              sol::bases<Component>(),
                "GetDecalCount",                &Render::GetDecalCount,
                "ClearDecals",                  &Render::ClearDecals,
                "ClearImprints",                &Render::ClearImprints,
                "AddImprint", [](Render& self, const Vector3& position, const Quaternion& rotation, const Vector3& half_size, const Vector4& color, float roughness, float depth, const string& material_path)
                {
                    if (self.HasInstancing() || !position.IsFinite() || !half_size.IsFinite() ||
                        half_size.x <= 0 || half_size.y <= 0 || half_size.z <= 0 || !isfinite(depth) || depth <= 0 || !isfinite(roughness))
                        return false;

                    auto source = ResourceCache::Load<Material>(material_path);
                    if (!source || !source->GetTexture(MaterialTextureType::Height)) return false;
                    if (source->GetResourceState() == ResourceState::Max) source->PrepareForGpu();

                    DecalParameters decal;
                    decal.kind = 2;
                    decal.world_to_decal = Matrix(position, rotation, half_size).Inverted();
                    if (!decal.world_to_decal.IsFinite()) return false;
                    decal.color = Vector4(color.x, color.y, color.z, std::clamp(color.w, 0.0f, 1.0f));
                    decal.surface = Vector4(std::clamp(roughness, 0.0f, 1.0f), depth, 0.0f, 0.0f);
                    self.AddDecal(decal, source.get());
                    return true;
                },
                "AddDecal", [](Render& self, const Vector3& position, const Quaternion& rotation, const Vector3& half_size, const Vector4& color, float roughness, float relief, float seed, Material* source)
                {
                    if (!position.IsFinite() || !half_size.IsFinite() || half_size.x <= 0 || half_size.y <= 0 || half_size.z <= 0)
                    {
                        return;
                    }
                    DecalParameters decal;
                    decal.world_to_decal = Matrix(position, rotation, half_size).Inverted();
                    decal.color = Vector4(color.x, color.y, color.z, std::clamp(color.w, 0.0f, 1.0f));
                    decal.surface = Vector4(std::clamp(roughness, 0.0f, 1.0f), std::clamp(relief, 0.0f, 0.01f), seed, 0.0f);
                    self.AddDecal(decal, source);
                },
                "GetMaterialName",              &Render::GetMaterialName,
                "GetBoundingBox",               &Render::GetBoundingBox,
                "GetMaterial",                  &Render::GetMaterial,
                "SetMesh", sol::overload(
                    [](Render& self, Mesh* mesh)                          { self.SetMesh(mesh); },
                    [](Render& self, Mesh* mesh, uint32_t sub_mesh_index) { self.SetMesh(mesh, sub_mesh_index); },
                    [](Render& self, MeshType type)                       { self.SetMesh(type); }
                ),
                "SetMaterial", sol::overload(
                    [](Render& self, std::shared_ptr<Material> material)
                    {
                        if (material)
                        {
                            self.SetMaterial(material);
                        }
                    },
                    [](Render& self, Material* material)
                    {
                        // GetMaterial returns a raw view of the cached object. Recover
                        // that exact owner, even when other assets share its name.
                        if (material)
                        {
                            if (auto cached = material->weak_from_this().lock())
                            {
                                self.SetMaterial(std::static_pointer_cast<Material>(cached));
                            }
                        }
                    },
                    [](Render& self, const std::string& file_path)
                    {
                        self.SetMaterial(file_path);
                    }
                ),
                "SetDefaultMaterial",           &Render::SetDefaultMaterial,
                "SetMaxRenderDistance",         &Render::SetMaxRenderDistance,
                "SetMaxShadowDistance",         &Render::SetMaxShadowDistance,
                "HasFlag", [](const Render& self, RenderFlags flag) { return self.HasFlag(flag); },
                "SetFlag", [](Render& self, RenderFlags flag, bool enable) { self.SetFlag(flag, enable); }
            );
        }

    }

    void register_components_rendering(sol::state_view state)
    {
        register_mesh(state);
        register_render(state);
        register_components_effects(state);
    }
}
