/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../physical_device.h"
#include <cstring>
#include <memory>
#pragma warning(push, 0)
#include "../../../third_party/nvapi/nvapi.h"
#pragma warning(pop)
#pragma comment(lib, "third_party/nvapi/amd64/nvapi64.lib")

namespace spartan::cluster_blas
{
    using Operation = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_DESC;
    using Requirements = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO;
    using TriangleArgs = NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_MULTI_INDIRECT_TRIANGLE_CLUSTER_ARGS;
    using BlasArgs = NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_MULTI_INDIRECT_CLUSTER_ARGS;

    inline bool check(NvAPI_Status status, const char* operation)
    {
        if (status == NVAPI_OK)
            return true;

        NvAPI_ShortString message = {};
        NvAPI_GetErrorMessage(status, message);
        SP_LOG_WARNING("NVAPI %s failed (%d, %s), using triangle BLAS", operation, static_cast<int>(status), message);
        return false;
    }

    // The driver option applies to all subsequently created pipelines, including
    // compute shaders using inline ray queries. Call during device initialization.
    inline bool supported()
    {
        if (!RHI_Context::device || !RHI_Device::GetPrimaryPhysicalDevice() || !RHI_Device::GetPrimaryPhysicalDevice()->IsNvidia())
            return false;

        struct Runtime
        {
            NvAPI_Status status = NvAPI_Initialize();
            ~Runtime() { if (status == NVAPI_OK) NvAPI_Unload(); }
        };
        static const Runtime runtime;
        static const bool enabled = []()
        {
            if (runtime.status != NVAPI_OK)
                return false;

            NVAPI_D3D12_RAYTRACING_CLUSTER_OPERATIONS_CAPS caps = {};
            if (NvAPI_D3D12_GetRaytracingCaps(RHI_Context::device, NVAPI_D3D12_RAYTRACING_CAPS_TYPE_CLUSTER_OPERATIONS,
                                               &caps, sizeof(caps)) != NVAPI_OK ||
                !(caps & NVAPI_D3D12_RAYTRACING_CLUSTER_OPERATIONS_CAP_STANDARD))
                return false;

            NVAPI_D3D12_SET_CREATE_PIPELINE_STATE_OPTIONS_PARAMS options = {};
            options.version = NVAPI_D3D12_SET_CREATE_PIPELINE_STATE_OPTIONS_PARAMS_VER;
            options.flags = NVAPI_D3D12_PIPELINE_CREATION_STATE_FLAGS_ENABLE_CLUSTER_SUPPORT;
            return check(NvAPI_D3D12_SetCreatePipelineStateOptions(RHI_Context::device, &options), "cluster pipeline support");
        }();
        return enabled;
    }

    // Even a failed second operation leaves the first build recorded on the GPU.
    struct Retire
    {
        void operator()(ID3D12Resource* resource) const
        {
            RHI_Device::DeletionQueueAdd(RHI_Resource_Type::Buffer, resource);
        }
    };
    using Buffer = std::unique_ptr<ID3D12Resource, Retire>;

    inline Buffer allocate(uint64_t bytes, GpuMemoryKind kind, const char* name)
    {
        const bool upload = kind == GpuMemoryKind::Upload;
        D3D12_RESOURCE_DESC1 desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = desc.SampleDesc.Count = 1;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (!upload)
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (kind == GpuMemoryKind::AccelerationStructure)
            desc.Flags |= D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE;

        ID3D12Resource* resource = nullptr;
        const auto heap = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
        if (FAILED(d3d12_gpu_memory::create_resource(heap, desc, &resource)))
        {
            SP_LOG_WARNING("Could not allocate %s (%llu bytes), using triangle BLAS", name, bytes);
            return {};
        }
        d3d12_state::SetIsBuffer(resource, true);
        d3d12_state::SetSubresourceCount(resource, 1);
        d3d12_utility::debug::set_name(resource, name);
        d3d12_gpu_memory::register_resource(resource, kind, name);
        return Buffer(resource);
    }

    inline bool size_operation(const Operation& op, Requirements& result)
    {
        NVAPI_GET_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO_PARAMS params = {};
        params.version = NVAPI_GET_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO_PARAMS_VER;
        params.pInput = &op.inputs;
        params.pInfo = &result;
        return check(NvAPI_D3D12_GetRaytracingMultiIndirectClusterOperationRequirementsInfo(RHI_Context::device, &params),
                     "cluster sizing") && result.resultDataMaxSizeInBytes != 0;
    }

