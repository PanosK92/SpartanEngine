/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =================================
#include "component.h"
#include "../../rendering/materials/material.h"
#include <vector>
#include <atomic>
#include <limits>
#include <memory>
#include "../../math/matrix.h"
#include "../../math/bounding_box.h"
#include "geometry/mesh.h"
#include "rendering/renderer_definitions.h"
#include "../../rendering/resources/instance.h"
#include "../../rendering/resources/buffers.h"
//============================================

namespace spartan
{
    class Camera;
    class InstanceStream;
    class Material;

    enum RenderFlags : uint32_t
    {
        CastsShadows         = 1U << 0,
        // skips blas builds and tlas registration, a per-blade blas for millions of grass instances buys nothing
        ExcludeFromRayTracing = 1U << 1,
        ExcludeFromTerrainBlend = 1U << 2, // manufactured surfaces stay clean, independent of shared material
        PreserveCollisionGeometry = 1U << 3, // thin authored surfaces must survive physics cooking intact
        IsText3D = 1U << 4, // runtime marker for Text3D meshes so r.text_3d can hide them without mutating entity active state
        ExcludeFromPrimaryCamera = 1U << 5, // hidden from primary camera raster/PT rays, still rendered in shadows, reflections, GI and secondary views
        OceanHull = 1U << 6, // open displacement hull, local +Z bow and +Y up, bounds exclude fittings
        ResidentRayProxy = 1U << 7, // generated scenery suitable for a resident real-time ray tracing proxy
        ClusteredRayTracing = 1U << 8 // trace the finest static mesh, using clusters on supported devices
    };

    // per-render uv overrides, each field defaults to nan meaning inherit from the material asset at draw time
    struct MaterialOverride
    {
        float uv_tiling_x      = std::numeric_limits<float>::quiet_NaN();
        float uv_tiling_y      = std::numeric_limits<float>::quiet_NaN();
        float uv_offset_x      = std::numeric_limits<float>::quiet_NaN();
        float uv_offset_y      = std::numeric_limits<float>::quiet_NaN();
        float uv_rotation      = std::numeric_limits<float>::quiet_NaN();
        float uv_invert_x      = std::numeric_limits<float>::quiet_NaN();
        float uv_invert_y      = std::numeric_limits<float>::quiet_NaN();
        float uv_world_space   = std::numeric_limits<float>::quiet_NaN();

        static bool is_set(float v)  { return v == v; } // nan != nan
        static float unset()         { return std::numeric_limits<float>::quiet_NaN(); }
    };

    class Render;

    // Parts of a plant can share their transforms. Copies also keep the data alive for
    // terrain snapshots. Only Render may write, after detaching from other readers.
    class RenderInstances
    {
        friend class Render;
        std::shared_ptr<std::vector<Instance>> m_values;
    public:
        bool empty() const { return !m_values || m_values->empty(); }
        size_t size() const { return m_values ? m_values->size() : 0; }
        const Instance* data() const { return m_values ? m_values->data() : nullptr; }
        const Instance& operator[](size_t index) const { return (*m_values)[index]; }
        std::shared_ptr<const std::vector<Instance>> Snapshot() const { return m_values; }
        const std::vector<Instance>& Get() const
        {
            static const std::vector<Instance> none;
            return m_values ? *m_values : none;
        }
    };

    // Authoritative hot state, allocated together independently of cold component data.
    // Getters, setters, cloning and loading all address these same fields.
    struct alignas(64) RenderSceneData : PooledObject<RenderSceneData>
    {
        // The first cache line contains the culling inputs and outputs.
        math::BoundingBox bounding_box = math::BoundingBox::Unit;
        mutable math::Vector3 cull_camera_position = math::Vector3::Zero;
        float max_distance_render = FLT_MAX;
        float max_distance_shadow = FLT_MAX;
        mutable float distance_squared = 0.0f;
        uint32_t flags = RenderFlags::CastsShadows;
        mutable bool is_visible = false;
        bool has_decals = false;
        std::atomic<bool> active{true};
        std::atomic<bool> static_bounds_current{false};
        mutable uint64_t visibility_tick = UINT64_MAX;

