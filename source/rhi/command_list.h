/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =================================
#include <atomic>
#include <bitset>
#include <memory_resource>
#include <unordered_map>
#include "definitions.h"
#include "pipeline_state.h"
#include "buffer.h"
#include "sync_primitive.h"
#include "viewport.h"
#include "../core/spartan_object.h"
#include <stack>
//============================================

namespace spartan
{
    // forward declaration
    namespace math { class Rectangle; }

    enum class RHI_CommandListState : uint8_t
    {
        Idle,
        Recording,
        Submitted
    };

    struct PendingBarrierInfo
    {
        RHI_Barrier barrier;
        void* image                 = nullptr;
        uint32_t aspect_mask        = 0;
        uint32_t mip_index          = 0;
        uint32_t mip_range          = 0;
        uint32_t array_length       = 0;
        RHI_Image_Layout layout_old = RHI_Image_Layout::Max;
        RHI_Image_Layout layout_new = RHI_Image_Layout::Max;
        bool is_depth               = false;

        // for image sync with per-mip views (pre-captured layouts at insert time)
        std::array<RHI_Image_Layout, rhi_max_mip_count> per_mip_layouts = {};
        uint32_t per_mip_count                                          = 0;
        bool per_mip_layouts_differ                                     = false;
    };

    struct RHI_Tracked_Usage
    {
        RHI_Resource_Access access = RHI_Resource_Access::None;
        RHI_Resource_Usage usage   = RHI_Resource_Usage::None;
        RHI_Barrier_Scope scope    = RHI_Barrier_Scope::All;
        RHI_Queue_Type queue       = RHI_Queue_Type::Max;
        RHI_Image_Layout layout    = RHI_Image_Layout::Max;
        bool unsynced              = false;
    };

    struct RHI_Tracked_Texture_Binding
    {
        RHI_Texture* texture       = nullptr;
        uint32_t mip_index         = 0;
        uint32_t mip_range         = 0;
        uint32_t array_layer       = rhi_all_mips;
        RHI_Resource_Access access = RHI_Resource_Access::None;
        RHI_Resource_Usage usage   = RHI_Resource_Usage::Shader;
        RHI_Image_Layout layout    = RHI_Image_Layout::Max;
    };

    struct RHI_Tracked_Buffer_Binding
    {
        RHI_Buffer* buffer         = nullptr;
        RHI_Resource_Access access = RHI_Resource_Access::None;
        RHI_Resource_Usage usage   = RHI_Resource_Usage::None;
    };

    struct RHI_TimestampSample
    {
        static constexpr uint32_t capacity = 256;
        std::array<uint64_t, capacity> ticks = {};
        std::array<bool, capacity> available = {};
        RHI_SubmissionSync sync;
        uint32_t pending_ends = 0;
        uint32_t count = 0;
        bool ready = false;
    };

    // a binding made inside a pass, it stays bound until the pass ends and is replayed after every pipeline bind
    struct RHI_Pass_Binding
    {
        enum class Kind : uint8_t
        {
            Texture,
            Buffer,
            ConstantBuffer,
            AccelerationStructure
        };

        Kind kind            = Kind::Texture;
        const char* name     = nullptr; // resolved against the bound pipeline, used instead of slot when set
        uint32_t slot        = 0;
        bool uav             = false;
        void* resource       = nullptr;
        uint32_t mip_index   = 0;
        uint32_t mip_range   = 0;
        uint32_t array_layer = 0;
    };

    class RHI_CommandList : public SpartanObject
    {
    public:
        RHI_CommandList(RHI_Queue* queue, void* cmd_pool, const char* name);
        ~RHI_CommandList();

        void Begin();
        void Submit(RHI_SyncPrimitive* semaphore_wait, const bool is_immediate, RHI_SyncPrimitive* semaphore_signal = nullptr,
                    RHI_SyncPrimitive* semaphore_timeline_wait = nullptr, uint64_t timeline_wait_value = 0);
        void WaitForExecution(const bool log_wait_time = false);
        bool IsExecutionComplete();
        void RetainStagingBuffer(void* buffer) { m_upload_buffers.push_back(buffer); }
        RHI_Work GetWork() const { return { m_rendering_complete_semaphore_timeline, m_last_timeline_signal_value }; }
        static std::shared_ptr<const RHI_PendingWork> CapturePendingWork();
        static RHI_Work GetPendingUpload();