    inline bool execute(ID3D12GraphicsCommandList7* cmd, const Operation& op, const char* name)
    {
        NVAPI_RAYTRACING_EXECUTE_MULTI_INDIRECT_CLUSTER_OPERATION_PARAMS params = {};
        params.version = NVAPI_RAYTRACING_EXECUTE_MULTI_INDIRECT_CLUSTER_OPERATION_PARAMS_VER;
        params.pDesc = &op;
        return check(NvAPI_D3D12_RaytracingExecuteMultiIndirectClusterOperation(cmd, &params), name);
    }

    inline bool build(ID3D12GraphicsCommandList7* cmd, const RHI_ClusterGeometry& geometry, bool transparent,
                      ID3D12Resource*& out_blas, ID3D12Resource*& out_clas, uint64_t& out_bytes)
    {
        out_blas = out_clas = nullptr;
        out_bytes = 0;
        if (!cmd || !supported() || geometry.clusters.empty() || geometry.clusters.size() > UINT32_MAX)
            return false;

        const uint32_t count = static_cast<uint32_t>(geometry.clusters.size());
        Operation triangles = {};
        triangles.inputs.type = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_BUILD_CLAS_FROM_TRIANGLES;
        triangles.inputs.mode = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_IMPLICIT_DESTINATIONS;
        triangles.inputs.flags = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAG_FAST_TRACE;
        triangles.inputs.maxArgCount = count;
        auto& limits = triangles.inputs.trianglesDesc;
        limits.vertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        limits.maxUniqueGeometryCountPerArg = 1;
        for (const auto& c : geometry.clusters)
        {
            if (c.triangle_count == 0 || c.triangle_count > 256 || c.vertex_count == 0 || c.vertex_count > 256 ||
                c.first_triangle > NVAPI_D3D12_RAYTRACING_MAXIMUM_GEOMETRY_INDEX ||
                c.first_triangle != limits.maxTotalTriangleCount || c.first_vertex != limits.maxTotalVertexCount ||
                c.first_vertex > UINT32_MAX - c.vertex_count)
                return false;
            limits.maxGeometryIndexValue = c.first_triangle;
            limits.maxTriangleCountPerArg = std::max<NvU32>(limits.maxTriangleCountPerArg, c.triangle_count);
            limits.maxVertexCountPerArg = std::max<NvU32>(limits.maxVertexCountPerArg, c.vertex_count);
            limits.maxTotalTriangleCount += c.triangle_count;
            limits.maxTotalVertexCount += c.vertex_count;
        }
        if (geometry.indices.size() != 3ull * limits.maxTotalTriangleCount ||
            geometry.positions.size() != 3ull * limits.maxTotalVertexCount)
            return false;

        // Use an explicit BLAS destination so the CPU knows its TLAS address
        // without reading back the driver's compact CLAS address array.
        Operation bottom = {};
        bottom.inputs.type = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_BUILD_BLAS_FROM_CLAS;
        bottom.inputs.mode = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_EXPLICIT_DESTINATIONS;
        bottom.inputs.flags = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAG_FAST_TRACE;
        bottom.inputs.maxArgCount = 1;
        bottom.inputs.clasDesc.maxTotalClasCount = bottom.inputs.clasDesc.maxClasCountPerArg = count;

        Requirements clas_size = {}, blas_size = {};
        if (!size_operation(triangles, clas_size) || !size_operation(bottom, blas_size))
            return false;

        const uint64_t blas_offset = sizeof(TriangleArgs) * count;
        const uint64_t destination_offset = blas_offset + sizeof(BlasArgs);
        const uint64_t positions_offset = destination_offset + sizeof(uint64_t);
        const uint64_t indices_offset = positions_offset + geometry.positions.size() * sizeof(float);
        const uint64_t scratch_size = (std::max(clas_size.scratchDataSizeInBytes, blas_size.scratchDataSizeInBytes) + 255u) & ~255ull;
        auto clas = allocate(clas_size.resultDataMaxSizeInBytes, GpuMemoryKind::AccelerationStructure, "CLAS");
        auto blas = allocate(blas_size.resultDataMaxSizeInBytes, GpuMemoryKind::AccelerationStructure, "Cluster BLAS");
        auto upload = allocate(indices_offset + geometry.indices.size(), GpuMemoryKind::Upload, "Cluster geometry and arguments");
        auto addresses = allocate(sizeof(uint64_t) * count, GpuMemoryKind::Storage, "CLAS addresses");
        // Reserve the tail for the explicit BLAS destination and its returned size.
        auto scratch = allocate(scratch_size + 16u, GpuMemoryKind::Storage, "Cluster scratch");
        if (!clas || !blas || !upload || !addresses || !scratch)
            return false;

        const uint64_t source = upload->GetGPUVirtualAddress();
        const uint64_t destination = blas->GetGPUVirtualAddress();
        const uint64_t work = scratch->GetGPUVirtualAddress();
        const uint64_t references = addresses->GetGPUVirtualAddress();
        void* mapped = nullptr;
        const D3D12_RANGE no_read = {};
        if (FAILED(upload->Map(0, &no_read, &mapped)))
            return false;
        auto* bytes = static_cast<uint8_t*>(mapped);
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto& c = geometry.clusters[i];
            TriangleArgs args = {};
            args.clusterId = i;
            args.triangleCount = c.triangle_count;
            args.vertexCount = c.vertex_count;
            args.indexFormat = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_INDEX_FORMAT_8BIT;
            // PrimitiveIndex is local to the CLAS. GeometryIndex restores its
            // first triangle in the original shading index buffer.
            args.baseGeometryIndexAndFlags = c.first_triangle;
            if (!transparent)
                args.baseGeometryIndexAndFlags |= NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_GEOMETRY_FLAG_OPAQUE;
            args.vertexBufferStride = 3 * sizeof(float);
            args.indexBufferStride = 1;
            args.vertexBuffer = source + positions_offset + c.first_vertex * 3ull * sizeof(float);
            args.indexBuffer = source + indices_offset + c.first_triangle * 3ull;
            std::memcpy(bytes + sizeof(args) * i, &args, sizeof(args));
        }
        const BlasArgs blas_args = { count, 0, references };
        std::memcpy(bytes + blas_offset, &blas_args, sizeof(blas_args));
        std::memcpy(bytes + destination_offset, &destination, sizeof(destination));
        std::memcpy(bytes + positions_offset, geometry.positions.data(), geometry.positions.size() * sizeof(float));
        std::memcpy(bytes + indices_offset, geometry.indices.data(), geometry.indices.size());
        upload->Unmap(0, nullptr);