        Entity* entity = nullptr;
        Render* render = nullptr;
        Mesh* mesh = nullptr;
        Material* material = nullptr;
        RenderInstances instances;
        float instance_lod_distance = 0.0f;
        uint32_t sub_mesh_index = 0;
    };
    static_assert(sizeof(RenderSceneData) == 128, "Keep render scene data within two cache lines");

    // makes an entity drawable, it owns the mesh, the material and the per-frame visibility state
    class Render : public Component
    {
    public:
        Render(Entity* entity);
        const RenderSceneData& GetSceneData() const { return *m_scene; }
        ~Render();

        // icomponent
        void CopyFrom(const Component& source) override;
        void Save(pugi::xml_node& node) override;
        void Load(pugi::xml_node& node) override;
        void Tick() override;
        static void TickStaticVisibility(const RenderSceneData& data, Camera* camera, const math::Vector3& camera_position, uint64_t tick);
        // Coalesced across repeated parent/child and simulation-substep updates.
        void InvalidateSpatialBounds();
        void AcknowledgeSpatialBounds() { m_spatial_dirty.store(false, std::memory_order_relaxed); }
        void SetSpatiallyDynamic(bool dynamic)
        {
            m_spatial_dynamic = dynamic;
            if (dynamic) m_scene->static_bounds_current.store(false, std::memory_order_relaxed);
            // Moving renders tick directly, so they need no dirty-queue traffic.
            m_spatial_dirty.store(dynamic, std::memory_order_relaxed);
        }
        bool IsSpatiallyDynamic() const { return m_spatial_dynamic; }
        void ClearVisibility() { m_scene->is_visible = false; }
        void SetRenderActive(bool active) { SetEntityActive(active); }
        bool IsRenderActive() const { return m_scene->active.load(std::memory_order_relaxed); }

        // Runtime deposits follow this receiver, independently of material sharing and mesh UVs.
        struct Decal { DecalParameters parameters; Material* source_material = nullptr; };
        void AddDecal(const DecalParameters& world_decal, Material* source_material = nullptr);
        void ClearDecals();
        void ClearImprints();
        uint32_t GetDecalCount() const { return static_cast<uint32_t>(m_decals.size()); }
        const std::vector<Decal>& GetDecals() const { return m_decals; }
        static constexpr uint32_t decal_capacity = decal_max_per_receiver;

        // mesh
        void SetMesh(Mesh* mesh, const uint32_t sub_mesh_index = 0);
        void SetOwnedMesh(const std::shared_ptr<Mesh>& mesh, const uint32_t sub_mesh_index = 0);
        void SetMesh(const MeshType type);
        void ClearMesh();
        void GetGeometry(std::vector<uint32_t>* indices, std::vector<RHI_Vertex_PosTexNorTan>* vertices) const;
        bool HasGeometry() const;
        uint32_t GetIndexOffset() const;
        uint32_t GetIndexCount() const;
        uint32_t GetVertexOffset() const;
        uint32_t GetVertexCount() const;
        uint32_t GetMeshletOffset() const;
        uint32_t GetMeshletCount() const;
        uint32_t GetGlobalMeshletOffset() const;
        const math::BoundingBox& GetGeometryBounds() const;
        Mesh* GetMesh() const { return m_scene->mesh; }
        uint32_t GetSubMeshIndex() const { return m_scene->sub_mesh_index; }
        RHI_Buffer* GetIndexBuffer() const;
        RHI_Buffer* GetVertexBuffer() const;
        const std::string& GetMeshName() const;
        void BuildAccelerationStructure(bool finest = false);
        bool PrepareBlasBuild(
            bool finest,
            uint64_t vertex_buffer_address,
            uint32_t vertex_stride,
            uint64_t index_buffer_address,
            RHI_BlasBuildItem& out_item,
            bool& out_used_detail
        );
        void FinalizeBlasBuild(bool used_detail);
        void RefitAccelerationStructure();
        bool HasAccelerationStructure(bool finest = false) const
        {
            if (!m_scene->mesh)
            {
                return false;
            }

            return m_scene->mesh->HasBlas(m_scene->sub_mesh_index, finest && !m_allow_blas_update);
        }
        void InvalidateAccelerationStructure();
        uint64_t GetAccelerationStructureDeviceAddress() const;

