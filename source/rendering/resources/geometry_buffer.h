/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =====================
#include "../../rhi/vertex.h"
#include "buffers.h"
#include "instance.h"
#include <array>
#include <memory>
#include <span>
#include <string>
//================================

namespace spartan
{
    class RHI_Buffer;
    struct GeometryCluster;
    struct GeometryPageSource;
    struct ResidentGeometryPage
    {
        uint32_t vertices, indices, meshlets, remaps, micro, meshlet_count, index_count, vertex_count;
    };

    // Owns a slice of the global vertex or index buffer. The space is reused once the last owner is gone
    // and every frame that could still read it has finished.
    struct GeometryAllocation
    {
        enum class Stream : uint8_t { Vertices, Indices, MeshletBounds, MeshletVertices, MeshletMicro, Count };

        GeometryAllocation() = default;
        ~GeometryAllocation();
        GeometryAllocation(const GeometryAllocation&) = delete;
        GeometryAllocation& operator=(const GeometryAllocation&) = delete;

        Stream stream   = Stream::Vertices;
        uint32_t offset = 0;
        uint32_t count  = 0;
        uint32_t base   = 0; // what shaders address the slice with, differs from the offset for packed meshlet remaps
        uint32_t epoch  = 0; // allocations outlived by the buffers they point into free nothing
        bool reused     = false;
        uint64_t upload = 0; // a reused slice still shows its previous contents until this upload has run

        bool IsResident() const;
    };

    // one global vertex and index buffer for all world geometry, meshes append during loading and receive base offsets
    class GeometryBuffer
    {
    public:
        // fills a free slice when one fits and appends otherwise, the slice lives as long as the returned owner
        static std::shared_ptr<GeometryAllocation> AllocateVertices(const RHI_Vertex_PosTexNorTan* data, uint32_t count);
        static std::shared_ptr<GeometryAllocation> AllocateIndices(const uint32_t* data, uint32_t count);
        static std::shared_ptr<GeometryAllocation> AllocateMeshletBounds(const Sb_MeshletBounds* data, uint32_t count);
        static std::shared_ptr<GeometryAllocation> AllocateMeshletVertices(const uint32_t* data, uint32_t count, const uint32_t* packed = nullptr);
        static std::shared_ptr<GeometryAllocation> AllocateMeshletMicroIndices(const uint32_t* data, uint32_t count);
        // takes ownership of a slice that was appended directly
        static std::shared_ptr<GeometryAllocation> Adopt(GeometryAllocation::Stream stream, uint32_t offset, uint32_t count);

        // append vertices to the global buffer, returns the base vertex offset
        static uint32_t AppendVertices(const RHI_Vertex_PosTexNorTan* data, uint32_t count);

        // append indices to the global buffer, returns the base index offset
        static uint32_t AppendIndices(const uint32_t* data, uint32_t count);

        // append meshlet bounds to the global buffer, returns the base meshlet offset
        static uint32_t AppendMeshletBounds(const Sb_MeshletBounds* data, uint32_t count);

        // A compact remap base counts halfwords, with bit 31 set. Raw bases count words.
        static constexpr uint32_t packed_remap_bit = 1u << 31;
        static uint32_t AppendMeshletVertices(const uint32_t* data, uint32_t count, const uint32_t* packed = nullptr);

        // append meshlet micro-indices, returns the base offset
        static uint32_t AppendMeshletMicroIndices(const uint32_t* data, uint32_t count);

        // append instances to the global instance buffer, returns the base instance offset
        // index 0 is reserved for the identity instance used by non-instanced draws
        static uint32_t AppendInstances(const Instance* data, uint32_t count, uint32_t capacity = 0);


        // overwrite instances in-place inside a range a previous append returned, false when the range is invalid
        // the cpu copy is immediate, the gpu copy is queued and coalesced by the next BuildIfDirty
        static bool UpdateInstances(const Instance* data, uint32_t offset, uint32_t count);

        // update existing vertices in-place, used by deformable meshes like cloth and skinning
        // the cpu copy is immediate, the gpu copy is queued and coalesced by the next BuildIfDirty
        // track_motion retains the previous rendered pose for a stable, whole-mesh range
        static void UpdateVertices(const RHI_Vertex_PosTexNorTan* data, uint32_t offset, uint32_t count, bool track_motion = false);

