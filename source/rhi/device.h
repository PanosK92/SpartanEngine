/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =================================
#include "physical_device.h"
#include <array>
#include <memory>
#include <map>
#include <mutex>
#include <vector>
#include "descriptor.h"
#include "definitions.h"
#include "sync_primitive.h"
//============================================

namespace spartan
{
    class RHI_CommandList;
    class RHI_SwapChain;
    class RHI_SyncPrimitive;
    class RHI_Texture;
    class RHI_Sampler;

    enum class RHI_Frame_List
    {
        Graphics,
        ComputeA,
        ComputeB
    };

    struct RHI_DeviceCaps
    {
        float    timestamp_period                         = 0.0f;
        uint64_t min_uniform_buffer_offset_alignment      = 0;
        uint64_t min_storage_buffer_offset_alignment      = 0;
        uint64_t max_storage_buffer_range                 = UINT64_MAX;
        uint64_t min_acceleration_buffer_offset_alignment = 0;
        uint64_t optimal_buffer_copy_offset_alignment     = 0;
        uint32_t max_texture_2d_dimension                 = 0;
        uint32_t max_push_constant_size                   = 0;
        uint32_t max_dynamic_storage_buffers              = UINT32_MAX;
        uint32_t max_shading_rate_texel_size_x            = 0;
        uint32_t max_shading_rate_texel_size_y            = 0;
        uint32_t shader_group_handle_size                 = 0;
        uint32_t shader_group_handle_alignment            = 0;
        uint32_t shader_group_base_alignment              = 0;
        bool     vrs                                      = false;
        bool     xess                                     = false;
        bool     dlss                                     = false;
        bool     metalfx                                  = false;
        bool     ray_tracing                              = false;
        bool     inline_ray_tracing                       = false;
        bool     wave32                                   = false;
        bool     ray_tracing_clusters                     = false;
        bool     gpu_upload_heap                          = false;
        bool     mesh_shaders                             = false;
        bool     tessellation                             = true;
        // whether a vertex shader can recover firstInstance from an indirect draw
        bool     shader_base_instance                     = false;
        bool     shader_clip_distance                     = false;
        bool     bc_compression                           = true;
        // storage textures a compute shader can bind
        uint32_t max_storage_textures                     = UINT32_MAX;
        // largest depth target worth allocating
        uint32_t max_depth_target_dimension               = UINT32_MAX;
    };

    class RHI_Device
    {
    public:
        // core
        static void Initialize();
        static void Tick(const uint64_t frame_count);
        static void Destroy();

        // frame, swapchain and the three recording lists live here
        static void CreateSwapChain(
            void* sdl_window,
            uint32_t width,
            uint32_t height,
            RHI_Present_Mode present_mode,
            uint32_t buffer_count,
            bool hdr,
            const char* name
        );
        static void DestroySwapChain();
        static RHI_SwapChain* GetSwapChain();
        static void AcquireSwapChainImage();
        static void BlitToBackBuffer(RHI_Texture* texture);
        static void BeginFrame(bool acquire_compute);
        // reopens the compute lists a view already submitted, so another view can record into them in the same frame
        static void BeginComputeLists();
        static void Bind(RHI_Frame_List list);
        static void Bind(RHI_CommandList* cmd_list);
        static void TransferFrameListsOut(RHI_CommandList* out_lists[3], RHI_Frame_List& out_bound);
        static void TransferFrameListsIn(RHI_CommandList* const lists[3], RHI_Frame_List bound);
        static void ClearFrameLists();
        static bool IsRecording();
        static bool IsRecording(RHI_Frame_List list);
        static RHI_Queue_Type GetBoundQueueType();
        static RHI_Work Submit(
            RHI_Frame_List list,
            RHI_SyncPrimitive* semaphore_wait = nullptr,
            bool is_immediate = false,
            RHI_SyncPrimitive* semaphore_signal = nullptr,
            RHI_SyncPrimitive* semaphore_timeline_wait = nullptr,
            uint64_t timeline_wait_value = 0
        );
        static void SetFrameWait(RHI_SyncPrimitive* timeline_wait, uint64_t timeline_value);
        static RHI_Work EndFrame(
            RHI_SyncPrimitive* timeline_wait = nullptr,
            uint64_t timeline_value = 0
        );