        // blas refit (for deformable meshes like cloth)
        void SetNeedsBlasRefit(bool v)  { m_needs_blas_refit = v; }
        bool NeedsBlasRefit() const     { return m_needs_blas_refit; }
        void SetAllowBlasUpdate(bool v) { m_allow_blas_update = v; }
        bool GetAllowBlasUpdate() const { return m_allow_blas_update; }

        // bounding box
        const math::BoundingBox& GetBoundingBox() const     { return m_scene->bounding_box; }
        const math::BoundingBox& GetBoundingBoxMesh() const { return m_bounding_box_mesh; }
        // world aabb that ignores entity transform, for ragdoll/cloth etc
        void SetBoundingBoxOverride(const math::BoundingBox& world_box);
        void ClearBoundingBoxOverride();
        bool HasBoundingBoxOverride() const { return m_bounding_box_override; }

        // material
        void SetMaterial(const std::shared_ptr<Material>& material);
        void SetMaterial(const std::string& file_path);
        void SetDefaultMaterial();
        std::string GetMaterialName() const;
        Material* GetMaterial() const           { return m_scene->material; }
        bool IsUsingDefaultMaterial() const     { return m_material_default; }
        void CopyMaterialFrom(const Render& source)
        {
            m_scene->material   = source.m_scene->material;
            m_material_default  = source.m_material_default;
            m_material_override = source.m_material_override;
        }

        // per-render uv transform, nan fields resolve to the material's value at draw time
        const MaterialOverride& GetMaterialOverride() const { return m_material_override; }
        MaterialOverride& GetMaterialOverrideMutable()      { return m_material_override; }
        void ClearMaterialOverride()                        { m_material_override = MaterialOverride{}; }
        // resolves an override field, returning the material default when the override is unset
        float ResolveUvTilingX() const
        {
            if (MaterialOverride::is_set(m_material_override.uv_tiling_x))
            {
                return m_material_override.uv_tiling_x;
            }

            return m_scene->material ? m_scene->material->GetProperty(MaterialProperty::TextureTilingX) : 1.0f;
        }
        float ResolveUvTilingY() const
        {
            if (MaterialOverride::is_set(m_material_override.uv_tiling_y))
            {
                return m_material_override.uv_tiling_y;
            }

            return m_scene->material ? m_scene->material->GetProperty(MaterialProperty::TextureTilingY) : 1.0f;
        }
        float ResolveUvOffsetX() const
        {
            if (MaterialOverride::is_set(m_material_override.uv_offset_x))
            {
                return m_material_override.uv_offset_x;
            }

            return m_scene->material ? m_scene->material->GetProperty(MaterialProperty::TextureOffsetX) : 0.0f;
        }
        float ResolveUvOffsetY() const
        {
            if (MaterialOverride::is_set(m_material_override.uv_offset_y))
            {
                return m_material_override.uv_offset_y;
            }

            return m_scene->material ? m_scene->material->GetProperty(MaterialProperty::TextureOffsetY) : 0.0f;
        }
        float ResolveUvRotation() const
        {
            if (MaterialOverride::is_set(m_material_override.uv_rotation))
            {
                return m_material_override.uv_rotation;
            }

            return m_scene->material ? m_scene->material->GetProperty(MaterialProperty::TextureRotation) : 0.0f;
        }
        float ResolveUvInvertX() const
        {
            if (MaterialOverride::is_set(m_material_override.uv_invert_x))
            {
                return m_material_override.uv_invert_x;
            }

            return m_scene->material ? m_scene->material->GetProperty(MaterialProperty::TextureInvertX) : 0.0f;
        }
        float ResolveUvInvertY() const
        {
            if (MaterialOverride::is_set(m_material_override.uv_invert_y))
            {
                return m_material_override.uv_invert_y;
            }

            return m_scene->material ? m_scene->material->GetProperty(MaterialProperty::TextureInvertY) : 0.0f;
        }
        float ResolveUvWorldSpace() const
        {
            if (MaterialOverride::is_set(m_material_override.uv_world_space))
            {
                return m_material_override.uv_world_space;
            }

            return m_scene->material ? m_scene->material->GetProperty(MaterialProperty::WorldSpaceUv) : 0.0f;
        }