        // immediate execution
        static RHI_CommandList* ImmediateExecutionBegin(const RHI_Queue_Type queue_type);
        static void ImmediateExecutionEnd(RHI_CommandList* cmd_list, bool wait = true);
        static void ImmediateExecutionShutdown();

        RHI_SyncPrimitive* GetTimelineSemaphore()                  { return m_rendering_complete_semaphore_timeline.get(); }
        uint64_t GetSubmissionOrder() const { return m_submission_order; }
        uint64_t GetLastTimelineSignalValue() const                { return m_last_timeline_signal_value; }
        const RHI_CommandListState GetState() const                { return m_state; }
        RHI_Queue* GetQueue() const                                { return m_queue; }
        void* GetRhiResourcePipeline();
        void* GetRhiResource() const { return m_rhi_resource; }
        void* GetRhiState() const    { return m_rhi_state; }
        uint32_t GetMaxSrvSlots() const { UpdateBindingMasks(); return m_max_srv_slots; }
        uint32_t GetMaxUavSlots() const { UpdateBindingMasks(); return m_max_uav_slots; }
        uint32_t begin_timestamp() { return write_timestamp(true); }
        uint32_t end_timestamp()   { return write_timestamp(false); }
        void ReadbackTimestampsForProfiler();
        std::shared_ptr<RHI_TimestampSample> GetTimestampSample()
        {
            if (!m_timestamp_sample) m_timestamp_sample = std::make_shared<RHI_TimestampSample>();
            return m_timestamp_sample;
        }

    private:
        void set_pipeline_state(RHI_PipelineState& pso);

        // pass state setters, they record into the pending pso which is bound at the next draw, dispatch or trace
        void reset_pass(const char* name);

        // clear
        void clear_texture(
            RHI_Texture* texture,
            const Color& clear_color     = rhi_color_load,
            const float clear_depth      = rhi_depth_load,
            const uint32_t clear_stencil = rhi_stencil_load
        );

        // draw
        void draw(const uint32_t vertex_count, const uint32_t vertex_start_index = 0);
        void draw_indexed(const uint32_t index_count, const uint32_t index_offset = 0, const uint32_t vertex_offset = 0, const uint32_t instance_index = 0, const uint32_t instance_count = 1);
        void draw_indexed_indirect(RHI_Buffer* args_buffer, const uint32_t args_offset, const uint32_t draw_count = 1);
        void draw_indirect(RHI_Buffer* args_buffer, const uint32_t args_offset);
        // one mesh workgroup per IndirectDispatchArgs.group_count_x, args layout matches VkDrawMeshTasksIndirectCommandEXT / D3D12_DISPATCH_MESH_ARGUMENTS
        void draw_mesh_tasks_indirect(RHI_Buffer* args_buffer, const uint32_t args_offset = 0);

        // dispatch
        void dispatch(uint32_t x, uint32_t y, uint32_t z = 1);
        void dispatch(RHI_Texture* texture, float resolution_scale = 1.0f);
        void dispatch_indirect(RHI_Buffer* args_buffer, const uint32_t args_offset = 0);

        // trace rays
        void trace_rays(const uint32_t width, const uint32_t height);

        // blit
        void blit(RHI_Texture* source, RHI_Texture* destination, const bool blit_mips, const float source_scaling = 1.0f);
        void blit(RHI_Texture* source, RHI_SwapChain* destination);
        void blit_to_array_layer(RHI_Texture* source, RHI_Texture* destination, uint32_t dst_layer);
        void blit_to_xr_swapchain(RHI_Texture* source); // blit to openxr swapchain with aspect ratio preservation
        void prepare_for_present(RHI_SwapChain* swapchain);
        void prepare_texture_for_upload(RHI_Texture* texture);
        void prepare_textures_for_sampling(const std::array<RHI_Texture*, rhi_max_array_size>* textures);
        void prepare_buffer_for_compute(RHI_Buffer* buffer);
        void prepare_buffer_for_readback(RHI_Buffer* buffer);
        // compute writes then mesh/vs reads, renderdoc serializes this so freestanding runs race without it
        void prepare_buffer_for_graphics(RHI_Buffer* buffer);