        const auto build_sync = D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COMPUTE_SHADING;
        cmd->CopyBufferRegion(scratch.get(), scratch_size, upload.get(), destination_offset, sizeof(destination));
        d3d12_barriers::SubmitBuffer(cmd, scratch.get(), D3D12_BARRIER_SYNC_COPY, build_sync,
                                     D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
        triangles.batchResultData = clas->GetGPUVirtualAddress();
        triangles.batchScratchData = work;
        triangles.destinationAddressArray = { references, sizeof(uint64_t) };
        triangles.indirectArgArray = { source, sizeof(TriangleArgs) };
        if (!execute(cmd, triangles, "CLAS build"))
            return false;

        // Make both the CLAS and the addresses emitted by the driver readable.
        // The second build can reuse scratch only after the first one completes.
        d3d12_barriers::SubmitBuffer(cmd, clas.get(), build_sync, build_sync,
            D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE, D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ);
        d3d12_barriers::SubmitBuffer(cmd, addresses.get(), build_sync, build_sync,
            D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
        d3d12_barriers::SubmitBuffer(cmd, scratch.get(), build_sync, build_sync,
            D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
        bottom.batchScratchData = work;
        bottom.destinationAddressArray = { work + scratch_size, sizeof(uint64_t) };
        bottom.resultSizeArray = { work + scratch_size + sizeof(uint64_t), sizeof(uint32_t) };
        bottom.indirectArgArray = { source + blas_offset, sizeof(BlasArgs) };
        if (!execute(cmd, bottom, "cluster BLAS build"))
            return false;
        d3d12_barriers::SubmitBuffer(cmd, blas.get(), build_sync, build_sync | D3D12_BARRIER_SYNC_RAYTRACING,
            D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE, D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ);

        out_blas = blas.release();
        out_clas = clas.release();
        out_bytes = clas_size.resultDataMaxSizeInBytes + blas_size.resultDataMaxSizeInBytes;
        return true;
    }
}