        // instancing
        bool HasInstancing() const                  { return !m_scene->instances.empty(); }
        uint32_t GetInstanceCount()  const          { return m_scene->instances.empty() ? 1 : static_cast<uint32_t>(m_scene->instances.size()); }
        float GetInstanceScaleBound() const         { return m_instance_scale_bound; }
        uint32_t GetGlobalInstanceOffset() const    { return m_global_instance_offset; }
        math::Matrix GetInstance(const uint32_t index, const bool to_world);
        math::Vector3 GetInstancePosition(uint32_t index, const math::Matrix& world) const;
        const math::BoundingBox& GetInstanceBounds(uint32_t index) const { return m_instance_bounds[index]; }
        float GetInstanceWindPadding(uint32_t index) const { return m_instance_wind_padding[index]; }
        struct InstanceBoundsGroup
        {
            math::BoundingBox bounds;
            uint32_t offset;
            uint32_t count;
        };
        const std::vector<InstanceBoundsGroup>& GetInstanceBoundsGroups() const { return m_instance_bounds_groups; }
        uint32_t GetGroupedInstanceIndex(uint32_t index) const { return m_instance_bounds_order[index]; }
        // Scatter parts may share transforms until an edit. Bounds stay independent.
        void TakeInstances(std::vector<Instance>&& instances, bool refresh_bounds = true);
        void SetInstances(const std::vector<Instance>& instances, bool refresh_bounds = true, const Render* share_if_equal = nullptr);
        // Main-thread batch: prepare independent bounds on
        // workers, then update visibility on the caller. Entries must be unique.
        static void RefreshBounds(const std::vector<Render*>& renders);
        void SetInstances(const std::vector<math::Matrix>& transforms);
        // the global geometry buffer was emptied, the owned slot is gone, append the instances again
        void ReuploadInstances();
        static void UpdateInstanceStreams(const std::vector<const RenderSceneData*>& entries, Camera* camera);
        bool IsInstanceStream() const { return m_stream != nullptr; }
        float GetInstanceLodDistance() const { return m_scene->instance_lod_distance; }
        // moves one instance in place, for props that animate one at a time (a tree falling over)
        // bounds only grow, physics actors are left alone, the caller owns collision for it
        void SetInstance(uint32_t index, const Instance& instance);
        const Instance& GetInstanceData(uint32_t index) const { return m_scene->instances[index]; }
        uint64_t GetInstanceRevision() const { return m_instance_revision; }

        // render distance
        float GetMaxRenderDistance() const                         { return m_scene->max_distance_render; }

        void SetMaxRenderDistance(float distance) { m_scene->max_distance_render = distance; }

        // shadow distance
        float GetMaxShadowDistance() const                         { return m_scene->max_distance_shadow; }

        void SetMaxShadowDistance(float distance) { m_scene->max_distance_shadow = distance; }

        // distance & visibility
        float GetDistanceSquared() const    { return m_scene->distance_squared; }
        bool IsVisible() const              { return m_scene->is_visible; }

        void SetVisible(bool visible) { m_scene->is_visible = visible; }

        // flags
        bool HasFlag(const RenderFlags flag) const { return m_scene->flags & flag; }
        bool ExcludesTerrainBlend() const;
        uint32_t GetFlags() const { return m_scene->flags; }
        void SetFlag(const RenderFlags flag, const bool enable = true);