        // copy
        void copy(RHI_Texture* source, RHI_Texture* destination, const bool blit_mips);
        void copy(RHI_Texture* source, RHI_SwapChain* destination);

        // viewport
        void set_viewport(const RHI_Viewport& viewport) const;
        
        // scissor
        void set_scissor_rectangle(const math::Rectangle& scissor_rectangle) const;

        // cull mode
        void set_cull_mode(const RHI_CullMode cull_mode);
        
        // buffers
        void set_buffer_vertex(const RHI_Buffer* vertex, RHI_Buffer* instance = nullptr);
        void set_buffer_index(const RHI_Buffer* buffer);
        void set_buffer(const uint32_t slot, RHI_Buffer* buffer);
        void set_buffer(const char* name, RHI_Buffer* buffer);

        // constant buffer
        void set_constant_buffer(const uint32_t slot, RHI_Buffer* constant_buffer);
        void set_constant_buffer(const char* name, RHI_Buffer* constant_buffer);

        // push constant buffer
        void push_constants(const uint32_t offset, const uint32_t size, const void* data);
        template<typename T>
        void push_constants(const T& data) { push_constants(0, sizeof(T), &data); }

        // texture
        void set_texture(const uint32_t slot, RHI_Texture* texture, const uint32_t mip_index = rhi_all_mips, uint32_t mip_range = 0, const bool uav = false, const uint32_t array_layer = rhi_all_mips);
        void set_texture(const char* name, RHI_Texture* texture, const uint32_t mip_index = rhi_all_mips, uint32_t mip_range = 0, const uint32_t array_layer = rhi_all_mips);

        // acceleration structure
        void set_acceleration_structure(const uint32_t slot, RHI_AccelerationStructure* tlas);
        void set_acceleration_structure(const char* name, RHI_AccelerationStructure* tlas);

        // markers
        void begin_marker(const char* name);
        void end_marker();

        // gpu breadcrumbs - writes a uint32 value into a slot of the breadcrumb buffer on the gpu timeline
        void write_gpu_breadcrumb(RHI_Buffer* buffer, uint32_t slot, uint32_t value);

        // timeblocks (cpu and gpu time measurement as well as gpu markers)
        void begin_timeblock(const char* name, const bool gpu_marker = true, const bool gpu_timing = true);
        void end_timeblock();

        // buffer
        void update_buffer(RHI_Buffer* buffer, const uint64_t offset, const uint64_t size, const void* data, const bool use_mapped_memory = true);

        // misc
        void render_pass_end();
        void restore_after_external_pass();
        void copy_texture_to_buffer(RHI_Texture* source, RHI_Buffer* destination);
        void copy_buffer(RHI_Buffer* source, uint64_t source_offset, RHI_Buffer* destination, uint64_t destination_offset, uint64_t size);