        // queues
        static void QueueWaitAll(const bool flush = false);
        static uint32_t GetQueueIndex(const RHI_Queue_Type type);
        // true when compute work actually runs alongside graphics instead of being time sliced with it
        static bool IsAsyncComputeConcurrent();
        // true when concurrent compute can also read what graphics is reading
        static bool CanOverlapCompute();
        static RHI_Queue* GetQueue(const RHI_Queue_Type type);
        static void* GetQueueRhiResource(const RHI_Queue_Type type);

        // descriptors
#if defined(API_GRAPHICS_VULKAN)
        static void AllocateDescriptorSet(void*& resource, RHI_DescriptorSetLayout* descriptor_set_layout, const std::vector<RHI_DescriptorWithBinding>& descriptors);
        static std::unordered_map<uint64_t, RHI_DescriptorSet>& GetDescriptorSets();
        static std::mutex& GetDescriptorSetMutex();
        static uint64_t GetDescriptorSetFrame();
        static void DescriptorSetInvalidateReferencingResource(void* resource);
#endif
        static void* GetDescriptorSet(const RHI_Device_Bindless_Resource resource_type);
        static void* GetDescriptorSetLayout(const RHI_Device_Bindless_Resource resource_type);
        static void UpdateBindlessMaterials(std::array<RHI_Texture*, rhi_max_array_size>* textures, RHI_Buffer* parameters);
        static void UpdateBindlessLights(RHI_Buffer* parameters);
        static void UpdateBindlessSamplers(const std::shared_ptr<RHI_Sampler>* samplers, uint32_t count);
        static void UpdateBindlessAABBs(RHI_Buffer* buffer);
        static void UpdateBindlessDrawData(RHI_Buffer* buffer);
        static void UpdateBindlessGeometryVertices(RHI_Buffer* buffer);
        static void UpdateBindlessGeometryIndices(RHI_Buffer* buffer);
        static void UpdateBindlessInstances(RHI_Buffer* buffer);

        // pipelines
        // One-shot jobs can retain a pending PSO to wait outside the device cache lock.
        static void GetOrCreatePipeline(RHI_PipelineState& pso, RHI_Pipeline*& pipeline, std::shared_ptr<RHI_Pipeline>* pending = nullptr);
#if defined(API_GRAPHICS_VULKAN)
        static void GetOrCreatePipeline(RHI_PipelineState& pso, RHI_Pipeline*& pipeline, RHI_DescriptorSetLayout*& descriptor_set_layout, std::shared_ptr<RHI_Pipeline>* pending = nullptr);
#endif
        static uint32_t GetPipelineCount();
        // pipelines still compiling in the background, their passes are skipped until they are ready
        static uint32_t GetPipelineCompilingCount();
        static void* GetPipelineCache();

        // deletion queue
        static void DeletionQueueAdd(const RHI_Resource_Type resource_type, void* resource);
        static void DeletionQueueParse();
        static void DeletionQueueFlush();
        static bool DeletionQueueNeedsToParse();

        // memory
        static void* MemoryGetMappedDataFromBuffer(void* resource);
        // transient buffers are replaced soon after creation (uncompacted blas), keeping them apart stops them from pinning long-lived memory blocks
        // allow_failure is for optional allocations with a safe caller-owned fallback (such as BLAS compaction).
        static void MemoryBufferCreate(void*& resource, const uint64_t size, uint32_t flags_usage, uint32_t flags_memory, const void* data_initial, const char* name, const bool transient = false, const bool allow_failure = false);
        static void MemoryBufferDestroy(void*& resource);
        static void MemoryTextureCreate(RHI_Texture* texture);
        static void MemoryTextureDestroy(void*& resource);
        static void MemoryMap(void* resource, void*& mapped_data);
        static void MemoryUnmap(void* resource);
        static uint64_t MemoryGetAllocatedMb();
        static uint64_t MemoryGetAvailableMb();
        static uint64_t MemoryGetTotalMb();

