/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =======================
#include "pch.h"
#include "../RHI_Implementation.h"
#include "../RHI_Device.h"
#include "../RHI_Queue.h"
#include "../RHI_SyncPrimitive.h"
#include "../RHI_VendorTechnology.h"
#include "../../error_handling/Breadcrumbs.h"
#include "../../profiling/Profiler.h"
//==================================

//= NAMESPACES =====
using namespace std;
//==================

// forward declarations from vulkan_framegeneration.cpp
namespace spartan::frame_generation_vk
{
    bool owns(void* swapchain);
    VkResult queue_present(VkQueue queue, const VkPresentInfoKHR* present_info);
}

namespace spartan
{
    namespace
    {
        array<mutex, static_cast<uint32_t>(RHI_Queue_Type::Max)> mutexes;

        mutex& get_mutex(RHI_Queue* queue)
        {
            RHI_Queue_Type type = queue->GetType();
            if (type == RHI_Queue_Type::Present && RHI_Device::GetQueueRhiResource(RHI_Queue_Type::Present) == RHI_Device::GetQueueRhiResource(RHI_Queue_Type::Graphics))
            {
                type = RHI_Queue_Type::Graphics;
            }
            return mutexes[static_cast<uint32_t>(type)];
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

    RHI_Queue::RHI_Queue(const RHI_Queue_Type queue_type, const char* name) : SpartanObject()
    {
        m_object_name = name;
        m_type        = queue_type;

        // command pool
        {
            VkCommandPoolCreateInfo cmd_pool_info = {};
            cmd_pool_info.sType                   = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            cmd_pool_info.queueFamilyIndex        = RHI_Device::GetQueueIndex(queue_type);
            cmd_pool_info.flags                   = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT |           // short-lived (reset or freed)
                                                    VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; // can be reset

            // create the first one
            VkCommandPool cmd_pool = nullptr;
            SP_ASSERT_VK(vkCreateCommandPool(RHI_Context::device, &cmd_pool_info, nullptr, &cmd_pool));
            RHI_Device::SetResourceName(cmd_pool, RHI_Resource_Type::CommandPool, m_object_name.c_str());
            m_rhi_resource = static_cast<void*>(cmd_pool);
        }

        // command lists
        m_cmd_lists.resize(
            command_list_count(queue_type)
        );
        m_index = static_cast<uint32_t>(
            m_cmd_lists.size() - 1
        );
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cmd_lists.size()); i++)
        {
            m_cmd_lists[i] = make_shared<RHI_CommandList>(this, m_rhi_resource, (("cmd_list_") + to_string(i)).c_str());
        }
    }

    RHI_Queue::~RHI_Queue()
    {
        Wait();

        for (uint32_t i = 0; i < static_cast<uint32_t>(m_cmd_lists.size()); i++)
        {
            VkCommandBuffer vk_cmd_buffer = reinterpret_cast<VkCommandBuffer>(m_cmd_lists[i]->GetRhiResource());
            vkFreeCommandBuffers(
                RHI_Context::device,
                static_cast<VkCommandPool>(m_rhi_resource),
                1,
                &vk_cmd_buffer
            );
        }

        vkDestroyCommandPool(RHI_Context::device, static_cast<VkCommandPool>(m_rhi_resource), nullptr);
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
            if (cmd_list->GetState() == RHI_CommandListState::Recording && flush)
            {
                cmd_list->Submit(0, false); // submit any pending work
                got_flushed = true;
            }

            if (cmd_list->GetState() == RHI_CommandListState::Submitted)
            {
                cmd_list->WaitForExecution(); // wait for submitted command lists to complete
            }

            // if we flushed, start recording again (so we don't interfere with external code that may be using it)
            if (got_flushed)
            { 
                cmd_list->Begin();
            }
        }

        // lock here, after the potential submit (above), to avoid a deadlock (shared mutex)
        lock_guard<mutex> lock(get_mutex(this));

        SP_ASSERT_VK(vkQueueWaitIdle(static_cast<VkQueue>(RHI_Device::GetQueueRhiResource(m_type))));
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
    
        if (sync)
            sync->submitted_ms = RHI_Device::GetCpuTimestampMs();

        // wait semaphore setup (binary + optional timeline)
        VkSemaphoreSubmitInfo semaphores_list_wait[3] = {};
        uint32_t wait_semaphore_count = 0;
        if (semaphore_wait)
        {
            semaphores_list_wait[wait_semaphore_count].sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
            semaphores_list_wait[wait_semaphore_count].semaphore = static_cast<VkSemaphore>(semaphore_wait->GetRhiResource());
            semaphores_list_wait[wait_semaphore_count].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
            semaphores_list_wait[wait_semaphore_count].value     = 0; // ignored for binary semaphores
            if (sync)
                sync->waits[1] = { semaphore_wait->GetObjectId(), semaphore_wait->GetValue() };
            wait_semaphore_count++;
        }
        if (semaphore_timeline_wait)
        {
            semaphores_list_wait[wait_semaphore_count].sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
            semaphores_list_wait[wait_semaphore_count].semaphore = static_cast<VkSemaphore>(semaphore_timeline_wait->GetRhiResource());
            semaphores_list_wait[wait_semaphore_count].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
            semaphores_list_wait[wait_semaphore_count].value     = timeline_wait_value;
            if (sync && timeline_wait_value)
                sync->waits[0] = { semaphore_timeline_wait->GetObjectId(), timeline_wait_value };
            wait_semaphore_count++;
        }
    