    public:
        // bound list, Class::Method, no instance pointer
        static bool IsPipelineReady();
        // the one scope, nestable, it times the work (cpu, and gpu when gpu_timing is set), labels it for debuggers
        // and gives it clean state: begin and end both drop the pending pipeline, bindings, dynamic state and push constants
        static void BeginPass(const char* name, const bool gpu_timing = true);
        static void EndPass();
        static void SetPassName(const char* name);
        static void SetShader(RHI_Shader* shader, const char* name = nullptr);
        static void SetShaders(RHI_Shader* shader_a, RHI_Shader* shader_b = nullptr, RHI_Shader* shader_c = nullptr, RHI_Shader* shader_d = nullptr);
        static void SetColorTarget(RHI_Texture* texture, const Color& clear_color = rhi_color_load);
        static void SetColorTargets(
            RHI_Texture* t0,
            RHI_Texture* t1 = nullptr,
            RHI_Texture* t2 = nullptr,
            RHI_Texture* t3 = nullptr,
            RHI_Texture* t4 = nullptr,
            RHI_Texture* t5 = nullptr,
            RHI_Texture* t6 = nullptr,
            RHI_Texture* t7 = nullptr
        );
        static void SetDepthTarget(RHI_Texture* texture, const float clear_depth = rhi_depth_load);
        static void SetSwapChain(RHI_SwapChain* swapchain, const Color& clear_color = rhi_color_load);
        static void SetBlend(RHI_BlendMode mode);
        static void SetRasterizer(RHI_RasterizerMode mode);
        static void SetDepth(RHI_DepthMode mode);
        static void SetPrimitiveTopology(RHI_PrimitiveTopology topology);
        static void SetClearColor(const Color& color);
        static void SetClearColor(uint32_t index, const Color& color);
        static void SetClearDepth(float depth);
        static void SetVrsTexture(RHI_Texture* texture);
        static void SetResolutionScale(bool enabled);
        static void SetMultiview(bool enabled);
        static void SetArrayIndex(uint32_t index);
        static void SetUseStandardResources(bool enabled);
        static void ClearTexture(
            RHI_Texture* texture,
            const Color& clear_color = rhi_color_load,
            const float clear_depth = rhi_depth_load,
            const uint32_t clear_stencil = rhi_stencil_load
        );
        static void Draw(const uint32_t vertex_count, const uint32_t vertex_start_index = 0);
        static void DrawIndexed(const uint32_t index_count, const uint32_t index_offset = 0, const uint32_t vertex_offset = 0, const uint32_t instance_index = 0, const uint32_t instance_count = 1);
        static void DrawIndexedIndirect(RHI_Buffer* args_buffer, const uint32_t args_offset, const uint32_t draw_count = 1);
        static void DrawIndirect(RHI_Buffer* args_buffer, const uint32_t args_offset);
        static void DrawMeshTasksIndirect(RHI_Buffer* args_buffer, const uint32_t args_offset = 0);
        static void Dispatch(uint32_t x, uint32_t y, uint32_t z = 1);
        static void Dispatch(RHI_Texture* texture, float resolution_scale = 1.0f);
        static void DispatchIndirect(RHI_Buffer* args_buffer, const uint32_t args_offset = 0);
        static void TraceRays(const uint32_t width, const uint32_t height);
        // D3D12 builds a format-specific blit pipeline asynchronously. Readbacks
        // must not consume the untouched destination while it is compiling.
#if defined(API_GRAPHICS_D3D12)
        static bool PrepareColorBlit(RHI_Format format);
#else
        static bool PrepareColorBlit(RHI_Format) { return true; }
#endif
        static void Blit(RHI_Texture* source, RHI_Texture* destination, const bool blit_mips, const float source_scaling = 1.0f);
        static void Blit(RHI_Texture* source, RHI_SwapChain* destination);
        static void BlitToArrayLayer(RHI_Texture* source, RHI_Texture* destination, uint32_t dst_layer);
        static void BlitToXrSwapchain(RHI_Texture* source);
        static void PrepareForPresent(RHI_SwapChain* swapchain);
        static void PrepareTextureForUpload(RHI_Texture* texture);
        static void PrepareTexturesForSampling(const std::array<RHI_Texture*, rhi_max_array_size>* textures);
        static void PrepareTexturesForSampling(const std::vector<std::shared_ptr<RHI_Texture>>& textures);
        static void PrepareTextureForCompute(RHI_Texture* texture);
        static void PrepareBufferForCompute(RHI_Buffer* buffer);
        static void PrepareBufferForReadback(RHI_Buffer* buffer);
        static void PrepareBufferForGraphics(RHI_Buffer* buffer);
        static void Copy(RHI_Texture* source, RHI_Texture* destination, const bool blit_mips);
        static void Copy(RHI_Texture* source, RHI_SwapChain* destination);
        static void SetViewport(const RHI_Viewport& viewport);
        static void SetScissorRectangle(const math::Rectangle& scissor_rectangle);
        static void SetCullMode(const RHI_CullMode cull_mode);
        static void SetBufferVertex(const RHI_Buffer* vertex, RHI_Buffer* instance = nullptr);
        static void SetBufferIndex(const RHI_Buffer* buffer);
        static void SetBuffer(const uint32_t slot, RHI_Buffer* buffer);
        static void SetBuffer(const char* name, RHI_Buffer* buffer);
        static void SetConstantBuffer(const uint32_t slot, RHI_Buffer* constant_buffer);
        static void SetConstantBuffer(const char* name, RHI_Buffer* constant_buffer);
        static void PushConstants(const uint32_t offset, const uint32_t size, const void* data);
        template<typename T>
        static void PushConstants(const T& data)
        {
            PushConstants(0, sizeof(T), &data);
        }
        static void SetTexture(const uint32_t slot, RHI_Texture* texture, const uint32_t mip_index = rhi_all_mips, uint32_t mip_range = 0, const bool uav = false, const uint32_t array_layer = rhi_all_mips);
        static void SetTexture(const char* name, RHI_Texture* texture, const uint32_t mip_index = rhi_all_mips, uint32_t mip_range = 0, const uint32_t array_layer = rhi_all_mips);
        static void SetAccelerationStructure(const uint32_t slot, RHI_AccelerationStructure* tlas);
        static void SetAccelerationStructure(const char* name, RHI_AccelerationStructure* tlas);
        static void BeginMarker(const char* name);
        static void EndMarker();
        static void WriteGpuBreadcrumb(RHI_Buffer* buffer, uint32_t slot, uint32_t value);
        static void UpdateBuffer(RHI_Buffer* buffer, const uint64_t offset, const uint64_t size, const void* data, const bool use_mapped_memory = true);
        // Sorted, disjoint byte ranges in one device-local buffer.
        struct BufferUpdate
        {
            uint64_t offset;
            uint64_t size;
            const void* data;
        };
        [[nodiscard]] static bool UpdateBufferRegions(RHI_Buffer* buffer, const BufferUpdate* regions, uint32_t count);
        // Pose evaluation completes before the frame list is available. Write
        // its ranges directly into an upload allocation, then record them in
        // normal geometry order after the previous pose has been preserved.
        // It stays unmapped when the backend has no such path, use UpdateBufferRegions then.
        struct BufferUpload
        {
            explicit BufferUpload(uint64_t bytes);
            ~BufferUpload();
            BufferUpload(const BufferUpload&) = delete;
            BufferUpload& operator=(const BufferUpload&) = delete;
            void* mapped = nullptr;
            void* resource = nullptr;
            bool submitted = false;
            uint64_t size;
        };
        static void UploadBufferRegions(RHI_Buffer* buffer, const BufferUpdate* regions, uint32_t count, BufferUpload& upload, uint64_t start);
        static void RenderPassEnd();
        static void RestoreAfterExternalPass();
        static void CopyTextureToBuffer(RHI_Texture* source, RHI_Buffer* destination);