        // staging buffer pool - avoids per-upload allocation churn
#if defined(API_GRAPHICS_D3D12)
        static void* StagingBufferAcquire(uint64_t size, bool vertex_upload = false);
#else
        static void* StagingBufferAcquire(uint64_t size);
#endif
        static void StagingBufferRelease(void* buffer);
        static void StagingBufferPoolDestroy();

        // Profiling clocks. Calibration never waits for GPU execution.
        static double GetCpuTimestampMs();
        static RHI_TimestampCalibration GetTimestampCalibration(RHI_Queue_Type queue);

        // capabilities and silicon limits
        static const RHI_DeviceCaps& Caps() { return m_caps; }

        // markers
        static void MarkerBegin(RHI_CommandList* cmd_list, const char* name, const math::Vector4& color);
        static void MarkerEnd(RHI_CommandList* cmd_list);

        // physical device
        static void PhysicalDeviceRegister(const RHI_PhysicalDevice& physical_device);
        static void PhysicalDeviceSetPrimary(const uint32_t index);
        static std::vector<RHI_PhysicalDevice>& PhysicalDeviceGet();

        // device state
        static bool IsDeviceLost()  { return m_device_lost; }
        static void SetDeviceLost() { m_device_lost = true; }

        // api metadata (keeps shared code free of backend headers)
        static RHI_Api_Type GetApiType();
        static const char* GetApiTypeString();
        static const char* GetApiVersionString();
        static uint32_t GetSdlWindowFlags();
        static bool SupportsImGuiMultiViewport();

        // misc
        static uint64_t GetBufferDeviceAddress(void* buffer);
        static void SetResourceName(void* resource, const RHI_Resource_Type resource_type, const char* name);
        static bool IsValidResolution(const uint32_t width, const uint32_t height);
        static uint32_t GetDescriptorType(const RHI_Descriptor& descriptor);
        static RHI_PhysicalDevice* GetPrimaryPhysicalDevice();
        static void SetVariableRateShading(const RHI_CommandList* cmd_list, const bool enabled);

        // renderer hooks, keeps the rhi from including renderer headers
        static void SetPipelineBoundCallback(void (*callback)(RHI_CommandList*));
        static void InvokePipelineBound(RHI_CommandList* cmd_list);
        // pushed before a draw or dispatch that uses standard resources and pushed nothing itself, data must outlive the device
        static void SetDefaultPushConstants(const void* data, uint32_t size);
        static const void* GetDefaultPushConstants(uint32_t& size);
        static void SetScaleDimensionCallback(uint32_t (*callback)(uint32_t, float));
        static uint32_t ScaleDimension(uint32_t dimension, float scale = -1.0f);
        static void SetDummyVertexBuffer(RHI_Buffer* buffer);
        static RHI_Buffer* GetDummyVertexBuffer();

    private:
        static RHI_CommandList* Cmd();
        static RHI_CommandList* Cmd(RHI_Frame_List list);
        friend class RHI_CommandList;
        friend class RHI_Buffer;
        friend class RHI_Texture;
        friend class RHI_VendorTechnology;
        friend class RHI_FrameGeneration;
        friend class RHI_AccelerationStructure;
        // capabilities
        static RHI_DeviceCaps m_caps;
        static void (*m_pipeline_bound_callback)(RHI_CommandList*);
        static const void* m_default_push_constants;
        static uint32_t m_default_push_constants_size;
        static uint32_t (*m_scale_dimension_callback)(uint32_t, float);
        static RHI_Buffer* m_dummy_vertex_buffer;

        // misc
        static bool m_device_lost;
        static uint32_t m_physical_device_index;
    };
}
