/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =====================
#include "../core/spartan_object.h"
#include "definitions.h"
#include <vector>
#include <array>
#include <memory>
//================================

namespace spartan
{
    struct RHI_PendingWork;

   enum class RHI_AccelerationStructureType
    {
        Bottom,
        Top,
        Max
    };

    struct RHI_AccelerationStructureGeometry
    {
        bool transparent                  = false;
        RHI_Format vertex_format          = RHI_Format::Max;
        uint64_t vertex_buffer_address    = 0;
        uint32_t vertex_stride            = 0;
        uint32_t max_vertex               = 0;
        RHI_Format index_format           = RHI_Format::Max;
        uint64_t index_buffer_address     = 0;
    };

    struct RHI_AccelerationStructureInstance
    {
        std::array<float, 12> transform                      = {}; // row-major 3x4 matrix
        uint32_t instance_custom_index                       = 0;
        uint32_t mask                                        = 0xFF;
        uint32_t instance_shader_binding_table_record_offset = 0;
        uint32_t flags                                       = 0;
        uint64_t device_address                              = 0;
    };

    // Static triangle runs in the same order as the material's shading index buffer.
    struct RHI_ClusterGeometry
    {
        struct Cluster
        {
            uint32_t first_triangle, triangle_count;
            uint32_t first_vertex, vertex_count;
        };
        std::vector<Cluster> clusters;
        std::vector<float> positions; // xyz, contiguous per cluster
        std::vector<uint8_t> indices; // local to each run
    };

    struct RHI_BlasBuildItem
    {
        class RHI_AccelerationStructure* target    = nullptr;
        RHI_AccelerationStructureGeometry geometry = {};
        uint32_t primitive_count                   = 0;
        bool allow_update                          = false;
        std::shared_ptr<const RHI_ClusterGeometry> clusters;
    };

    class RHI_AccelerationStructure : public SpartanObject
    {
    public:
        RHI_AccelerationStructure(const RHI_AccelerationStructureType type, const char* name);
        ~RHI_AccelerationStructure();

        // One synchronization point after a run of independent in-place refits.
        class RefitBatch
        {
        public:
            RefitBatch();
            ~RefitBatch();
            RefitBatch(const RefitBatch&) = delete;
            RefitBatch& operator=(const RefitBatch&) = delete;
        };

        static bool InitializeClusters();

        void BuildBottomLevel(const std::vector<RHI_AccelerationStructureGeometry>& geometries, const std::vector<uint32_t>& primitive_counts, bool allow_update = false);
        void BuildBottomLevel(RHI_CommandList* cmd_list, const std::vector<RHI_AccelerationStructureGeometry>& geometries, const std::vector<uint32_t>& primitive_counts, bool allow_update = false);
        static void BuildBottomLevelBatch(
            const std::vector<RHI_BlasBuildItem>& items,
            RHI_SyncPrimitive* wait_timeline = nullptr,
            uint64_t wait_value              = 0
        );
        static void BuildBottomLevelBatch(
            RHI_CommandList* cmd_list,
            const std::vector<RHI_BlasBuildItem>& items,
            RHI_SyncPrimitive* wait_timeline = nullptr,
            uint64_t wait_value              = 0
        );
        void RefitBottomLevel(const std::vector<RHI_AccelerationStructureGeometry>& geometries, const std::vector<uint32_t>& primitive_counts);
        void RefitBottomLevel(RHI_CommandList* cmd_list, const std::vector<RHI_AccelerationStructureGeometry>& geometries, const std::vector<uint32_t>& primitive_counts);
        void BuildTopLevel(const std::vector<RHI_AccelerationStructureInstance>& instances);
        void BuildTopLevel(RHI_CommandList* cmd_list, const std::vector<RHI_AccelerationStructureInstance>& instances);
        void UpdateTopLevel(const std::vector<RHI_AccelerationStructureInstance>& instances, const std::vector<uint32_t>& dirty_indices);
        void UpdateTopLevel(RHI_CommandList* cmd_list, const std::vector<RHI_AccelerationStructureInstance>& instances, const std::vector<uint32_t>& dirty_indices);