        // copies size bytes with automatic transfer barriers (and immediate execution if not recording)
        static void CopyBuffer(RHI_Buffer* source, RHI_Buffer* destination, uint64_t size);
        static void CopyBufferRegion(RHI_Buffer* source, uint64_t source_offset, RHI_Buffer* destination, uint64_t destination_offset, uint64_t size);

    private:
#if defined(API_GRAPHICS_D3D12)
        bool update_buffer_regions(RHI_Buffer* buffer, const BufferUpdate* regions, uint32_t count);
        void copy_buffer_regions(RHI_Buffer* buffer, const BufferUpdate* regions, uint32_t count, void* source, uint64_t src_offset);
#endif
#if defined(API_GRAPHICS_METAL)
        bool begin_metal_pass(void* queue);
#endif
        friend class RHI_Texture;
        friend class RHI_VendorTechnology;
        friend class RHI_FrameGeneration;
        friend class RHI_Device;
        friend class RHI_Buffer;
        friend class RHI_AccelerationStructure;

        // include_pixel_stage widens the d3d12 state to pixel and non pixel, nri barriers on a direct list expect both
        void EnsureComputeShaderResource(RHI_Texture* texture, bool include_pixel_stage = false);
        void AdoptComputeShaderResource(RHI_Texture* texture, bool include_pixel_stage = false);
        void AdoptUnorderedAccess(RHI_Texture* texture);
        void PrepareTextureForSampling(RHI_Texture* texture);
        static void RemoveLayout(void* image);
        static RHI_Image_Layout GetImageLayout(void* image, uint32_t mip_index);
        void InsertBarrier(const RHI_Barrier& barrier);
        void FlushBarriers();
        void InsertBarrier(RHI_Texture* texture, RHI_Image_Layout layout, uint32_t mip = rhi_all_mips, uint32_t mip_range = 0);
        void InsertBarrier(RHI_Buffer* buffer);
        void InsertBarrier(void* image, RHI_Format format, uint32_t mip_index, uint32_t mip_range, uint32_t array_length, RHI_Image_Layout layout);
        void PreDraw();
        void PrepareDispatch();
        void PreparePipelineState(RHI_PipelineState& pso);
        void TryBindPendingPipeline();
        bool IsPendingPipelineReady() const;
        bool IsPipelineBound() const { return m_pipeline && !m_pipeline_state_dirty; }
        void CommitPendingClear();
        void ResetPassState();
        void Bind(const RHI_Pass_Binding& binding);
        void ApplyBinding(const RHI_Pass_Binding& binding);
        void RenderPassBegin();
        void TrackTextureUsage(uint32_t slot, RHI_Texture* texture, uint32_t mip_index, uint32_t mip_range, uint32_t array_layer, bool uav);
        void TrackBufferUsage(uint32_t slot, RHI_Buffer* buffer, RHI_Resource_Access access);
        void TrackBufferRead(uint32_t slot, RHI_Buffer* buffer, RHI_Resource_Usage usage);
        void TrackExternalTextureUsage(RHI_Texture* texture, RHI_Resource_Access access, RHI_Image_Layout layout, RHI_Barrier_Scope scope, RHI_Resource_Usage usage = RHI_Resource_Usage::Shader);
        void PrepareForExternalAccess(RHI_Texture* texture, RHI_Resource_Access access, RHI_Image_Layout layout = RHI_Image_Layout::General, RHI_Barrier_Scope scope = RHI_Barrier_Scope::Compute);
        void PrepareForExternalRead(RHI_Texture* texture, RHI_Image_Layout layout = RHI_Image_Layout::General, RHI_Barrier_Scope scope = RHI_Barrier_Scope::Compute);
        void PrepareForExternalWrite(RHI_Texture* texture, RHI_Image_Layout layout = RHI_Image_Layout::General, RHI_Barrier_Scope scope = RHI_Barrier_Scope::Compute);
        void SynchronizeRenderTargets();
        void SynchronizeResources(bool include_bindings = true);
        void ValidateBindings();
        void ResetTrackedBindings();
        void ResetTrackedResources();
        void ReleasePendingWork();
        static void SetPendingUpload(RHI_Work work);
        void MarkTrackedResourcesSynced();
        void CommitTrackedResources();
        RHI_Image_Layout GetTrackedTextureLayout(RHI_Texture* texture, uint32_t mip_index);
        void SetTrackedTextureLayout(RHI_Texture* texture, uint32_t mip_index, uint32_t mip_range, RHI_Image_Layout layout);
        RHI_Image_Layout GetTrackedImageLayout(void* image, uint32_t mip_index);
        void SetTrackedImageLayout(void* image, uint32_t mip_index, uint32_t mip_range, RHI_Image_Layout layout);
        bool IsTextureBindingUsed(uint32_t slot, bool storage) const;
        void UpdateBindingMasks() const;
        RHI_Resource_Access GetBufferAccess(uint32_t slot) const;
        RHI_Barrier_Scope GetResourceScope() const;

