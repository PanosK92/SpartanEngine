/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =====================
#include "pch.h"
#include "../RHI_Implementation.h"
#include "../RHI_Queue.h"
#include "../RHI_Device.h"
#include "../RHI_CommandList.h"
#include "../RHI_SyncPrimitive.h"
#include "../RHI_SwapChain.h"
#include "../../profiling/Profiler.h"
#include "D3D12_Internal.h"
//================================

//= NAMESPACES =====
using namespace std;
//==================

// forward declaration from d3d12_device.cpp
namespace spartan::d3d12_descriptors
{
    ID3D12CommandAllocator* GetGraphicsAllocator();
    ID3D12Fence* GetQueueFence(RHI_Queue_Type type);
    uint64_t& GetQueueFenceValue(RHI_Queue_Type type);
}

namespace spartan
{
    namespace
    {
        array<mutex, static_cast<uint32_t>(RHI_Queue_Type::Max)> mutexes;

        mutex& get_mutex(RHI_Queue* queue)
        {
            return mutexes[static_cast<uint32_t>(queue->GetType())];
        }

        uint32_t command_list_count(
            const RHI_Queue_Type type
        )
        {
            // a frame submits up to ~8 graphics and ~5 compute lists, the rings must cover every frame
            // the renderer keeps in flight, or recording stalls on a list long before the frame slot wait
            if (type == RHI_Queue_Type::Graphics)
            {
                return 32;
            }

            if (type == RHI_Queue_Type::Compute)
            {
                return 24;
            }

            return 4;
        }

        const char* wait_name(const RHI_Queue_Type type)
        {
            switch (type)
            {
                case RHI_Queue_Type::Graphics:
                    return "cmd_wait_graphics";
                case RHI_Queue_Type::Compute:
                    return "cmd_wait_compute";
                case RHI_Queue_Type::Copy:
                    return "cmd_wait_copy";
                case RHI_Queue_Type::Present:
                    return "cmd_wait_present";
                default:
                    return "cmd_wait";
            }
        }

        const char* submit_name(const RHI_Queue_Type type)
        {
            switch (type)
            {
                case RHI_Queue_Type::Graphics:
                    return "queue_submit_graphics";
                case RHI_Queue_Type::Compute:
                    return "queue_submit_compute";
                case RHI_Queue_Type::Copy:
                    return "queue_submit_copy";
                case RHI_Queue_Type::Present:
                    return "queue_submit_present";
                default:
                    return "queue_submit";
            }
        }
    }