        // Keep copy visibility across queues without a CPU upload wait.
        const RHI_Work upload = RHI_CommandList::GetPendingUpload();
        if (m_type != RHI_Queue_Type::Graphics && upload.timeline)
        {
            if (upload.timeline.get() == semaphore_timeline_wait)
                semaphores_list_wait[wait_semaphore_count - 1].value = max(timeline_wait_value, upload.value);
            else
            {
                auto& wait = semaphores_list_wait[wait_semaphore_count++];
                wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
                wait.semaphore = static_cast<VkSemaphore>(upload.timeline->GetRhiResource());
                wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                wait.value = upload.value;
            }
            if (sync)
            {
                auto& point = sync->waits[upload.timeline.get() == semaphore_timeline_wait ? 0 : 2];
                point = { upload.timeline->GetObjectId(), max(point.value, upload.value) };
            }
        }

        // signal semaphores setup
        VkSemaphoreSubmitInfo semaphores_list_signal[2] = {};
        uint32_t signal_semaphore_count = 0;
        if (semaphore_signal)
        {
            semaphores_list_signal[signal_semaphore_count].sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
            semaphores_list_signal[signal_semaphore_count].semaphore = static_cast<VkSemaphore>(semaphore_signal->GetRhiResource());
            semaphores_list_signal[signal_semaphore_count].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
            semaphores_list_signal[signal_semaphore_count].value     = 0; // ignored for binary semaphores
            // Number reuses on the CPU only. Vulkan always receives zero for binary semaphores.
            const uint64_t generation = semaphore_signal->GetNextSignalValue();
            if (sync)
                sync->signals[1] = { semaphore_signal->GetObjectId(), generation };
            signal_semaphore_count++;
        }
        if (semaphore_timeline_signal)
        {
            semaphores_list_signal[signal_semaphore_count].sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
            semaphores_list_signal[signal_semaphore_count].semaphore = static_cast<VkSemaphore>(semaphore_timeline_signal->GetRhiResource());
            semaphores_list_signal[signal_semaphore_count].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
            timeline_signal_value = semaphore_timeline_signal->GetValue();
            semaphores_list_signal[signal_semaphore_count].value = timeline_signal_value;
            if (sync)
                sync->signals[0] = { semaphore_timeline_signal->GetObjectId(), timeline_signal_value };
            signal_semaphore_count++;
        }
    
        // command buffer
        VkCommandBufferSubmitInfo cmd_buffer_info = {};
        cmd_buffer_info.sType                     = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR;
        cmd_buffer_info.commandBuffer             = reinterpret_cast<VkCommandBuffer>(cmd_buffer);
    
        // submit
        {
            VkSubmitInfo2 submit_info            = {};
            submit_info.sType                    = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
            submit_info.waitSemaphoreInfoCount   = wait_semaphore_count;
            submit_info.pWaitSemaphoreInfos      = wait_semaphore_count ? semaphores_list_wait : nullptr;
            submit_info.signalSemaphoreInfoCount = signal_semaphore_count;
            submit_info.pSignalSemaphoreInfos    = signal_semaphore_count ? semaphores_list_signal : nullptr;
            submit_info.commandBufferInfoCount   = 1;
            submit_info.pCommandBufferInfos      = &cmd_buffer_info;
    
            VkResult result = vkQueueSubmit2(static_cast<VkQueue>(RHI_Device::GetQueueRhiResource(m_type)), 1, &submit_info, nullptr);
    
            SP_ASSERT_VK(result);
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
        lock_guard<mutex> lock(get_mutex(this));

        // get semaphore vulkan resources
        array<VkSemaphore, 1> vk_wait_semaphores = { nullptr };
        vk_wait_semaphores[0] = static_cast<VkSemaphore>(semaphore_wait->GetRhiResource());

        VkPresentInfoKHR present_info   = {};
        present_info.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present_info.waitSemaphoreCount = 1;
        present_info.pWaitSemaphores    = vk_wait_semaphores.data();
        present_info.swapchainCount     = 1;
        present_info.pSwapchains        = reinterpret_cast<VkSwapchainKHR*>(&swapchain);
        present_info.pImageIndices      = &image_index;

        VkQueue queue   = static_cast<VkQueue>(RHI_Device::GetQueueRhiResource(m_type));
        VkResult result = frame_generation_vk::owns(swapchain) ? frame_generation_vk::queue_present(queue, &present_info) : vkQueuePresentKHR(queue, &present_info);

        // out of date must recreate before the next present, suboptimal presented successfully but should recreate when convenient
        if (result == VK_ERROR_OUT_OF_DATE_KHR)
        {
            return false;
        }

        if (result == VK_SUBOPTIMAL_KHR)
        {
            return true;
        }

        SP_ASSERT_VK(result);
        return true;
    }
}