        // sync
        std::shared_ptr<RHI_SyncPrimitive> m_rendering_complete_semaphore_timeline;
        uint64_t m_last_timeline_signal_value = 0;
        uint64_t m_submission_order = 0;

        // misc
        uint64_t m_buffer_id_vertex                          = 0;
        uint64_t m_buffer_id_instance                        = 0;
        uint64_t m_buffer_id_index                           = 0;
        std::shared_ptr<RHI_TimestampSample> m_timestamp_sample;
        std::vector<void*> m_upload_buffers;
        RHI_CommandList* m_previous_binding = nullptr;
        uint32_t m_timestamp_index                           = 0;

        uint32_t write_timestamp(bool begin);
        uint32_t reserve_timestamp(bool begin, uint32_t query_count = 1);
        RHI_Pipeline* m_pipeline                             = nullptr;
#if defined(API_GRAPHICS_VULKAN)
        RHI_DescriptorSetLayout* m_descriptor_layout_current = nullptr;
        std::unordered_map<uint64_t, std::unique_ptr<RHI_DescriptorSetLayout>> m_descriptor_layouts_local;
        struct LocalPipelineEntry
        {
            RHI_Pipeline* pipeline            = nullptr;
            RHI_DescriptorSetLayout* layout   = nullptr;
        };
        std::unordered_map<uint64_t, LocalPipelineEntry> m_pipeline_cache_local;
        uint64_t m_pipeline_cache_generation                 = 0;
#endif
        std::atomic<RHI_CommandListState> m_state            = RHI_CommandListState::Idle;
        RHI_CullMode m_cull_mode                             = RHI_CullMode::Back;
        mutable float m_scissor_x                            = 0.0f;
        mutable float m_scissor_y                            = 0.0f;
        mutable float m_scissor_width                        = 0.0f;
        mutable float m_scissor_height                       = 0.0f;
        mutable bool m_scissor_valid                         = false;
        mutable float m_viewport_x                           = 0.0f;
        mutable float m_viewport_y                           = 0.0f;
        mutable float m_viewport_width                       = 0.0f;
        mutable float m_viewport_height                      = 0.0f;
        mutable float m_viewport_depth_min                   = 0.0f;
        mutable float m_viewport_depth_max                   = 0.0f;
        mutable bool m_viewport_valid                        = false;
        mutable bool m_vrs_enabled                           = false;
        mutable bool m_vrs_valid                             = false;
        bool m_render_pass_active                            = false;
        bool m_render_pass_pending                           = false;
        // compute cull writes then mesh draws read, one barrier per dirty window is enough
        bool m_mesh_cull_barrier_satisfied                   = false;
        std::stack<const char*> m_active_timeblocks;
        std::stack<bool> m_timeblock_gpu_timing;
        std::stack<const char*> m_debug_label_stack;
        std::stack<int32_t> m_breadcrumb_gpu_slots;
#if defined(API_GRAPHICS_VULKAN)
        bool m_bind_dynamic = false;
        void* m_bindless_pipeline_layout = nullptr;
        uint8_t m_bindless_pipeline_type = static_cast<uint8_t>(-1);
        void* m_dynamic_descriptor_set = nullptr;
        void* m_dynamic_pipeline_layout = nullptr;
        uint8_t m_dynamic_pipeline_type = static_cast<uint8_t>(-1);
        std::array<uint32_t, rhi_max_dynamic_offsets> m_dynamic_offsets = {};
        uint32_t m_dynamic_offset_count = 0;
#endif
        bool m_pipeline_state_dirty = false;
        bool m_resources_dirty = true;
        bool m_resources_have_write_bindings = false;
        bool m_force_memory_sync = true;
        bool m_pass_boundary = true;
        bool m_immediate_memory_sync = false;
        uint32_t m_push_constant_size = 0;
        bool m_constant_buffer_bound = false;
        mutable uint64_t m_texture_bindings_hash = 0;
        mutable std::bitset<rhi_max_resource_slots> m_texture_bindings_srv;
        mutable std::bitset<rhi_max_resource_slots> m_texture_bindings_uav;
        mutable std::bitset<rhi_max_resource_slots> m_buffer_bindings_srv;
        mutable std::bitset<rhi_max_resource_slots> m_buffer_bindings_uav;
        mutable uint32_t m_max_srv_slots = rhi_max_resource_slots;
        mutable uint32_t m_max_uav_slots = rhi_max_resource_slots;
        bool m_batch_barrier_flush = false;
        bool m_flushing_barriers = false;
        RHI_PipelineState m_pso;
        RHI_PipelineState m_pso_pending;

