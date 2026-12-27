/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ================================
#include "pch.h"
#include "../../profiling/world_work.h"
#include "../../profiling/profiler.h"
#include "../../core/engine.h"
#include <map>
#include <cstring>
#include "../transform_io.h"
#include "render.h"
#include "instance_stream.h"
#include "camera.h"
#include "physics.h"
#include "../entity.h"
#include "rhi/buffer.h"
#include "rhi/device.h"
#include "rhi/acceleration_structure.h"
#include "../../file_system/file_system.h"
#include "../../resource/resource_cache.h"
#include "../../rendering/renderer.h"
#include "../../rendering/materials/material.h"
#include "../../rendering/resources/geometry_buffer.h"
#include "../../geometry/mesh.h"
#include "../../geometry/generated_cache.h"
#include "../../core/thread_pool.h"
SP_WARNINGS_OFF
#include "../../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//===========================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    void Render::AddDecal(const DecalParameters& world_decal, Material* source_material)
    {
        if (!world_decal.world_to_decal.IsFinite() || HasInstancing()) return;
        // An imprint can be the only reference to a material in the scene.
        if (world_decal.kind == 2) Renderer::InvalidateMaterialList();
        DecalParameters decal = world_decal;
        decal.world_to_decal = m_entity_ptr->GetMatrix() * world_decal.world_to_decal;
        // Keep up to 16 damage marks; fresh dirt must not silently repair scratched paint.
        const auto scratch_count = std::count_if(m_decals.begin(), m_decals.end(),
            [](const Decal& d) { return d.parameters.kind == 1; });
        if ((decal.kind == 1 && scratch_count >= 16) || m_decals.size() == decal_capacity)
        {
            const bool replace_scratch = decal.kind == 1 && scratch_count >= 16;
            const auto oldest = std::find_if(m_decals.begin(), m_decals.end(),
                [replace_scratch](const Decal& d) { return (d.parameters.kind == 1) == replace_scratch; });
            if (oldest != m_decals.end())
            {
                if (oldest->parameters.kind == 2) Renderer::InvalidateMaterialList();
                m_decals.erase(oldest);
            }
        }
        m_decals.push_back({decal, source_material});
        m_scene->has_decals = true;
    }

    void Render::ClearDecals()
    {
        if (m_decals.empty()) return;
        m_decals.clear();
        m_scene->has_decals = false;
        Renderer::InvalidateMaterialList();
    }

    void Render::ClearImprints()
    {
        if (std::erase_if(m_decals, [](const Decal& d) { return d.parameters.kind == 2; }))
        {
            m_scene->has_decals = !m_decals.empty();
            Renderer::InvalidateMaterialList();
        }
    }

    bool Render::ExcludesTerrainBlend() const
    {
        return HasFlag(RenderFlags::ExcludeFromTerrainBlend) || m_entity_ptr->IsDynamic();
    }

    namespace
    {
        const GeometryRange* get_geometry_range(Mesh* mesh, uint32_t sub_mesh_index)
        {
            if (!mesh || sub_mesh_index >= mesh->GetSubMeshCount())
            {
                return nullptr;
            }

            const SubMesh& sub_mesh = mesh->GetSubMesh(sub_mesh_index);
            return sub_mesh.HasGeometry() ? &sub_mesh.root : nullptr;
        }
    }

    Render::Render(Entity* entity) : Component(entity), m_scene(std::make_unique<RenderSceneData>())
    {
        m_scene->entity = entity;
        m_scene->render = this;
        SetEntityActive(entity->GetActive());
        World::InvalidateRenderSceneData(entity);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_material_default, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_owned_mesh, shared_ptr<Mesh>);
        RegisterAttribute("m_material", "Material*", [this]() { return m_scene->material; },
            [this](const std::any& value) { m_scene->material = std::any_cast<Material*>(value); Renderer::InvalidateMaterialList(); });
        RegisterAttribute("m_flags", "uint32_t", [this]() { return m_scene->flags; },
            [this](const std::any& value) { m_scene->flags = std::any_cast<uint32_t>(value); });
        RegisterAttribute("m_mesh", "Mesh*", [this]() { return m_scene->mesh; },
            [this](const std::any& value) { m_scene->mesh = std::any_cast<Mesh*>(value); });
        RegisterAttribute("m_bounding_box", "BoundingBox", [this]() { return m_scene->bounding_box; },
            [this](const std::any& value) { m_scene->bounding_box = std::any_cast<BoundingBox>(value); InvalidateSpatialBounds(); });
        RegisterAttribute("m_bounding_box_mesh", "BoundingBox", [this]() { return m_bounding_box_mesh; },
            [this](const std::any& value) { m_bounding_box_mesh = std::any_cast<BoundingBox>(value); m_bounding_box_dirty = true; InvalidateSpatialBounds(); });
        RegisterAttribute("m_sub_mesh_index", "uint32_t", [this]() { return m_scene->sub_mesh_index; },
            [this](const std::any& value) { m_scene->sub_mesh_index = std::any_cast<uint32_t>(value); });
        RegisterAttribute("m_bounding_box_dirty", "bool", [this]() { return m_bounding_box_dirty; },
            [this](const std::any& value) { m_bounding_box_dirty = std::any_cast<bool>(value); InvalidateSpatialBounds(); });
        RegisterAttribute("m_instances", "vector<Instance>", [this]() { return m_scene->instances.Get(); },
            [this](const std::any& value) { SetInstances(std::any_cast<const vector<Instance>&>(value)); });
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_transform_previous, Matrix);
        RegisterAttribute("m_max_distance_render", "float", [this]() { return m_scene->max_distance_render; },
            [this](const std::any& value) { m_scene->max_distance_render = std::any_cast<float>(value); });
        RegisterAttribute("m_max_distance_shadow", "float", [this]() { return m_scene->max_distance_shadow; },
            [this](const std::any& value) { m_scene->max_distance_shadow = std::any_cast<float>(value); });
        RegisterAttribute("m_distance_squared", "float", [this]() { return m_scene->distance_squared; },
            [this](const std::any& value) { m_scene->distance_squared = std::any_cast<float>(value); });
        RegisterAttribute("m_is_visible", "bool", [this]() { return m_scene->is_visible; },
            [this](const std::any& value) { m_scene->is_visible = std::any_cast<bool>(value); });
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_previous_lights, uint64_t);
    }

    Render::~Render()
    {
        // Entity::RemoveComponentByType invalidates component edits. Whole-entity
        // removal invalidates the view only if the render was still published.
        Renderer::InvalidateMaterialList();
        GetEntity()->WakePhysicsPreTick();
        m_scene->mesh = nullptr;
    }

    void Render::CopyFrom(const Component& source)
    {
        SP_ASSERT(source.GetType() == ComponentType::Render);
        const Render& other = static_cast<const Render&>(source);
        // Copy authored inputs; visibility, LOD, bounds, history and GPU ranges belong to this entity.
        m_owned_mesh = other.m_owned_mesh;
        if (other.m_scene->mesh) SetMesh(other.m_scene->mesh, other.m_scene->sub_mesh_index);
        else ClearMesh();
        m_scene->material = other.m_scene->material;
        Renderer::InvalidateMaterialList();
        m_material_default = other.m_material_default;
        m_material_override = other.m_material_override;
        m_scene->flags = other.m_scene->flags;
        SetMaxRenderDistance(other.GetMaxRenderDistance());
        SetMaxShadowDistance(other.GetMaxShadowDistance());
        m_stream.reset();
        m_scene->instance_lod_distance = other.m_scene->instance_lod_distance;
        if (const auto& stream = other.m_stream)
            m_stream = make_unique<InstanceStream>(stream->path, stream->grid, stream->slot, stream->GetDetail(), stream->lod_distance);
        if (m_stream)
            SetInstances(vector<Instance>{});
        else
            SetInstances(other.m_scene->instances.Get());
        SetEntityActive(GetEntity()->GetActive());
        ClearDecals();
        m_previous_lights = 0;
        m_transform_previous = GetEntity()->GetMatrix();
        Tick();
    }

    void Render::Save(pugi::xml_node& node)
    {
        // mesh, skip procedural meshes as they are not in the resource cache, their owning component regenerates them after load
        const bool is_standard_mesh = m_scene->mesh && m_scene->mesh->GetObjectName().rfind("standard_", 0) == 0;
        const bool is_procedural    = m_scene->mesh && m_scene->mesh->GetObjectName() == "ocean";
        shared_ptr<Mesh> cached_mesh;
        if (m_scene->mesh && !is_procedural && !is_standard_mesh)
        {
            const string& existing_path = m_scene->mesh->GetResourceFilePath();
            cached_mesh = !existing_path.empty()
                ? ResourceCache::GetByPath<Mesh>(existing_path)
                : ResourceCache::GetByName<Mesh>(m_scene->mesh->GetObjectName());
            if (!cached_mesh && !existing_path.empty())
            {
                cached_mesh = ResourceCache::GetByName<Mesh>(m_scene->mesh->GetObjectName());
            }
        }
        const bool is_resolvable    = m_scene->mesh && !is_procedural && (is_standard_mesh || cached_mesh != nullptr);
        // a runtime copy (cloth deforms its own) has no file, the cached original it was made from does
        string mesh_path = is_resolvable && !is_standard_mesh ? m_scene->mesh->GetResourceFilePath() : "";
        if (mesh_path.empty() && cached_mesh)
        {
            mesh_path = cached_mesh->GetResourceFilePath();
        }
        node.append_attribute("mesh_name")      = is_resolvable ? m_scene->mesh->GetObjectName().c_str() : "";
        node.append_attribute("mesh_path")      = mesh_path.c_str();
        node.append_attribute("sub_mesh_index") = m_scene->sub_mesh_index;

        // material
        node.append_attribute("material_name")    = m_scene->material && !m_material_default ? m_scene->material->GetObjectName().c_str() : "";
        node.append_attribute("material_path")    = m_scene->material && !m_material_default ? m_scene->material->GetResourceFilePath().c_str() : "";
        node.append_attribute("material_default") = m_material_default;

        // per-render material overrides, only set fields are written so unset ones keep inheriting from the material
        auto save_override = [&node](const char* name, float v)
        {
            if (MaterialOverride::is_set(v))
            {
                node.append_attribute(name) = v;
            }
        };
        save_override("ovr_uv_tiling_x",    m_material_override.uv_tiling_x);
        save_override("ovr_uv_tiling_y",    m_material_override.uv_tiling_y);
        save_override("ovr_uv_offset_x",    m_material_override.uv_offset_x);
        save_override("ovr_uv_offset_y",    m_material_override.uv_offset_y);
        save_override("ovr_uv_rotation",    m_material_override.uv_rotation);
        save_override("ovr_uv_invert_x",    m_material_override.uv_invert_x);
        save_override("ovr_uv_invert_y",    m_material_override.uv_invert_y);
        save_override("ovr_uv_world_space", m_material_override.uv_world_space);

        // flags (mask runtime-only markers so world saves stay clean)
        node.append_attribute("flags") = m_scene->flags & ~static_cast<uint32_t>(RenderFlags::IsText3D);

        // distances
        node.append_attribute("max_render_distance") = m_scene->max_distance_render;
        node.append_attribute("max_shadow_distance") = m_scene->max_distance_shadow;

        // instances
        pugi::xml_node instances_node;
        const auto* authored = &m_scene->instances.Get();
        if (m_stream)
        {
            auto stream = node.append_child("InstanceStream");
            stream.append_attribute("path") = m_stream->path.c_str();
            stream.append_attribute("grid") = m_stream->grid;
            stream.append_attribute("slot") = m_stream->slot;
            if (m_stream->lod_distance != 0)
                stream.append_attribute("lod_distance") = m_stream->lod_distance;
            if (const auto& detail = m_stream->GetDetail())
            {
                instances_node = stream.append_child("Detail");
                instances_node.append_attribute("group") = detail->group;
                instances_node.append_attribute("limit") = detail->limit;
                instances_node.append_attribute("cost") = detail->cost;
                instances_node.append_attribute("budget") = detail->budget;
                instances_node.append_attribute("radius") = detail->radius;
                instances_node.append_attribute("height") = detail->height;
                authored = &detail->parts;
            }
        }
        else if (!m_scene->instances.empty())
            instances_node = node.append_child("Instances");
        if (instances_node)
        {
            char matrix_text[320];
            for (const auto& instance : *authored)
            {
                pugi::xml_node t_node = instances_node.append_child("Transform");
                const math::Matrix matrix = instance.GetMatrix();
                std::snprintf(
                    matrix_text, sizeof(matrix_text),
                    "%g %g %g %g %g %g %g %g %g %g %g %g %.9g %.9g %.9g %g",
                    matrix.m00, matrix.m01, matrix.m02, matrix.m03,
                    matrix.m10, matrix.m11, matrix.m12, matrix.m13,
                    matrix.m20, matrix.m21, matrix.m22, matrix.m23,
                    matrix.m30, matrix.m31, matrix.m32, matrix.m33
                );
                t_node.append_attribute("matrix") = matrix_text;
            }
        }
    }

    void Render::Load(pugi::xml_node& node)
    {
        // mesh
        const string mesh_name = node.attribute("mesh_name").as_string();
        const string mesh_path = node.attribute("mesh_path").as_string();
        m_scene->sub_mesh_index       = node.attribute("sub_mesh_index").as_uint();
        if (!mesh_name.empty())
        {
            // check for standard meshes first (owned by Renderer, not ResourceCache)
            if (mesh_name == "standard_cube")
            {
                m_scene->mesh = Renderer::GetStandardMesh(MeshType::Cube).get();
            }
            else if (mesh_name == "standard_quad")
            {
                m_scene->mesh = Renderer::GetStandardMesh(MeshType::Quad).get();
            }
            else if (mesh_name == "standard_sphere")
            {
                m_scene->mesh = Renderer::GetStandardMesh(MeshType::Sphere).get();
            }
            else if (mesh_name == "standard_cylinder")
            {
                m_scene->mesh = Renderer::GetStandardMesh(MeshType::Cylinder).get();
            }
            else if (mesh_name == "standard_cone")
            {
                m_scene->mesh = Renderer::GetStandardMesh(MeshType::Cone).get();
            }
            else if (mesh_name == "ocean")
            {
                // procedural clipmap owned by water, rebuilt in water::initialize
            }
            else
            {
                shared_ptr<Mesh> mesh;
                if (!mesh_path.empty())
                {
                    mesh = ResourceCache::GetByPath<Mesh>(mesh_path);
                    if (!mesh && FileSystem::IsFile(mesh_path))
                    {
                        mesh = ResourceCache::Load<Mesh>(mesh_path);
                    }
                }
                if (!mesh)
                {
                    mesh = ResourceCache::GetByName<Mesh>(mesh_name);
                }
                if (mesh)
                {
                    m_scene->mesh = mesh.get();
                }
                else
                {
                    SP_LOG_WARNING("Render::Load - mesh '%s' not found in cache", mesh_name.c_str());
                }
            }
        }
        else if (!mesh_path.empty())
        {
            shared_ptr<Mesh> mesh =
                ResourceCache::GetByPath<Mesh>(mesh_path);
            if (!mesh && FileSystem::IsFile(mesh_path))
            {
                mesh = ResourceCache::Load<Mesh>(mesh_path);
            }
            if (mesh)
            {
                m_scene->mesh = mesh.get();
            }
            else
            {
                SP_LOG_WARNING(
                    "Render::Load - mesh path '%s' was not found",
                    mesh_path.c_str()
                );
            }
        }

        // material
        m_material_default         = node.attribute("material_default").as_bool(true);
        const string material_name = node.attribute("material_name").as_string();
        const string material_path = node.attribute("material_path").as_string();
        if (!material_name.empty() && !m_material_default)
        {
            shared_ptr<Material> material;
            if (!material_path.empty())
            {
                material = ResourceCache::GetByPath<Material>(
                    material_path
                );
                if (!material && FileSystem::IsFile(material_path))
                {
                    material = ResourceCache::Load<Material>(
                        material_path
                    );
                }
            }
            if (!material)
            {
                material = ResourceCache::GetByName<Material>(
                    material_name
                );
            }
            if (material)
            {
                SetMaterial(material);
            }
        }
        else if (m_material_default)
        {
            // defer default material assignment - renderer may not be ready during load
            m_needs_default_material = true;
        }

        // flags
        m_scene->flags = node.attribute("flags").as_uint();

        // distances
        m_scene->max_distance_render = node.attribute("max_render_distance").as_float(FLT_MAX);
        m_scene->max_distance_shadow = node.attribute("max_shadow_distance").as_float(FLT_MAX);

        // per-render material overrides, missing attributes keep the nan default which means inherit
        auto load_override = [&node](const char* name, float& target)
        {
            if (auto attr = node.attribute(name))
            {
                target = attr.as_float();
            }
        };
        load_override("ovr_uv_tiling_x",    m_material_override.uv_tiling_x);
        load_override("ovr_uv_tiling_y",    m_material_override.uv_tiling_y);
        load_override("ovr_uv_offset_x",    m_material_override.uv_offset_x);
        load_override("ovr_uv_offset_y",    m_material_override.uv_offset_y);
        load_override("ovr_uv_rotation",    m_material_override.uv_rotation);
        load_override("ovr_uv_invert_x",    m_material_override.uv_invert_x);
        load_override("ovr_uv_invert_y",    m_material_override.uv_invert_y);
        load_override("ovr_uv_world_space", m_material_override.uv_world_space);

        // instances
        vector<Instance> loaded_instances;
        const auto stream = node.child("InstanceStream");
        pugi::xml_node instances_node = stream ? stream.child("Detail") : node.child("Instances");
        m_stream.reset();
        m_scene->instance_lod_distance = 0.0f;
        if (instances_node)
        {
            for (pugi::xml_node t_node : instances_node.children("Transform"))
            {
                math::Matrix matrix;
                if (read_transform(t_node.attribute("matrix").as_string(),
                    matrix.m00, matrix.m01, matrix.m02, matrix.m03,
                    matrix.m10, matrix.m11, matrix.m12, matrix.m13,
                    matrix.m20, matrix.m21, matrix.m22, matrix.m23,
                    matrix.m30, matrix.m31, matrix.m32, matrix.m33))
                {
                    loaded_instances.emplace_back().SetMatrix(matrix);
                }
            }
        }

        if (stream)
        {
            shared_ptr<InstanceStream::Detail> detail;
            if (instances_node)
            {
                detail = make_shared<InstanceStream::Detail>();
                detail->group = instances_node.attribute("group").as_uint();
                detail->limit = instances_node.attribute("limit").as_uint();
                detail->cost = instances_node.attribute("cost").as_uint(1);
                detail->budget = instances_node.attribute("budget").as_uint(detail->limit);
                detail->radius = instances_node.attribute("radius").as_float();
                detail->height = instances_node.attribute("height").as_float();
                detail->parts.swap(loaded_instances);
            }
            m_stream = make_unique<InstanceStream>(stream.attribute("path").as_string(),
                stream.attribute("grid").as_uint(), stream.attribute("slot").as_uint(), move(detail), stream.attribute("lod_distance").as_float());
            m_scene->instance_lod_distance = m_stream->lod_distance;
            if (!m_stream->Valid())
                SP_LOG_ERROR("Invalid instance stream or grid slot: %s", m_stream->path.c_str());
        }

        // use the resident geometry bounds, copying every vertex here used to dominate entity load time
        if (m_scene->mesh && HasGeometry())
        {
            m_bounding_box_mesh = GetGeometryBounds();
        }

        // update instance buffer and bounding boxes
        if (!loaded_instances.empty() || HasInstancing() || m_global_instance_offset != 0)
        {
            TakeInstances(move(loaded_instances));
        }
        if (m_scene->instances.empty() && m_scene->mesh)
        {
            Tick();
        }
        SetEntityActive(GetEntity()->GetActive());
    }

    void Render::InvalidateSpatialBounds()
    {
        if (Physics* physics = GetEntity()->GetComponent<Physics>(); physics && physics->StreamsCollision())
            World::NotifyCollisionChanged(GetEntity());
        if (!m_spatial_dirty.exchange(true, memory_order_relaxed))
        {
            m_scene->static_bounds_current.store(false, memory_order_relaxed);
            World::NotifyRenderBoundsChanged(this);
        }
    }

    void Render::Tick()
    {
        m_scene->visibility_tick = World::GetWorkCounterTick();
        CountWorldWork(WorldWork::render_tick_calls);
        const bool was_visible = m_scene->is_visible;
        // deferred default material assignment (renderer may not be ready during load)
        if (m_needs_default_material)
        {
            if (Renderer::GetStandardMaterial())
            {
                SetDefaultMaterial();
                m_needs_default_material = false;
            }
        }

        UpdateAabb();
        UpdateFrustumAndDistanceCulling();

        CountWorldWork(WorldWork::render_visible, m_scene->is_visible);
        CountWorldWork(WorldWork::visibility_changes, was_visible != m_scene->is_visible);

    }

    static void cull_scene_data(const RenderSceneData& data, Camera* camera, const Vector3& camera_position)
    {
        CountWorldWork(WorldWork::cull_calls);
        if (!camera)
        {
            data.distance_squared = 0.0f;
            data.is_visible       = true;
            return;
        }

        const BoundingBox& bounding_box = data.bounding_box;
        const Vector3 center  = bounding_box.GetCenter();
        const Vector3 extents = bounding_box.GetExtents();

        // a non finite bbox would crash the frustum culler assert, treat it as invisible
        if (center.IsNaN() || extents.IsNaN())
        {
            SP_LOG_WARNING("non finite bbox on '%s', marking invisible", data.entity ? data.entity->GetObjectName().c_str() : "?");
            data.is_visible       = false;
            data.distance_squared = 0.0f;
            return;
        }

        const float max_distance = data.max_distance_render;
        const float max_distance_sq = max_distance * max_distance;

        if (!data.is_visible && data.distance_squared > max_distance_sq)
        {
            const float cam_move_sq = Vector3::DistanceSquared(camera_position, data.cull_camera_position);
            if (cam_move_sq < 4.0f)
            {
                CountWorldWork(WorldWork::cull_cached_skips);
                return;
            }
        }
        CountWorldWork(WorldWork::cull_tests);
        data.cull_camera_position = camera_position;

        const float radius = max(extents.x, max(extents.y, extents.z)) * 1.7320508f;
        const float reject_distance = max_distance + radius;
        const float center_distance_sq = Vector3::DistanceSquared(camera_position, center);
        if (center_distance_sq > reject_distance * reject_distance)
        {
            data.is_visible       = false;
            data.distance_squared = center_distance_sq;
            return;
        }

        if (!bounding_box.IsInfinite() && !camera->GetFrustum().IsVisible(center, extents))
        {
            data.is_visible = false;
            data.distance_squared = center_distance_sq;
            return;
        }

        data.distance_squared = Vector3::DistanceSquared(camera_position, bounding_box.GetClosestPoint(camera_position));
        data.is_visible       = data.distance_squared <= max_distance_sq;
    }

    void Render::UpdateFrustumAndDistanceCulling()
    {
        Camera* camera = World::GetCamera();
        cull_scene_data(*m_scene, camera, camera ? camera->GetEntity()->GetPosition() : Vector3::Zero);
    }

    void Render::TickStaticVisibility(const RenderSceneData& data, Camera* camera, const Vector3& camera_position, uint64_t tick)
    {
        // The static bounds check already succeeded. Keep the same per-frame
        // culling, temporal state and counters without visiting Render or Entity.
        data.visibility_tick = tick;
        CountWorldWork(WorldWork::render_tick_calls);
        CountWorldWork(WorldWork::bounds_checks);
        const bool was_visible = data.is_visible;
        cull_scene_data(data, camera, camera_position);
        CountWorldWork(WorldWork::render_visible, data.is_visible);
        CountWorldWork(WorldWork::visibility_changes, was_visible != data.is_visible);
    }

    void Render::SetMesh(Mesh* mesh, const uint32_t sub_mesh_index)
    {
        InvalidateSpatialBounds();
        if (!mesh)
        {
            SP_LOG_WARNING("Render::SetMesh called with null mesh");
            return;
        }

        // hold whatever is drawn, the owner of a borrowed mesh (a car's tire skinning, a removed car) can drop it while this still renders it
        if (m_owned_mesh.get() != mesh) m_owned_mesh = static_pointer_cast<Mesh>(mesh->weak_from_this().lock());
        // set mesh
        m_scene->mesh           = mesh;
        m_scene->sub_mesh_index = sub_mesh_index;

        // Mesh construction already computed this bound. Reuse it so each
        // imported instance does not copy and scan the same vertex buffer.
        if (HasGeometry())
        {
            m_bounding_box_mesh = GetGeometryBounds();
            m_bounding_box_dirty = true;
        }

        Tick(); // update bounding boxes, frustum and distance culling
    }

    void Render::SetOwnedMesh(const shared_ptr<Mesh>& mesh, const uint32_t sub_mesh_index)
    {
        m_owned_mesh = mesh;
        SetMesh(mesh.get(), sub_mesh_index);
    }

    void Render::SetMesh(const MeshType type)
    {
        SetMesh(Renderer::GetStandardMesh(type).get());
    }

    void Render::ClearMesh()
    {
        InvalidateSpatialBounds();
        m_scene->mesh              = nullptr;
        m_owned_mesh.reset();
        m_scene->sub_mesh_index    = 0;
        m_bounding_box_mesh = BoundingBox::Unit;
        m_bounding_box_dirty = true;
    }

    void Render::GetGeometry(vector<uint32_t>* indices, vector<RHI_Vertex_PosTexNorTan>* vertices) const
    {
        // a null mesh is a valid transient state, procedural meshes like roads are generated after load
        if (!m_scene->mesh)
        {
            return;
        }
        m_scene->mesh->GetGeometry(m_scene->sub_mesh_index, indices, vertices);
    }

    void Render::SetMaterial(const shared_ptr<Material>& material)
    {
        SP_ASSERT(material != nullptr);

        m_material_default = false;

        // cache it so it can be serialized/deserialized
        m_scene->material = ResourceCache::Cache(material).get();
        Renderer::InvalidateMaterialList();
        if (m_scene->material == nullptr)
        {
            SP_LOG_ERROR("Material was unable to be cached, and failed to be set.")
            return;
        }

        // pack textures, generate mips, compress, upload to GPU
        if (m_scene->material->GetResourceState() == ResourceState::Max)
        {
            m_scene->material->PrepareForGpu();
        }

        // use the cached mesh bounds, copying vertices dominates large prefab loads
        if (m_scene->mesh && HasGeometry())
        {
            const Vector3 size = GetGeometryBounds().GetSize();
            material->SetProperty(
                MaterialProperty::WorldWidth,
                size.x
            );
            material->SetProperty(
                MaterialProperty::WorldHeight,
                size.y
            );
        }
    }

    void Render::SetMaterial(const string& file_path)
    {
        if (auto material = ResourceCache::Load<Material>(file_path))
        {
            SetMaterial(material);
        }
    }

    void Render::SetDefaultMaterial()
    {
        SetMaterial(Renderer::GetStandardMaterial());
        m_material_default = true;
    }

    string Render::GetMaterialName() const
    {
        return m_scene->material ? m_scene->material->GetObjectName() : "";
    }

    uint32_t Render::GetIndexOffset() const
    {
        if (const GeometryRange* range = get_geometry_range(m_scene->mesh, m_scene->sub_mesh_index))
        {
            return m_scene->mesh->GetGlobalIndexOffset() + range->index_offset;
        }

        return 0;
    }

    uint32_t Render::GetIndexCount() const
    {
        if (const GeometryRange* range = get_geometry_range(m_scene->mesh, m_scene->sub_mesh_index))
        {
            return range->index_count;
        }

        return 0;
    }

    uint32_t Render::GetVertexOffset() const
    {
        if (const GeometryRange* range = get_geometry_range(m_scene->mesh, m_scene->sub_mesh_index))
        {
            return m_scene->mesh->GetRenderVertexOffset() + range->vertex_offset;
        }

        return 0;
    }

    uint32_t Render::GetVertexCount() const
    {
        if (const GeometryRange* range = get_geometry_range(m_scene->mesh, m_scene->sub_mesh_index))
        {
            return range->vertex_count;
        }

        return 0;
    }

    uint32_t Render::GetMeshletOffset() const
    {
        if (const GeometryRange* range = get_geometry_range(m_scene->mesh, m_scene->sub_mesh_index))
        {
            return range->meshlet_offset;
        }

        return 0;
    }

    uint32_t Render::GetMeshletCount() const
    {
        if (const GeometryRange* range = get_geometry_range(m_scene->mesh, m_scene->sub_mesh_index))
        {
            return range->meshlet_count;
        }

        return 0;
    }

    uint32_t Render::GetGlobalMeshletOffset() const
    {
        return m_scene->mesh ? m_scene->mesh->GetGlobalMeshletOffset() : 0;
    }

    const BoundingBox& Render::GetGeometryBounds() const
    {
        if (const GeometryRange* range = get_geometry_range(m_scene->mesh, m_scene->sub_mesh_index))
        {
            return range->aabb;
        }

        return BoundingBox::Unit;
    }

    RHI_Buffer* Render::GetIndexBuffer() const
	{
        if (!m_scene->mesh)
        {
            return nullptr;
        }

        return m_scene->mesh->GetIndexBuffer();
	}

    RHI_Buffer* Render::GetVertexBuffer() const
    {
        if (!m_scene->mesh)
        {
            return nullptr;
        }

        return m_scene->mesh->GetVertexBuffer();
    }

    const string& Render::GetMeshName() const
    {
        static string no_mesh = "N/A";
        if (!m_scene->mesh)
        {
            return no_mesh;
        }

        return m_scene->mesh->GetObjectName();
    }

    void Render::BuildAccelerationStructure(bool finest)
    {
        if (!m_scene->mesh)
        {
            return;
        }

        m_scene->mesh->BuildAccelerationStructure(m_scene->sub_mesh_index, m_allow_blas_update, finest);
    }

    bool Render::PrepareBlasBuild(
        bool finest,
        uint64_t vertex_buffer_address,
        uint32_t vertex_stride,
        uint64_t index_buffer_address,
        RHI_BlasBuildItem& out_item,
        bool& out_used_detail
    )
    {
        if (!m_scene->mesh)
        {
            return false;
        }

        return m_scene->mesh->PrepareBlasBuild(
            m_scene->sub_mesh_index,
            m_allow_blas_update,
            finest,
            HasFlag(RenderFlags::ClusteredRayTracing),
            vertex_buffer_address,
            vertex_stride,
            index_buffer_address,
            out_item,
            out_used_detail
        );
    }

    void Render::FinalizeBlasBuild(bool used_detail)
    {
        if (!m_scene->mesh)
        {
            return;
        }

        m_scene->mesh->FinalizeBlasBuild(m_scene->sub_mesh_index, used_detail);
    }

    void Render::RefitAccelerationStructure()
    {
        if (!m_scene->mesh)
        {
            return;
        }

        m_scene->mesh->RefitBlas(m_scene->sub_mesh_index);
    }

    void Render::InvalidateAccelerationStructure()
    {
        if (m_scene->mesh)
        {
            m_scene->mesh->InvalidateBlas(m_scene->sub_mesh_index);
        }
    }

    uint64_t Render::GetAccelerationStructureDeviceAddress() const
    {
        if (!m_scene->mesh)
        {
            return 0;
        }

        RHI_AccelerationStructure* blas = m_scene->mesh->GetBlas(m_scene->sub_mesh_index);
        if (!blas)
        {
            return 0;
        }

        return blas->GetDeviceAddress();
    }

    Matrix Render::GetInstance(const uint32_t index, const bool to_world)
    {
        return to_world ? m_scene->instances[index].GetMatrix() * GetEntity()->GetMatrix() : m_scene->instances[index].GetMatrix();
    }

    Vector3 Render::GetInstancePosition(uint32_t index, const Matrix& world) const
    {
        const Instance& instance = m_scene->instances[index];
        return world * Vector3(instance.position_x, instance.position_y, instance.position_z);
    }

    void Render::AppendInstanceRange()
    {
        const uint32_t count = static_cast<uint32_t>(m_scene->instances.size());
        const uint32_t capacity = m_stream ? max(count, m_stream->Capacity()) : count;
        m_global_instance_offset = GeometryBuffer::AppendInstances(m_scene->instances.data(), count, capacity);
        m_instance_range = make_shared<InstanceRange>(m_global_instance_offset, capacity);
    }

    void Render::UpdateInstanceStreams(const vector<const RenderSceneData*>& entries, Camera* camera)
    {
        if (!camera || !InstanceStream::live_slots.load(memory_order_relaxed)) return;
        SP_PROFILE_CPU_START("instance_stream");
        const Vector3 position = camera->GetEntity()->GetPosition();
        // All parts of a placement stream share their parent's space. Resolve the
        // winners before publishing any draws so both representations switch together.
        using Key = pair<Entity*, const void*>;
        map<Key, InstanceStream::Selection> selections;
        for (const auto* data : entries)
        {
            auto* stream = data->render->m_stream.get();
            if (!stream || !stream->GetDetail()) continue;
            auto& selection = selections[{data->entity->GetParent(), stream->SourceKey()}];
            if (!selection.source) selection.source = stream;
            if (!stream->Valid() || !data->entity->GetActive() || !data->mesh || !data->material || !data->render->HasGeometry())
                selection.complete = false;
        }
        vector<InstanceStream::Candidate> candidates;
        for (auto& [key, selection] : selections)
        {
            if (!selection.complete) continue;
            const Vector3 local = key.first ? position * key.first->GetMatrix().Inverted() : position;
            selection.source->Gather(local, selection, candidates);
        }
        InstanceStream::Choose(candidates);
        for (auto& [key, selection] : selections)
            sort(selection.roots.begin(), selection.roots.end(), [](const auto& a, const auto& b) { return a.id < b.id; });

        static const bool trace = Engine::HasArgument("--trace-streaming");
        vector<Instance> values;
        for (const auto* data : entries)
        {
            Render* render = data->render;
            if (!render->m_stream || !data->entity->GetActive()) continue;
            const Vector3 local = position * data->entity->GetMatrix().Inverted();
            auto& stream = *render->m_stream;
            const auto it = selections.find({data->entity->GetParent(), stream.SourceKey()});
            const auto* selection = it == selections.end() ? nullptr : &it->second;
            if (!stream.Fetch(local, values, selection)) continue;
            if (trace && selection && selection->source == &stream)
                SP_LOG_INFO("Instance detail: %s roots=%zu first=%u camera=%.1f,%.1f,%.1f",
                    stream.path.c_str(), selection->roots.size(), selection->roots.empty() ? UINT32_MAX : selection->roots.front().id,
                    position.x, position.y, position.z);
            if (values.empty() && data->instances.empty()) continue;
            // The world refreshes changed bounds in parallel immediately after this pass.
            render->SetInstances(values, false);
            render->SetEntityActive(true);
        }
        SP_PROFILE_CPU_END();
    }

    void Render::TakeInstances(vector<Instance>&& instances, bool refresh_bounds)
    {
        // Adopt the worker's storage. SetInstances recognizes its own buffer
        // and performs the usual physics, bounds and GPU updates without copying.
        auto& values = m_scene->instances.m_values;
        values = make_shared<vector<Instance>>(move(instances));
        SetInstances(*values, refresh_bounds);
    }

    void Render::SetInstances(const vector<Instance>& instances, bool refresh_bounds, const Render* share_if_equal)
    {
        InvalidateSpatialBounds();
        m_instance_revision++;
        m_instance_bounds_group_of.clear();
        m_instance_scale_bound = 0.0f;
        if (refresh_bounds)
        {
            for (const Instance& instance : instances)
                m_instance_scale_bound = max({m_instance_scale_bound, abs(instance.scale_x), abs(instance.scale_y), abs(instance.scale_z)});
        }
        // a scattered prop owns one physics actor per instance, the slot lookup is free when there is none
        if (Physics* physics = GetEntity()->GetComponent<Physics>())
        {
            physics->OnInstancesChanged();
        }

        if (instances.empty())
        {
            // Keep an exclusive range for a later refill. Other parts can still use a shared one.
            if (m_instance_range.use_count() > 1)
                m_instance_range.reset();
            m_scene->instances.m_values.reset();
            m_instance_bounds.clear();
            m_instance_wind_padding.clear();
            m_instance_bounds_groups.clear();
            m_instance_bounds_order.clear();
            m_global_instance_offset = 0;
            m_bounding_box_dirty     = true;
            return;
        }

        const uint32_t count = static_cast<uint32_t>(instances.size());
        const bool identical = share_if_equal && share_if_equal != this &&
            share_if_equal->m_scene->instances.size() == count &&
            (share_if_equal->m_scene->instances.data() == instances.data() ||
             memcmp(share_if_equal->m_scene->instances.data(), instances.data(), count * sizeof(Instance)) == 0);
        auto& values = m_scene->instances.m_values;
        if (identical)
            values = share_if_equal->m_scene->instances.m_values;
        else if (values.get() != &instances)
        {
            if (values.use_count() == 1)
                *values = instances;
            else
                values = make_shared<vector<Instance>>(instances);
        }

        // The wind cache writes by global instance index. Keep its entire prefix private, including
        // ranges that straddle its end, so separate draws never race or switch wind evaluators.
        if (identical && share_if_equal->m_global_instance_offset >= TREE_WIND_CACHE_CAPACITY)
        {
            m_instance_range = share_if_equal->m_instance_range;
            m_global_instance_offset = m_instance_range->offset;
        }
        else if (m_instance_range.use_count() == 1 && count <= m_instance_range->capacity &&
            GeometryBuffer::UpdateInstances(m_scene->instances.data(), m_instance_range->offset, count))
        {
            m_global_instance_offset = m_instance_range->offset;
        }
        else
        {
            AppendInstanceRange();
        }

        m_bounding_box_dirty     = true;
        if (refresh_bounds) Tick(); // update bounding boxes, frustum and distance culling
    }

    void Render::SetInstance(uint32_t index, const Instance& instance)
    {
        if (index >= m_scene->instances.size())
            return;

        auto& values = m_scene->instances.m_values;
        if (values.use_count() > 1)
            values = make_shared<vector<Instance>>(*values);
        (*values)[index] = instance;
        m_instance_scale_bound = max({m_instance_scale_bound, abs(instance.scale_x), abs(instance.scale_y), abs(instance.scale_z)});
        m_instance_revision++;
        // An edit to any one part must leave every sibling's uploaded transforms intact.
        if (m_instance_range.use_count() > 1)
        {
            AppendInstanceRange();
        }
        else if (m_instance_range)
        {
            GeometryBuffer::UpdateInstances(&m_scene->instances[index], m_instance_range->offset + index, 1);
        }

        // a full rebuild walks every instance of the tile, only this one changed
        if (index < m_instance_bounds.size() && index < m_instance_wind_padding.size())
        {
            const Matrix world_instance = instance.GetMatrix() * GetEntity()->GetMatrix();
            const BoundingBox bounds    = m_bounding_box_mesh * world_instance;
            m_instance_bounds[index]    = bounds;
            const float padding         = m_instance_wind_padding[index];
            const Vector3 pad(padding, padding, padding);
            const BoundingBox padded(bounds.GetMin() - pad, bounds.GetMax() + pad);

            if (m_instance_bounds_group_of.size() != m_instance_bounds_order.size())
            {
                m_instance_bounds_group_of.assign(m_instance_bounds_order.size(), 0);
                for (uint32_t g = 0; g < m_instance_bounds_groups.size(); ++g)
                {
                    const InstanceBoundsGroup& group = m_instance_bounds_groups[g];
                    for (uint32_t j = group.offset; j < group.offset + group.count && j < m_instance_bounds_order.size(); ++j)
                        m_instance_bounds_group_of[m_instance_bounds_order[j]] = g;
                }
            }
            if (index < m_instance_bounds_group_of.size() && m_instance_bounds_group_of[index] < m_instance_bounds_groups.size())
            {
                m_instance_bounds_groups[m_instance_bounds_group_of[index]].bounds.Merge(padded);
            }
            m_scene->bounding_box.Merge(bounds);
            m_scene->cull_camera_position = Vector3::Infinity;
        }
        InvalidateSpatialBounds();
    }

    void Render::ReuploadInstances()
    {
        m_instance_range.reset();
        m_global_instance_offset = 0;
        if (!m_scene->instances.empty())
        {
            SetInstances(m_scene->instances.Get(), false);
        }
    }

    void Render::RefreshBounds(const vector<Render*>& renders)
    {
        if (renders.empty()) return;
        // Sort largest instance batches first and pull dynamically so dense vegetation
        // tiles do not stall a single worker while the rest sit idle.
        vector<Render*> ordered = renders;
        if (ordered.size() > 1)
        {
            sort(ordered.begin(), ordered.end(), [](const Render* a, const Render* b)
            {
                return a->GetInstanceCount() > b->GetInstanceCount();
            });
        }
        atomic<uint32_t> next_index{ 0 };
        const uint32_t total = static_cast<uint32_t>(ordered.size());
        // Transforms and inherited active states are already resolved by the
        // scene setters. Do not mutate the scene until the workers join.
        ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
        {
            while (true)
            {
                const uint32_t idx = next_index.fetch_add(1, memory_order_relaxed);
                if (idx >= total) break;
                ordered[idx]->UpdateAabb();
            }
        }, total);
        for (Render* render : renders) render->Tick();
    }

    void Render::SetInstances(const vector<Matrix>& transforms)
    {
        if (transforms.empty())
        {
            SetInstances(vector<Instance>{});
            return;
        }

        // convert matrices to instances
        vector<Instance> instances;
        instances.reserve(transforms.size());
        for (const auto& transform : transforms)
        {
            Instance instance;
            instance.SetMatrix(transform);
            instances.emplace_back(instance);
        }

        // call instance overload
        SetInstances(instances);
    }

    bool Render::HasGeometry() const
    {
        if (!m_scene->mesh)
        {
            return 0;
        }

        // bounds checked, shutdown can clear submeshes while a dangling raw pointer still looks non null
        return m_scene->mesh->HasGeometry(m_scene->sub_mesh_index);
    }

    void Render::SetFlag(const RenderFlags flag, const bool enable /*= true*/)
    {
        bool enabled      = false;
        bool disabled     = false;
        bool flag_present = m_scene->flags & flag;

        if (enable && !flag_present)
        {
            m_scene->flags |= static_cast<uint32_t>(flag);
            enabled  = true;

        }
        else if (!enable && flag_present)
        {
            m_scene->flags  &= ~static_cast<uint32_t>(flag);
            disabled  = true;
        }
    }

    void Render::SetBoundingBoxOverride(const BoundingBox& world_box)
    {
        InvalidateSpatialBounds();
        GetEntity()->WakePhysicsPreTick();
        m_scene->bounding_box = world_box;
        m_scene->cull_camera_position = Vector3::Infinity;
        m_bounding_box_override = true;
        m_bounding_box_dirty = false;
        UpdateFrustumAndDistanceCulling();
    }

    void Render::ClearBoundingBoxOverride()
    {
        InvalidateSpatialBounds();
        if (!m_bounding_box_override)
        {
            return;
        }

        m_bounding_box_override = false;
        m_bounding_box_dirty = true;
        UpdateAabb();
        UpdateFrustumAndDistanceCulling();
    }

    void Render::UpdateAabb()
    {
        CountWorldWork(WorldWork::bounds_checks);
        if (m_bounding_box_override)
        {
            return;
        }

        Entity* entity = GetEntity();
        const bool active = entity && entity->GetActive();
        const uint64_t revision = entity ? entity->GetTransformRevision() : 0;
        // Static bounds need no matrix copy, validation or comparison every frame.
        // Parent movement increments descendant revisions; active changes still
        // switch between the entity matrix and the historical identity behavior.
        if (!m_bounding_box_dirty && revision == m_bounds_transform_revision && active == m_bounds_entity_active)
        {
            // Only publish a verified, unchanged static box. The next invalidation
            // clears it on the same transition that queues the spatial refit.
            if (!m_spatial_dynamic && !m_needs_default_material && !m_spatial_dirty.load(memory_order_relaxed))
                m_scene->static_bounds_current.store(true, memory_order_relaxed);
            return;
        }
        const Matrix transform = active ? entity->GetMatrix() : Matrix::Identity;

        // refuse to fold a non finite transform into the world bbox, doing so would
        // poison m_scene->bounding_box with NaN and trip the frustum culler assert downstream
        if (!transform.IsFinite())
        {
            SP_LOG_WARNING("non finite world matrix on '%s', keeping last bbox", GetEntity() ? GetEntity()->GetObjectName().c_str() : "?");
            return;
        }

        m_bounds_transform_revision = revision;
        m_bounds_entity_active = active;
        if (m_bounding_box_dirty || m_transform_previous != transform)
        {
            // the cached out of range verdict was taken against the old bounds, a still camera would keep it forever
            m_scene->cull_camera_position = Vector3::Infinity;
            GetEntity()->WakePhysicsPreTick();
            CountWorldWork(WorldWork::bounds_rebuilt);
            CountWorldWork(WorldWork::bounds_instances_rebuilt, m_scene->instances.size());
            if (m_scene->instances.empty()) // non-instanced
            {
                m_scene->bounding_box = m_bounding_box_mesh * transform;
            }
            else // instanced
            {
                m_scene->bounding_box = BoundingBox(Vector3::Infinity, Vector3::InfinityNeg);
                const size_t instance_count = m_scene->instances.size();
                m_instance_bounds.resize(instance_count);
                m_instance_wind_padding.resize(instance_count);

                Vector3 total_min = Vector3::Infinity;
                Vector3 total_max = Vector3::InfinityNeg;
                float scale_bound = 0.0f;
                const bool pure_translation =
                    transform.m00 == 1.0f && transform.m01 == 0.0f && transform.m02 == 0.0f && transform.m03 == 0.0f &&
                    transform.m10 == 0.0f && transform.m11 == 1.0f && transform.m12 == 0.0f && transform.m13 == 0.0f &&
                    transform.m20 == 0.0f && transform.m21 == 0.0f && transform.m22 == 1.0f && transform.m23 == 0.0f &&
                    transform.m33 == 1.0f;
                const float tx = transform.m30;
                const float ty = transform.m31;
                const float tz = transform.m32;
                const Vector3 mesh_center_v = m_bounding_box_mesh.GetCenter();
                const Vector3 mesh_extent_v = m_bounding_box_mesh.GetExtents();
                const float mcx = mesh_center_v.x, mcy = mesh_center_v.y, mcz = mesh_center_v.z;
                const float mex = mesh_extent_v.x, mey = mesh_extent_v.y, mez = mesh_extent_v.z;
                const bool mesh_finite = isfinite(mcx) && isfinite(mcy) && isfinite(mcz) && isfinite(mex) && isfinite(mey) && isfinite(mez);
                for (size_t i = 0; i < instance_count; ++i)
                {
                    const Instance& inst = m_scene->instances[i];
                    scale_bound = max({scale_bound, abs(inst.scale_x), abs(inst.scale_y), abs(inst.scale_z)});
                    Matrix world_instance = inst.GetMatrix();
                    if (pure_translation)
                    {
                        world_instance.m30 += tx;
                        world_instance.m31 += ty;
                        world_instance.m32 += tz;
                    }
                    else
                    {
                        world_instance = world_instance * transform;
                    }
                    if (mesh_finite && pure_translation)
                    {
                        // Direct affine AABB transform (m03=m13=m23=0, m33=1) avoids per-instance 4x4 transpose and infinity checks
                        const float cx = world_instance.m00 * mcx + world_instance.m10 * mcy + world_instance.m20 * mcz + world_instance.m30;
                        const float cy = world_instance.m01 * mcx + world_instance.m11 * mcy + world_instance.m21 * mcz + world_instance.m31;
                        const float cz = world_instance.m02 * mcx + world_instance.m12 * mcy + world_instance.m22 * mcz + world_instance.m32;
                        const float ex = fabsf(world_instance.m00) * mex + fabsf(world_instance.m10) * mey + fabsf(world_instance.m20) * mez;
                        const float ey = fabsf(world_instance.m01) * mex + fabsf(world_instance.m11) * mey + fabsf(world_instance.m21) * mez;
                        const float ez = fabsf(world_instance.m02) * mex + fabsf(world_instance.m12) * mey + fabsf(world_instance.m22) * mez;
                        const float min_x = cx - ex, min_y = cy - ey, min_z = cz - ez;
                        const float max_x = cx + ex, max_y = cy + ey, max_z = cz + ez;
                        m_instance_bounds[i] = BoundingBox(Vector3(min_x, min_y, min_z), Vector3(max_x, max_y, max_z));
                        const float dx = cx - world_instance.m30;
                        const float dy = cy - world_instance.m31;
                        const float dz = cz - world_instance.m32;
                        m_instance_wind_padding[i] = (sqrtf(dx * dx + dy * dy + dz * dz) + sqrtf(ex * ex + ey * ey + ez * ez)) * 0.16f + 0.05f;
                        total_min.x = min(total_min.x, min_x); total_min.y = min(total_min.y, min_y); total_min.z = min(total_min.z, min_z);
                        total_max.x = max(total_max.x, max_x); total_max.y = max(total_max.y, max_y); total_max.z = max(total_max.z, max_z);
                    }
                    else
                    {
                        const BoundingBox bounds = m_bounding_box_mesh * world_instance;
                        m_instance_bounds[i] = bounds;
                        // Same conservative envelope as tree_wind_cull_padding in common_culling.hlsl.
                        m_instance_wind_padding[i] = ((bounds.GetCenter() - world_instance.GetTranslation()).Length()
                            + bounds.GetExtents().Length()) * 0.16f + 0.05f;
                        const Vector3& bmin = bounds.GetMin();
                        const Vector3& bmax = bounds.GetMax();
                        total_min.x = min(total_min.x, bmin.x); total_min.y = min(total_min.y, bmin.y); total_min.z = min(total_min.z, bmin.z);
                        total_max.x = max(total_max.x, bmax.x); total_max.y = max(total_max.y, bmax.y); total_max.z = max(total_max.z, bmax.z);
                    }
                }
                m_instance_scale_bound = scale_bound;
                m_scene->bounding_box = BoundingBox(total_min, total_max);

                // Spatial groups accelerate shadow queries without reordering the
                // authored instances, GPU pool or physics instance identifiers.
                const auto spread_bits = [](uint32_t x)
                {
                    x = (x | (x << 16)) & 0x030000FFu;
                    x = (x | (x << 8)) & 0x0300F00Fu;
                    x = (x | (x << 4)) & 0x030C30C3u;
                    return (x | (x << 2)) & 0x09249249u;
                };
                const Vector3 origin = total_min;
                const Vector3 size = total_max - total_min;
                const float inv_x = 1023.0f / max(size.x, 0.001f);
                const float inv_y = 1023.0f / max(size.y, 0.001f);
                const float inv_z = 1023.0f / max(size.z, 0.001f);
                vector<uint64_t> keys(instance_count);
                for (uint32_t i = 0; i < static_cast<uint32_t>(instance_count); ++i)
                {
                    const Vector3 p = m_instance_bounds[i].GetCenter() - origin;
                    const uint32_t x = static_cast<uint32_t>(clamp(p.x * inv_x, 0.0f, 1023.0f));
                    const uint32_t y = static_cast<uint32_t>(clamp(p.y * inv_y, 0.0f, 1023.0f));
                    const uint32_t z = static_cast<uint32_t>(clamp(p.z * inv_z, 0.0f, 1023.0f));
                    const uint32_t morton = spread_bits(x) | (spread_bits(y) << 1) | (spread_bits(z) << 2);
                    keys[i] = (static_cast<uint64_t>(morton) << 32) | i;
                }
                if (instance_count >= 512)
                {
                    // O(N) 3-pass 10-bit stable radix sort on the 30-bit Morton code.
                    vector<uint64_t> scratch(instance_count);
                    uint32_t counts[1024];
                    for (uint32_t shift = 32; shift < 62; shift += 10)
                    {
                        memset(counts, 0, sizeof(counts));
                        for (uint64_t k : keys)
                        {
                            counts[(k >> shift) & 1023u]++;
                        }
                        uint32_t sum = 0;
                        for (uint32_t b = 0; b < 1024; ++b)
                        {
                            uint32_t c = counts[b];
                            counts[b]  = sum;
                            sum       += c;
                        }
                        for (uint64_t k : keys)
                        {
                            scratch[counts[(k >> shift) & 1023u]++] = k;
                        }
                        keys.swap(scratch);
                    }
                }
                else
                {
                    sort(keys.begin(), keys.end());
                }
                m_instance_bounds_order.resize(keys.size());
                m_instance_bounds_groups.clear();
                constexpr uint32_t group_size = 32;
                m_instance_bounds_groups.reserve((keys.size() + group_size - 1) / group_size);
                for (uint32_t begin = 0; begin < keys.size(); begin += group_size)
                {
                    const uint32_t count = min(group_size, static_cast<uint32_t>(keys.size()) - begin);
                    Vector3 gmin = Vector3::Infinity;
                    Vector3 gmax = Vector3::InfinityNeg;
                    for (uint32_t j = begin; j < begin + count; ++j)
                    {
                        const uint32_t i = static_cast<uint32_t>(keys[j]);
                        m_instance_bounds_order[j] = i;
                        const BoundingBox& bounds = m_instance_bounds[i];
                        const float padding = m_instance_wind_padding[i];
                        const Vector3& bmin = bounds.GetMin();
                        const Vector3& bmax = bounds.GetMax();
                        gmin.x = min(gmin.x, bmin.x - padding); gmin.y = min(gmin.y, bmin.y - padding); gmin.z = min(gmin.z, bmin.z - padding);
                        gmax.x = max(gmax.x, bmax.x + padding); gmax.y = max(gmax.y, bmax.y + padding); gmax.z = max(gmax.z, bmax.z + padding);
                    }
                    m_instance_bounds_groups.push_back({BoundingBox(gmin, gmax), begin, count});
                }
            }
            m_transform_previous = transform;
            m_bounding_box_dirty = false;
        }
    }

}