        // Runtime motion metadata, not serialized. Physics can supply unwrapped world angular velocity.
        void SetMotionBlurAngularVelocity(const math::Vector3& velocity, const math::Vector3& pivot_local, uint64_t group = 0) { m_motion_blur_angular_velocity = velocity; m_motion_blur_pivot_local = pivot_local; m_motion_blur_group = group; m_motion_blur_has_angular_velocity = true; }
        // A hinged disc turns about its root. Its dimensions are in world units.
        void SetMotionBlurDisc(uint64_t root, float radius, float half_width)
        {
            m_motion_blur_group = root;
            m_motion_blur_disc = math::Vector2(radius, half_width);
            m_motion_blur_has_angular_velocity = false;
        }
        const math::Vector2& GetMotionBlurDisc() const { return m_motion_blur_disc; }
        const math::Vector3& GetMotionBlurPivotLocal() const { return m_motion_blur_pivot_local; }
        bool HasMotionBlurAngularVelocity() const { return m_motion_blur_has_angular_velocity; }
        const math::Vector3& GetMotionBlurAngularVelocity() const { return m_motion_blur_angular_velocity; }
        uint64_t GetMotionBlurGroup() const { return m_motion_blur_group; }
        void SetMotionBlurId(uint32_t id) { m_motion_blur_id = id; }
        uint32_t GetMotionBlurId() const { return m_motion_blur_id; }

        // previous lights tracking
        uint64_t GetPreviousLights() const      { return m_previous_lights; }
        void SetPreviousLights(uint64_t lights) { m_previous_lights = lights; }

        void UpdateAabb();
        void UpdateFrustumAndDistanceCulling();

    private:
        friend class Entity;
        void SetEntityActive(bool active)
        {
            // An empty stream is an empty draw. An ordinary empty instance list
            // instead means one copy of the mesh at its entity transform.
            m_scene->active.store(active && (!m_stream || !m_scene->instances.empty()), std::memory_order_relaxed);
            InvalidateSpatialBounds();
        }
        std::unique_ptr<InstanceStream> m_stream;
        std::atomic<bool> m_spatial_dirty{true};
        bool m_spatial_dynamic = false;
        std::unique_ptr<RenderSceneData> m_scene;
        std::vector<Decal> m_decals;

        // geometry/mesh
        std::shared_ptr<Mesh> m_owned_mesh; // keeps the drawn mesh alive when it is shared owned, null for meshes nobody shares
        bool m_bounding_box_dirty             = true;
        bool m_bounding_box_override          = false;
        math::BoundingBox m_bounding_box_mesh = math::BoundingBox::Unit;

        // material
        bool m_material_default = false;
        MaterialOverride m_material_override;

        // instancing

        // Updated with the aggregate AABB on instance, mesh or world-transform changes.
        // Shadow slices reuse these exact bounds instead of unpacking every transform each frame.
        std::vector<math::BoundingBox> m_instance_bounds;
        std::vector<float> m_instance_wind_padding;
        std::vector<InstanceBoundsGroup> m_instance_bounds_groups;
        std::vector<uint32_t> m_instance_bounds_order;
        uint32_t m_global_instance_offset = 0; // 0 means non-instanced reads identity from slot 0 of the global instance pool
        struct InstanceRange
        {
            uint32_t offset;
            uint32_t capacity;
        };
        std::shared_ptr<InstanceRange> m_instance_range;
        void AppendInstanceRange();
        // bumped by every instance edit, caches built from the instance list compare it
        uint64_t m_instance_revision = 0;
        float m_instance_scale_bound = 0.0f;
        // inverse of m_instance_bounds_order, built on the first single instance edit
        std::vector<uint32_t> m_instance_bounds_group_of;

        // blas refit
        bool m_needs_blas_refit  = false;
        bool m_allow_blas_update = false;

        math::Vector3 m_motion_blur_angular_velocity = math::Vector3::Zero;
        math::Vector3 m_motion_blur_pivot_local = math::Vector3::Zero;
        math::Vector2 m_motion_blur_disc = math::Vector2::Zero;
        bool m_motion_blur_has_angular_velocity = false;
        uint32_t m_motion_blur_id = 0;
        uint64_t m_motion_blur_group = 0; // wheel root entity, pivot is local to this root

        // misc
        uint64_t m_bounds_transform_revision = uint64_t(-1);
        bool m_bounds_entity_active = false;
        math::Matrix m_transform_previous = math::Matrix::Identity;

        // deferred default material assignment (renderer may not be ready during load)
        bool m_needs_default_material = false;

        uint64_t m_previous_lights  = 0; // lights whose frustums this entity was in last frame
    };
}