        // pass state, recorded by the setters and applied once the pending pipeline is bound
        std::vector<RHI_Pass_Binding> m_pass_bindings;
        bool m_binding_replay                 = false;
        bool m_pending_viewport_set           = false;
        RHI_Viewport m_pending_viewport;
        bool m_pending_scissor_set            = false;
        std::array<float, 4> m_pending_scissor = {};
        RHI_CullMode m_pending_cull_mode      = RHI_CullMode::Max;
        std::array<uint8_t, 256> m_pending_push_constants = {};
        uint32_t m_pending_push_offset        = 0;
        uint32_t m_pending_push_size          = 0;
        std::vector<PendingBarrierInfo> m_pending_barriers;
        RHI_Queue* m_queue = nullptr;
        bool m_load_depth_render_target = false;
        std::array<bool, rhi_max_render_target_count> m_load_color_render_targets = { false };
        static constexpr uint32_t m_max_tracked_resource_slots = rhi_max_resource_slots;
        static_assert(m_max_tracked_resource_slots <= 128);
        std::array<RHI_Tracked_Texture_Binding, m_max_tracked_resource_slots> m_tracked_textures_srv;
        std::array<RHI_Tracked_Texture_Binding, m_max_tracked_resource_slots> m_tracked_textures_uav;
        std::array<RHI_Tracked_Texture_Binding, rhi_max_render_target_count + 2> m_tracked_attachments;
        std::array<RHI_Tracked_Buffer_Binding, m_max_tracked_resource_slots> m_tracked_buffers;
        std::array<RHI_Tracked_Buffer_Binding, 5> m_tracked_buffers_read;
#if defined(API_GRAPHICS_METAL) && defined(DEBUG)
        std::array<bool, m_max_tracked_resource_slots> m_tracked_acceleration_structures = {};
#endif
        std::array<uint64_t, 2> m_tracked_srv_mask = {};
        std::array<uint64_t, 2> m_tracked_uav_mask = {};
        std::array<uint64_t, 2> m_tracked_buf_mask = {};
        struct TrackedTextureCurrent
        {
            RHI_Texture* texture = nullptr;
            std::array<RHI_Tracked_Usage, rhi_max_mip_count> usages = {};
        };
        struct TrackedBufferCurrent
        {
            RHI_Buffer* buffer = nullptr;
            RHI_Tracked_Usage usage = {};
        };
        // the tracking maps are cleared on every recording, the pool keeps their freed nodes for reuse instead of returning them to the heap
        // it is single threaded like the recording itself and must be declared before the maps that use it
        std::pmr::unsynchronized_pool_resource m_tracking_pool;
        std::pmr::unordered_map<uint64_t, std::array<RHI_Tracked_Usage, rhi_max_mip_count>> m_tracked_texture_history { &m_tracking_pool };
        std::pmr::unordered_map<uint64_t, RHI_Tracked_Usage> m_tracked_buffer_history                                { &m_tracking_pool };
        std::vector<TrackedTextureCurrent> m_current_texture_usage;
        std::vector<TrackedBufferCurrent> m_current_buffer_usage;
        std::pmr::unordered_map<RHI_Texture*, std::array<RHI_Image_Layout, rhi_max_mip_count>> m_tracked_texture_layouts { &m_tracking_pool };
        std::pmr::unordered_map<void*, std::array<RHI_Image_Layout, rhi_max_mip_count>> m_tracked_image_layouts      { &m_tracking_pool };

        // one sbt per pipeline (keyed by pipeline handle) so it's created once and reused
        std::unordered_map<void*, std::unique_ptr<RHI_Buffer>> m_shader_binding_tables;

        // rhi resources
        void* m_rhi_resource                       = nullptr;
        void* m_rhi_state                          = nullptr;
        void* m_rhi_cmd_pool_resource              = nullptr;
        void* m_rhi_query_pool_timestamps          = nullptr;
        void* m_rhi_fence                          = nullptr;
        void* m_rhi_fence_event                    = nullptr;
        uint64_t m_rhi_fence_value                 = 0;
    };
}