        // misc
        uint64_t GetDeviceAddress();
        void* GetRhiResource() const                  { return m_rhi_resource; }
        bool HasTopLevelInstances() const             { return m_tlas_instance_count != 0; }
        RHI_AccelerationStructureType GetType() const { return m_type; }
        bool CanRefit() const                         { return m_allow_update && m_rhi_resource; }
        uint64_t GetSize() const                      { return m_size; }

        // Keep a bounded arena between small streaming batches. The build
        // barrier already orders scratch reuse across waves. Teardown
        // releases the arena unconditionally after the queues retire.
        static void TrimSharedBlasScratch()
        {
            if (s_blas_scratch_buffer_size > 8ull * 1024 * 1024)
                FreeSharedBlasScratch();
        }

        static void FreeSharedBlasScratch();

        // blas are built with worst case storage, once the gpu has finished a build this copies it
        // into storage sized to the compacted result (roughly half), returns true when any blas device address
        // changed so the tlas has to be rebuilt against the new addresses
        static bool CompactBottomLevels(uint32_t max_copies = 256);
        static void DestroyCompactionResources();
        static uint64_t GetBottomLevelBytes()         { return s_blas_bytes; }
        static uint32_t GetCompactionPendingCount()   { return static_cast<uint32_t>(s_compaction_pending.size()); }

    private:
        void Destroy();
        void CancelCompaction();

        // misc
        RHI_AccelerationStructureType m_type = RHI_AccelerationStructureType::Max;
        uint64_t m_size                      = 0;
        uint64_t m_device_address            = 0;
        bool m_allow_update                  = false;
        uint32_t m_tlas_instance_count = 0;
        uint32_t m_tlas_refit_count = 0;

        // rhi
        void* m_rhi_resource         = nullptr;
        void* m_rhi_resource_results = nullptr;
        void* m_cluster_storage      = nullptr;

        // one instance upload per frame in flight, the renderer runs up to renderer_draw_data_buffer_count (4)
        // frames ahead of the gpu, with fewer copies the cpu overwrites the transforms of a frame the gpu has not
        // built yet, so moving geometry (the player car) traces against a pose from a later frame
        static const uint32_t buffer_count = 4;
        uint32_t m_buffer_index            = 0;
        void* m_scratch_buffer                                    = nullptr;
        uint64_t m_scratch_buffer_size                            = 0;
        std::array<void*, buffer_count> m_instance_buffer         = {};
        std::array<uint64_t, buffer_count> m_instance_buffer_size = {};
        std::array<void*, buffer_count> m_staging_buffer          = {};
        std::array<uint64_t, buffer_count> m_staging_buffer_size  = {};
        std::array<void*, buffer_count> m_staging_mapped          = {};
        std::array<uint64_t, buffer_count> m_staging_generation   = {};
        std::array<std::vector<uint32_t>, buffer_count> m_dirty_ring = {};
        std::vector<uint8_t> m_packed_instances;
        uint64_t m_instance_generation     = 0;
        uint64_t m_full_rebuild_generation = 0;

        // shared scratch across all blas builds, grows monotonically
        // building 2148 blas with per-instance scratch oom'd the gpu, sharing one keeps it bounded
        static void* s_blas_scratch_buffer;
        static uint64_t s_blas_scratch_buffer_size;

        // compaction
        uint32_t m_compaction_query = UINT32_MAX;
        uint64_t m_compaction_generation = 0;
        std::shared_ptr<const RHI_PendingWork> m_compaction_ready;
        static std::vector<RHI_AccelerationStructure*> s_compaction_pending;
        static uint64_t s_blas_bytes;
        static uint64_t s_compaction_generation;
    };
}