    RHI_Queue::RHI_Queue(const RHI_Queue_Type queue_type, const char* name)
    {
        m_object_name = name;
        m_type        = queue_type;

        // get the d3d12 command queue
        m_rhi_resource = RHI_Device::GetQueueRhiResource(queue_type);

        // create command allocator for this queue
        D3D12_COMMAND_LIST_TYPE cmd_list_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (queue_type == RHI_Queue_Type::Compute)
        {
            cmd_list_type = d3d12_caps::GetComputeQueueListType();
        }
        else if (queue_type == RHI_Queue_Type::Copy)
        {
            cmd_list_type = D3D12_COMMAND_LIST_TYPE_COPY;
        }

        // create command lists for this queue
        m_cmd_lists.resize(
            command_list_count(queue_type)
        );
        m_index = static_cast<uint32_t>(
            m_cmd_lists.size() - 1
        );
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cmd_lists.size()); i++)
        {
            // each command list needs its own allocator
            ID3D12CommandAllocator* allocator = nullptr;
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateCommandAllocator(
                cmd_list_type, IID_PPV_ARGS(&allocator))),
                "Failed to create command allocator for command list");

            m_cmd_lists[i] = make_shared<RHI_CommandList>(this, allocator, (string("cmd_list_") + to_string(i)).c_str());
        }
    }

    RHI_Queue::~RHI_Queue()
    {
        Wait();

        // command lists will clean up their own resources
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cmd_lists.size()); i++)
        {
            m_cmd_lists[i] = nullptr;
        }
    }

    RHI_CommandList* RHI_Queue::NextCommandList()
    {
        const uint32_t count =
            static_cast<uint32_t>(m_cmd_lists.size());
        const uint32_t first_index =
            (
                m_index.load() +
                1
            ) %
            count;
        uint32_t submitted_index = count;

        for (uint32_t offset = 0; offset < count; offset++)
        {
            const uint32_t index =
                (
                    first_index +
                    offset
                ) %
                count;
            auto& cmd_list = m_cmd_lists[index];

            if (
                cmd_list->GetState() ==
                RHI_CommandListState::Idle
            )
            {
                m_index = index;
                return cmd_list.get();
            }

            if (
                cmd_list->GetState() ==
                RHI_CommandListState::Submitted
            )
            {
                if (cmd_list->IsExecutionComplete())
                {
                    cmd_list->WaitForExecution();
                    m_index = index;
                    return cmd_list.get();
                }

                // Lists are reserved before they are submitted (Compute B, for
                // example, is reserved before fog). Ring order is not GPU order.
                if (submitted_index == count || cmd_list->GetSubmissionOrder() < m_cmd_lists[submitted_index]->GetSubmissionOrder())
                {
                    submitted_index = index;
                }
            }
        }

        uint32_t index =
            submitted_index != count
                ? submitted_index
                : first_index;
        auto& cmd_list = m_cmd_lists[index];
        if (
            cmd_list->GetState() ==
            RHI_CommandListState::Recording
        )
        {
            cmd_list->Submit(nullptr, false);
        }

        if (
            cmd_list->GetState() ==
            RHI_CommandListState::Submitted
        )
        {
            ScopedTimeBlock time_block(
                wait_name(m_type)
            );
            cmd_list->WaitForExecution();
        }

        SP_ASSERT(cmd_list->GetState() == RHI_CommandListState::Idle);

        m_index = index;
        return cmd_list.get();
    }

    void RHI_Queue::Wait(const bool flush)
    {
        ScopedTimeBlock time_block(
            "queue_wait_idle"
        );

        // ensure that any submitted command lists have completed execution
        for (auto& cmd_list : m_cmd_lists)
        {
            bool got_flushed = false;
            if (cmd_list && cmd_list->GetState() == RHI_CommandListState::Recording && flush)
            {
                cmd_list->Submit(nullptr, false);
                got_flushed = true;
            }

            if (cmd_list && cmd_list->GetState() == RHI_CommandListState::Submitted)
            {
                cmd_list->WaitForExecution();
            }

            // if we flushed, start recording again
            if (got_flushed && cmd_list)
            { 
                cmd_list->Begin();
            }
        }

        // wait for the queue itself
        lock_guard<mutex> lock(get_mutex(this));
        
        ID3D12CommandQueue* d3d12_queue = static_cast<ID3D12CommandQueue*>(m_rhi_resource);
        if (d3d12_queue)
        {
            ID3D12Fence* fence =
                d3d12_descriptors::GetQueueFence(m_type);
            uint64_t& fence_value =
                d3d12_descriptors::GetQueueFenceValue(m_type);
            HANDLE fence_event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
            SP_ASSERT(fence_event);

            const uint64_t current_fence_value =
                fence_value;
            SP_ASSERT(SUCCEEDED(d3d12_queue->Signal(fence, current_fence_value)));
            fence_value++;

            if (fence->GetCompletedValue() < current_fence_value)
            {
                SP_ASSERT(SUCCEEDED(fence->SetEventOnCompletion(current_fence_value, fence_event)));
                WaitForSingleObject(fence_event, INFINITE);
            }
            CloseHandle(fence_event);
        }
    }

    // Uploads execute on graphics. Only other queues need to consult the
    // shared upload tracker, and only while the upload is still in flight.
    static void wait_for_pending_upload(ID3D12CommandQueue* queue, RHI_Queue_Type type, RHI_SubmissionSync* sync = nullptr)
    {
        if (type == RHI_Queue_Type::Graphics)
            return;

        const RHI_Work upload = RHI_CommandList::GetPendingUpload();
        if (upload.timeline && !upload.timeline->IsSignaled(upload.value))
        {
            queue->Wait(static_cast<ID3D12Fence*>(upload.timeline->GetRhiResource()), upload.value);
            if (sync)
            {
                auto& point = sync->waits[upload.timeline->GetObjectId() == sync->waits[0].id ? 0 : 2];
                point = { upload.timeline->GetObjectId(), max(point.value, upload.value) };
            }
        }
    }

    uint64_t RHI_Queue::Submit(
        void* cmd_buffer, const uint32_t wait_flags,
        RHI_SyncPrimitive* semaphore_wait, RHI_SyncPrimitive* semaphore_signal, RHI_SyncPrimitive* semaphore_timeline_signal,
        RHI_SyncPrimitive* semaphore_timeline_wait, uint64_t timeline_wait_value, uint64_t* submission_order, RHI_SubmissionSync* sync
    )
    {
        ScopedTimeBlock time_block(
            submit_name(m_type)
        );
        lock_guard<mutex> lock(get_mutex(this));
        uint64_t timeline_signal_value = 0;

        ID3D12CommandQueue* d3d12_queue = static_cast<ID3D12CommandQueue*>(m_rhi_resource);
        ID3D12GraphicsCommandList* d3d12_cmd_list = static_cast<ID3D12GraphicsCommandList*>(cmd_buffer);
        if (!d3d12_queue || !d3d12_cmd_list)
        {
            return timeline_signal_value;
        }

        if (sync)
            sync->submitted_ms = RHI_Device::GetCpuTimestampMs();

        // gpu-side wait, queue->Wait blocks the queue until the fence reaches value, mirrors vulkan binary/timeline waits
        if (semaphore_wait && semaphore_wait->GetRhiResource())
        {
            const uint64_t value = semaphore_wait->GetValue();
            d3d12_queue->Wait(static_cast<ID3D12Fence*>(semaphore_wait->GetRhiResource()), value);
            if (sync && value)
                sync->waits[1] = { semaphore_wait->GetObjectId(), value };
        }
        if (semaphore_timeline_wait && semaphore_timeline_wait->GetRhiResource() && timeline_wait_value > 0)
        {
            d3d12_queue->Wait(static_cast<ID3D12Fence*>(semaphore_timeline_wait->GetRhiResource()), timeline_wait_value);
            if (sync)
                sync->waits[0] = { semaphore_timeline_wait->GetObjectId(), timeline_wait_value };
        }

        wait_for_pending_upload(d3d12_queue, m_type, sync);

        ID3D12CommandList* cmd_lists[] = { d3d12_cmd_list };
        d3d12_queue->ExecuteCommandLists(1, cmd_lists);

        // gpu-side signal so downstream submits / presents can chain
        if (semaphore_signal && semaphore_signal->GetRhiResource())
        {
            uint64_t next_value = semaphore_signal->GetNextSignalValue();
            SP_ASSERT(d3d12_utility::error::check(d3d12_queue->Signal(static_cast<ID3D12Fence*>(semaphore_signal->GetRhiResource()), next_value)));
            if (sync)
                sync->signals[1] = { semaphore_signal->GetObjectId(), next_value };
        }
        if (semaphore_timeline_signal && semaphore_timeline_signal->GetRhiResource())
        {
            timeline_signal_value = semaphore_timeline_signal->GetValue();
            SP_ASSERT(d3d12_utility::error::check(d3d12_queue->Signal(static_cast<ID3D12Fence*>(semaphore_timeline_signal->GetRhiResource()), timeline_signal_value)));
            if (sync)
                sync->signals[0] = { semaphore_timeline_signal->GetObjectId(), timeline_signal_value };
        }

        if (submission_order) *submission_order = ++m_submission_order;
        if (sync)
            sync->order = m_submission_order;
        return timeline_signal_value;
    }

    bool RHI_Queue::Present(void* swapchain, const uint32_t image_index, RHI_SyncPrimitive* semaphore_wait)
    {
        ScopedTimeBlock time_block(
            "queue_present"
        );

        // d3d12 has no per-image-index Present, the swapchain owns its own back-buffer rotation
        // we still respect the wait semaphore by issuing a queue->Wait before the present chain advances
        ID3D12CommandQueue* d3d12_queue = static_cast<ID3D12CommandQueue*>(m_rhi_resource);
        if (semaphore_wait && semaphore_wait->GetRhiResource() && d3d12_queue)
        {
            d3d12_queue->Wait(static_cast<ID3D12Fence*>(semaphore_wait->GetRhiResource()), semaphore_wait->GetValue());
        }

        // the swapchain implementation calls IDXGISwapChain3::Present from RHI_SwapChain::Present, so just pass through
        return true;
    }

    namespace d3d12_queue
    {
        void ExecuteCommandListsBatch(
            RHI_Queue* queue,
            ID3D12CommandList* const* cmd_lists,
            uint32_t count,
            RHI_SyncPrimitive* wait_timeline,
            uint64_t wait_value,
            ID3D12Fence* signal_fence,
            uint64_t signal_value
        )
        {
            if (!queue || !cmd_lists || count == 0)
            {
                return;
            }

            lock_guard<mutex> lock(get_mutex(queue));
            ID3D12CommandQueue* d3d12_queue = static_cast<ID3D12CommandQueue*>(RHI_Device::GetQueueRhiResource(queue->GetType()));
            if (!d3d12_queue)
            {
                return;
            }

            if (wait_timeline && wait_timeline->GetRhiResource() && wait_value > 0)
            {
                d3d12_queue->Wait(static_cast<ID3D12Fence*>(wait_timeline->GetRhiResource()), wait_value);
            }

            wait_for_pending_upload(d3d12_queue, queue->GetType());

            d3d12_queue->ExecuteCommandLists(count, cmd_lists);

            if (signal_fence && signal_value > 0)
            {
                d3d12_queue->Signal(signal_fence, signal_value);
            }
        }
    }
}