        // Publish a pose in section order. Each range retains its own motion history.
        struct VertexUpdate
        {
            const RHI_Vertex_PosTexNorTan* data;
            uint32_t offset;
            uint32_t count;
        };
        static void UpdateVertexRanges(std::span<const VertexUpdate> ranges);

        // relative offset into the same vertex arena, zero when this frame has no deformation
        static uint32_t GetPreviousVertexOffset(uint32_t offset);
        // freeze this frame's deformed ranges so GetPreviousVertexOffset answers without locking
        // until the next tracked vertex update
        static void SnapshotVertexHistory();
        static void UpdateIndices(const uint32_t* data, uint32_t offset, uint32_t count);
        static void UpdateMeshletBounds(const Sb_MeshletBounds* data, uint32_t offset, uint32_t count);
        static void UpdateMeshletVertices(const uint32_t* data, uint32_t offset, uint32_t count);
        static void UpdateMeshletMicroIndices(const uint32_t* data, uint32_t offset, uint32_t count);

        // uploads only the new portion when it fits the existing capacity, otherwise recreates with headroom
        // A positive world-load budget can yield between submissions. Retry next tick on false.
        static bool BuildIfDirty(float upload_budget_ms = 0.0f);
        struct GeometryPageRequest
        {
            std::shared_ptr<const GeometryPageSource> source;
            float error = 0.0f;
        };
        static uint32_t SelectInstancePages(const GeometryCluster& cluster, float density, ResidentGeometryPage* pages, float* errors);
        static bool SelectPage(const GeometryCluster& cluster, float pixels_per_unit, ResidentGeometryPage& resident);
        static uint32_t SelectInstancePagesParallel(const GeometryCluster& cluster, float density, ResidentGeometryPage* pages, float* errors, std::vector<GeometryPageRequest>& pending_requests);
        static bool SelectPageParallel(const GeometryCluster& cluster, float pixels_per_unit, ResidentGeometryPage& resident, std::vector<GeometryPageRequest>& pending_requests);
        static void MergePageRequests(const std::vector<GeometryPageRequest>& pending_requests);
        struct PageStatistics
        {
            uint32_t resident = 0, pending = 0, requested = 0;
            uint32_t medium_resident = 0, medium_peak = 0;
            uint32_t large_resident = 0, large_peak = 0;
            uint64_t uploads = 0, evictions = 0;
        };
        static PageStatistics GetPageStatistics();
        static void UploadReadyPages();

        // request capacity floors, the next BuildIfDirty grows the gpu buffers if they are smaller
        // can be called before world load with a budget so we avoid mid-load rebuilds
        static void Reserve(
            uint32_t vertex_count,
            uint32_t index_count,
            uint32_t meshlet_bounds_count,
            uint32_t meshlet_vertex_count,
            uint32_t meshlet_micro_count,
            uint32_t instance_count
        );

        // Capacity hints only: stale/missing hints never affect geometry or offsets.
        using Capacity = std::array<uint32_t, 6>; // Reserve order, excluding streaming pages
        static void ReserveForWorldLoad(const std::string& resources, const Capacity& minimum, float world_page_budget = 0.0f);
        static void SaveWorldLoadCapacity(const std::string& resources);

        // destroy gpu buffers and clear cpu data
        static void Shutdown();

        static RHI_Buffer* GetVertexBuffer();
        static RHI_Buffer* GetIndexBuffer();
        static RHI_Buffer* GetMeshletBoundsBuffer();
        static RHI_Buffer* GetMeshletVertexBuffer();
        static RHI_Buffer* GetMeshletMicroIndexBuffer();
        static RHI_Buffer* GetInstanceBuffer();

        // elements ever appended to the vertex and index buffers, without the streaming page pool
        struct Usage
        {
            uint64_t vertices = 0, indices = 0, page_vertices = 0, page_indices = 0;
            uint64_t free_vertices = 0, free_indices = 0; // freed and ready for reuse
        };
        static Usage GetUsage();

        // heap held by the cpu side accumulators
        static uint64_t GetCpuBytes();

        // appended bytes still waiting for BuildIfDirty
        static uint64_t GetPendingUploadBytes();

        // true once vertices [0, vertex_end) and indices [0, index_end) are uploaded, gpu reads past that fault the device
        static bool IsResident(uint32_t vertex_end, uint32_t index_end);
        static bool HasDeferredMeshUploads();
    };
}
