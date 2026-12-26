/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================
#include "pch.h"
#include "command_list.h"
#include "texture.h"
#include "swap_chain.h"
#include "queue.h"
#include "shader.h"
#if defined(API_GRAPHICS_VULKAN)
#include "vulkan/descriptor_set_layout.h"
#endif
#include "descriptor.h"
#include "device.h"
#include "../profiling/profiler.h"
#include <bit>
#include <stack>
#include <unordered_set>
//============================

//= NAMESPACES ========
using namespace std;
//=====================

namespace spartan
{
    namespace
    {
        // pair begin and end to the same list if bind changes mid block
        thread_local stack<RHI_CommandList*> timeblock_cmd_lists;
    }

    uint32_t RHI_CommandList::reserve_timestamp(bool begin, uint32_t query_count)
    {
        // Keep one closing slot for every open scope, including the submission
        // itself. Multiview writes can consume more than one slot per command.
        if (!m_timestamp_sample || (!begin && !m_timestamp_sample->pending_ends))
            return UINT32_MAX;
        auto& pending_ends = m_timestamp_sample->pending_ends;
        if (!begin)
            --pending_ends;
        if (m_timestamp_index + query_count + pending_ends + (begin ? 1u : 0u) > RHI_TimestampSample::capacity)
        {
            Profiler::m_rhi.timestamps_dropped += begin ? 2u : 1u;
            return UINT32_MAX;
        }
        if (begin)
            ++pending_ends;
        const uint32_t index = m_timestamp_index;
        m_timestamp_index += query_count;
        return index;
    }

    namespace resource_tracker
    {
        mutex global_mutex;
        unordered_map<uint64_t, array<RHI_Tracked_Usage, rhi_max_mip_count>> texture_history;
        unordered_map<uint64_t, RHI_Tracked_Usage> buffer_history;

        bool writes(RHI_Resource_Access access)
        {
            return (static_cast<uint8_t>(access) & static_cast<uint8_t>(RHI_Resource_Access::Write)) != 0;
        }

        RHI_Resource_Access merge(RHI_Resource_Access first, RHI_Resource_Access second)
        {
            return static_cast<RHI_Resource_Access>(static_cast<uint8_t>(first) | static_cast<uint8_t>(second));
        }

        void set_slot_bit(array<uint64_t, 2>& mask, uint32_t slot, bool occupied)
        {
            const uint64_t bit = 1ull << (slot & 63u);
            if (occupied)
            {
                mask[slot >> 6u] |= bit;
            }
            else
            {
                mask[slot >> 6u] &= ~bit;
            }
        }

        template<typename Fn>
        void for_each_slot(const array<uint64_t, 2>& mask, Fn&& fn)
        {
            for (uint32_t word_idx = 0; word_idx < 2; word_idx++)
            {
                uint64_t word = mask[word_idx];
                while (word != 0)
                {
                    const uint32_t bit = static_cast<uint32_t>(std::countr_zero(word));
                    fn((word_idx << 6u) + bit);
                    word &= word - 1;
                }
            }
        }
    }

    void RHI_CommandList::TrackTextureUsage(const uint32_t slot, RHI_Texture* texture, const uint32_t mip_index, const uint32_t mip_range, const uint32_t array_layer, const bool uav)
    {
        if (slot >= m_max_tracked_resource_slots)
        {
            return;
        }

        RHI_Tracked_Texture_Binding& binding = uav ? m_tracked_textures_uav[slot] : m_tracked_textures_srv[slot];
        const uint32_t resolved_mip   = mip_index == rhi_all_mips ? 0 : mip_index;
        const uint32_t resolved_range = !texture ? 0 : (mip_index == rhi_all_mips ? texture->GetResidentMipCount() : (mip_range == 0 ? 1 : mip_range));
        const RHI_Resource_Access resolved_access = texture
            ? (uav ? RHI_Resource_Access::ReadWrite : RHI_Resource_Access::Read)
            : RHI_Resource_Access::None;
        if (
            binding.texture == texture &&
            binding.mip_index == resolved_mip &&
            binding.mip_range == resolved_range &&
            binding.array_layer == array_layer &&
            binding.access == resolved_access
        )
        {
            return;
        }

        m_resources_dirty = true;
        binding = {};
        if (!texture)
        {
            resource_tracker::set_slot_bit(uav ? m_tracked_uav_mask : m_tracked_srv_mask, slot, false);
            return;
        }
        m_resources_have_write_bindings |= uav;
        resource_tracker::set_slot_bit(uav ? m_tracked_uav_mask : m_tracked_srv_mask, slot, true);

        binding.texture     = texture;
        binding.mip_index   = resolved_mip;
        binding.mip_range   = resolved_range;
        binding.array_layer = array_layer;
        binding.access      = resolved_access;
        binding.layout      = RHI_Image_Layout::General;
    }

    void RHI_CommandList::TrackBufferUsage(const uint32_t slot, RHI_Buffer* buffer, const RHI_Resource_Access access)
    {
        if (slot < m_max_tracked_resource_slots)
        {
            const RHI_Tracked_Buffer_Binding& previous =
                m_tracked_buffers[slot];
            m_resources_dirty |=
                previous.buffer != buffer ||
                previous.access !=
                    (
                        buffer
                            ? access
                            : RHI_Resource_Access::None
                    ) ||
                previous.usage !=
                    (
                        buffer
                            ? RHI_Resource_Usage::Shader
                            : RHI_Resource_Usage::None
                    );
            m_tracked_buffers[slot].buffer = buffer;
            m_tracked_buffers[slot].access = buffer ? access : RHI_Resource_Access::None;
            m_tracked_buffers[slot].usage  = buffer ? RHI_Resource_Usage::Shader : RHI_Resource_Usage::None;
            resource_tracker::set_slot_bit(m_tracked_buf_mask, slot, buffer != nullptr);
            m_resources_have_write_bindings |=
                buffer &&
                resource_tracker::writes(access);
        }
    }

    void RHI_CommandList::TrackBufferRead(const uint32_t slot, RHI_Buffer* buffer, const RHI_Resource_Usage usage)
    {
        if (slot < m_tracked_buffers_read.size())
        {
            const RHI_Tracked_Buffer_Binding& previous =
                m_tracked_buffers_read[slot];
            m_resources_dirty |=
                previous.buffer != buffer ||
                previous.access !=
                    (
                        buffer
                            ? RHI_Resource_Access::Read
                            : RHI_Resource_Access::None
                    ) ||
                previous.usage !=
                    (
                        buffer
                            ? usage
                            : RHI_Resource_Usage::None
                    );
            m_tracked_buffers_read[slot].buffer = buffer;
            m_tracked_buffers_read[slot].access = buffer ? RHI_Resource_Access::Read : RHI_Resource_Access::None;
            m_tracked_buffers_read[slot].usage  = buffer ? usage : RHI_Resource_Usage::None;
        }
    }

    void RHI_CommandList::TrackExternalTextureUsage(RHI_Texture* texture, const RHI_Resource_Access access, const RHI_Image_Layout layout, const RHI_Barrier_Scope scope, const RHI_Resource_Usage usage)
    {
        if (!texture)
        {
            return;
        }

        m_resources_dirty = true;
        auto& usages = m_tracked_texture_history[texture->GetObjectId()];
        for (uint32_t mip = 0; mip < texture->GetResidentMipCount(); mip++)
        {
            usages[mip].access   = access;
            usages[mip].usage    = usage;
            usages[mip].scope    = scope;
            usages[mip].queue    = m_queue ? m_queue->GetType() : RHI_Queue_Type::Max;
            usages[mip].layout   = layout;
            usages[mip].unsynced = resource_tracker::writes(access);
        }
    }

    void RHI_CommandList::PrepareForExternalAccess(RHI_Texture* texture, const RHI_Resource_Access access, const RHI_Image_Layout layout, const RHI_Barrier_Scope scope)
    {
        if (!texture)
        {
            return;
        }

        const uint64_t resource_id = texture->GetObjectId();
        auto [history_it, inserted] = m_tracked_texture_history.try_emplace(resource_id);
        if (inserted)
        {
            lock_guard<mutex> lock(resource_tracker::global_mutex);
            auto global_it = resource_tracker::texture_history.find(resource_id);
            if (global_it != resource_tracker::texture_history.end())
            {
                history_it->second = global_it->second;
                for (RHI_Tracked_Usage& usage : history_it->second)
                {
                    usage.unsynced = resource_tracker::writes(usage.access);
                }
            }
        }

        const RHI_Resource_Usage usage_dst = scope == RHI_Barrier_Scope::Transfer
            ? RHI_Resource_Usage::Transfer
            : (scope == RHI_Barrier_Scope::Graphics ? RHI_Resource_Usage::Attachment : RHI_Resource_Usage::Shader);
        const RHI_Image_Layout target_layout = RHI_Image_Layout::General;
        (void)layout;

        for (uint32_t mip = 0; mip < texture->GetResidentMipCount(); mip++)
        {
            const RHI_Tracked_Usage& previous = history_it->second[mip];
            const RHI_Queue_Type current_queue = m_queue ? m_queue->GetType() : RHI_Queue_Type::Max;
            const bool cross_queue = previous.queue != RHI_Queue_Type::Max && current_queue != RHI_Queue_Type::Max && previous.queue != current_queue;
            const bool has_previous = previous.access != RHI_Resource_Access::None;
            const bool to_transfer = scope == RHI_Barrier_Scope::Transfer;
            const RHI_Barrier_Scope scope_src = cross_queue
                ? RHI_Barrier_Scope::None
                : (to_transfer || !has_previous ? RHI_Barrier_Scope::All : previous.scope);
            const RHI_Resource_Access access_src = cross_queue || to_transfer || !has_previous
                ? RHI_Resource_Access::None
                : previous.access;
            const RHI_Resource_Usage usage_src = cross_queue || to_transfer || !has_previous
                ? RHI_Resource_Usage::None
                : previous.usage;

            // d3d12 still flips uav vs shader read while the rhi layout stays general
            {
                RHI_Barrier barrier = RHI_Barrier::image_layout(texture, target_layout, mip, 1);
                barrier.from(scope_src).to(scope);
                barrier.access_src = access_src;
                barrier.access_dst = access;
                barrier.usage_src  = usage_src;
                barrier.usage_dst  = usage_dst;
                InsertBarrier(barrier);
            }

            // the general to general barrier above is dropped when flushed, so a write after a read or anything
            // after a write on this queue needs its own sync, back to back copies of one image race without it
            if (has_previous && !cross_queue && (resource_tracker::writes(previous.access) || resource_tracker::writes(access)))
            {
                RHI_Barrier sync = RHI_Barrier::image_sync(texture, previous.access, access, mip, 1);
                sync.from(previous.scope).to(scope);
                sync.usage_src = previous.usage;
                sync.usage_dst = usage_dst;
                InsertBarrier(sync);
            }

            const bool scope_change = has_previous && previous.scope != scope && previous.scope != RHI_Barrier_Scope::None && scope != RHI_Barrier_Scope::None;
            const bool hazard = has_previous && previous.unsynced &&
                (resource_tracker::writes(previous.access) || resource_tracker::writes(access));
            if (cross_queue || scope_change || hazard)
            {
                m_force_memory_sync = true;
            }
        }

        TrackExternalTextureUsage(texture, access, target_layout, scope, usage_dst);
    }

    void RHI_CommandList::PrepareForExternalRead(RHI_Texture* texture, const RHI_Image_Layout layout, const RHI_Barrier_Scope scope)
    {
        PrepareForExternalAccess(texture, RHI_Resource_Access::Read, layout, scope);
    }

    void RHI_CommandList::PrepareForExternalWrite(RHI_Texture* texture, const RHI_Image_Layout layout, const RHI_Barrier_Scope scope)
    {
        PrepareForExternalAccess(texture, RHI_Resource_Access::Write, layout, scope);
    }

    void RHI_CommandList::ResetTrackedBindings()
    {
        m_resources_dirty = true;
        m_resources_have_write_bindings = false;
        resource_tracker::for_each_slot(m_tracked_srv_mask, [&](uint32_t slot) { m_tracked_textures_srv[slot] = {}; });
        resource_tracker::for_each_slot(m_tracked_uav_mask, [&](uint32_t slot) { m_tracked_textures_uav[slot] = {}; });
        resource_tracker::for_each_slot(m_tracked_buf_mask, [&](uint32_t slot) { m_tracked_buffers[slot] = {}; });
#if defined(API_GRAPHICS_METAL) && defined(DEBUG)
        m_tracked_acceleration_structures.fill(false);
#endif
        m_tracked_srv_mask = {};
        m_tracked_uav_mask = {};
        m_tracked_buf_mask = {};
        m_tracked_attachments.fill(RHI_Tracked_Texture_Binding{});
        m_tracked_buffers_read.fill(RHI_Tracked_Buffer_Binding{});
        m_constant_buffer_bound = false;
    }


    namespace completion
    {
        mutex mutex;
        unordered_map<RHI_CommandList*, RHI_Work> work;
        shared_ptr<const RHI_PendingWork> snapshot;
        RHI_Work upload;
    }

    RHI_Work RHI_CommandList::GetPendingUpload()
    {
        lock_guard lock(completion::mutex);
        return completion::upload;
    }

    void RHI_CommandList::SetPendingUpload(RHI_Work work)
    {
        RHI_Work previous;
        {
            lock_guard lock(completion::mutex);
            previous = move(completion::upload);
            completion::upload = move(work);
        }
    }

    shared_ptr<const RHI_PendingWork> RHI_CommandList::CapturePendingWork()
    {
        lock_guard lock(completion::mutex);
        if (!completion::snapshot)
        {
            auto snapshot = make_shared<RHI_PendingWork>();
            for (const auto& [owner, work] : completion::work)
                if (!work.IsComplete()) snapshot->submissions.push_back(work);
            completion::snapshot = move(snapshot);
        }
        return completion::snapshot;
    }

    void RHI_CommandList::ReleasePendingWork()
    {
        for (void* buffer : m_upload_buffers)
            RHI_Device::StagingBufferRelease(buffer);
        m_upload_buffers.clear();

        // A recording discarded at shutdown never reaches the queue.
        if (m_state == RHI_CommandListState::Recording)
            m_rendering_complete_semaphore_timeline->Signal(m_last_timeline_signal_value);
        shared_ptr<const RHI_PendingWork> previous;
        {
            lock_guard lock(completion::mutex);
            completion::work.erase(this);
            previous = move(completion::snapshot);
        }
    }

    void RHI_CommandList::ResetTrackedResources()
    {
        for (void* buffer : m_upload_buffers)
            RHI_Device::StagingBufferRelease(buffer);
        m_upload_buffers.clear();

        // Reserve before recording so retirement also covers unsubmitted references.
        m_last_timeline_signal_value = m_rendering_complete_semaphore_timeline->GetNextSignalValue();
        shared_ptr<const RHI_PendingWork> previous;
        {
            lock_guard lock(completion::mutex);
            completion::work[this] = GetWork();
            previous = move(completion::snapshot);
        }

        m_batch_barrier_flush = false;
        m_flushing_barriers   = false;
        m_render_pass_pending = false;
        ResetTrackedBindings();
        ResetPassState();
        // These point into the previous recording's resources, which may have
        // been destroyed during a world change before this list is reused.
        m_current_texture_usage.clear();
        m_current_buffer_usage.clear();
        m_tracked_texture_history.clear();
        m_tracked_buffer_history.clear();
        m_tracked_texture_layouts.clear();
        m_tracked_image_layouts.clear();
        m_tracked_texture_history.reserve(64);
        m_tracked_buffer_history.reserve(64);
        m_current_texture_usage.reserve(64);
        m_current_buffer_usage.reserve(64);
        m_force_memory_sync = true;
        m_pass_boundary = true;
        m_immediate_memory_sync = false;
    }

    void RHI_CommandList::MarkTrackedResourcesSynced()
    {
        // The full memory barrier covers prior uses. Re-arm only the writes
        // belonging to the command about to execute, in linear time instead of
        // searching every current binding for every historical resource.
        for (auto& [resource_id, usages] : m_tracked_texture_history)
            for (RHI_Tracked_Usage& usage : usages)
                usage.unsynced = false;
        for (const TrackedTextureCurrent& entry : m_current_texture_usage)
        {
            auto history = m_tracked_texture_history.find(entry.texture->GetObjectId());
            if (history == m_tracked_texture_history.end()) continue;
            for (uint32_t mip = 0; mip < entry.texture->GetResidentMipCount(); ++mip)
                history->second[mip].unsynced = resource_tracker::writes(entry.usages[mip].access);
        }
        for (auto& [resource_id, usage] : m_tracked_buffer_history)
            usage.unsynced = false;
        for (const TrackedBufferCurrent& entry : m_current_buffer_usage)
        {
            auto history = m_tracked_buffer_history.find(entry.buffer->GetObjectId());
            if (history != m_tracked_buffer_history.end())
                history->second.unsynced = resource_tracker::writes(entry.usage.access);
        }
    }

    RHI_Image_Layout RHI_CommandList::GetTrackedTextureLayout(RHI_Texture* texture, uint32_t mip_index)
    {
        auto [it, inserted] = m_tracked_texture_layouts.try_emplace(texture);
        if (inserted)
        {
            lock_guard<mutex> lock(resource_tracker::global_mutex);
            it->second = texture->GetLayouts();
        }
        return it->second[mip_index];
    }

    void RHI_CommandList::SetTrackedTextureLayout(RHI_Texture* texture, uint32_t mip_index, uint32_t mip_range, RHI_Image_Layout layout)
    {
        auto [it, inserted] = m_tracked_texture_layouts.try_emplace(texture);
        if (inserted)
        {
            lock_guard<mutex> lock(resource_tracker::global_mutex);
            it->second = texture->GetLayouts();
        }
        const uint32_t mip_end = min(mip_index + mip_range, texture->GetResidentMipCount());
        for (uint32_t mip = mip_index; mip < mip_end; mip++)
        {
            it->second[mip] = layout;
        }
    }

    void RHI_CommandList::UpdateBindingMasks() const
    {
        const uint64_t pipeline_hash = m_pso.GetHash();
        if (m_texture_bindings_hash != pipeline_hash)
        {
            m_texture_bindings_hash = pipeline_hash;
            m_texture_bindings_srv  = 0;
            m_texture_bindings_uav  = 0;
            m_buffer_bindings_srv   = 0;
            m_buffer_bindings_uav   = 0;
            uint32_t max_srv        = 0;
            uint32_t max_uav        = 0;
            bool fallback_full      = false;

            for (RHI_Shader* shader : m_pso.shaders)
            {
                if (!shader)
                {
                    continue;
                }

                const vector<RHI_Descriptor>& descriptors = shader->GetDescriptors();
                if (descriptors.empty())
                {
                    fallback_full = true;
                    continue;
                }

                for (const RHI_Descriptor& descriptor : descriptors)
                {
                    if (descriptor.IsBindless())
                    {
                        continue;
                    }

                    const uint32_t count = max(descriptor.array_length, 1u);
                    if (descriptor.type == RHI_Descriptor_Type::StructuredBuffer)
                    {
                        const uint32_t srv = descriptor.slot - rhi_shader_register_shift_t;
                        const uint32_t uav = descriptor.slot - rhi_shader_register_shift_u;
                        if (srv < rhi_max_resource_slots)
                        {
                            m_buffer_bindings_srv.set(srv);
                            max_srv = max(max_srv, min(srv + count, rhi_max_resource_slots));
                        }
                        if (uav < rhi_max_resource_slots)
                        {
                            m_buffer_bindings_uav.set(uav);
                            max_uav = max(max_uav, min(uav + count, rhi_max_resource_slots));
                        }
                    }
                    else if (descriptor.type == RHI_Descriptor_Type::Image)
                    {
                        const uint32_t binding_slot = descriptor.slot - rhi_shader_register_shift_t;
                        if (binding_slot < m_max_tracked_resource_slots)
                        {
                            m_texture_bindings_srv.set(binding_slot);
                            max_srv = max(max_srv, min(binding_slot + count, rhi_max_resource_slots));
                        }
                    }
                    else if (descriptor.type == RHI_Descriptor_Type::AccelerationStructure)
                    {
                        const uint32_t binding_slot = descriptor.slot - rhi_shader_register_shift_t;
                        if (binding_slot < rhi_max_resource_slots)
                        {
                            max_srv = max(max_srv, min(binding_slot + count, rhi_max_resource_slots));
                        }
                    }
                    else if (descriptor.type == RHI_Descriptor_Type::TextureStorage)
                    {
                        const uint32_t binding_slot = descriptor.slot - rhi_shader_register_shift_u;
                        if (binding_slot < m_max_tracked_resource_slots)
                        {
                            m_texture_bindings_uav.set(binding_slot);
                            max_uav = max(max_uav, min(binding_slot + count, rhi_max_resource_slots));
                        }
                    }
                }
            }

            m_max_srv_slots = fallback_full ? rhi_max_resource_slots : max_srv;
            m_max_uav_slots = fallback_full ? rhi_max_resource_slots : max_uav;
        }
    }

    bool RHI_CommandList::IsTextureBindingUsed(uint32_t slot, bool storage) const
    {
        UpdateBindingMasks();
        if (slot >= m_max_tracked_resource_slots)
        {
            return false;
        }

        const auto& binding_mask =
            storage
                ? m_texture_bindings_uav
                : m_texture_bindings_srv;
        return binding_mask.test(slot);
    }

    RHI_Resource_Access RHI_CommandList::GetBufferAccess(uint32_t slot) const
    {
        if (slot < rhi_max_resource_slots)
        {
            UpdateBindingMasks();
            if (m_buffer_bindings_uav.test(slot)) return RHI_Resource_Access::ReadWrite;
            return m_buffer_bindings_srv.test(slot) ? RHI_Resource_Access::Read : RHI_Resource_Access::None;
        }
        // Preserve reflection lookup for any backend-specific extended slot.
        const uint32_t slot_read_write = slot + rhi_shader_register_shift_u;
        const uint32_t slot_read       = slot + rhi_shader_register_shift_t;
        RHI_Resource_Access access     = RHI_Resource_Access::None;
        for (RHI_Shader* shader : m_pso.shaders)
        {
            if (!shader)
            {
                continue;
            }

            for (const RHI_Descriptor& descriptor : shader->GetDescriptors())
            {
                if (descriptor.type != RHI_Descriptor_Type::StructuredBuffer)
                {
                    continue;
                }

                if (descriptor.slot == slot_read_write)
                {
                    return RHI_Resource_Access::ReadWrite;
                }

                if (descriptor.slot == slot_read)
                {
                    access = RHI_Resource_Access::Read;
                }
            }
        }
        return access;
    }

    RHI_Barrier_Scope RHI_CommandList::GetResourceScope() const
    {
        if (m_pso.IsCompute())
        {
            return RHI_Barrier_Scope::Compute;
        }

        if (m_pso.IsGraphics())
        {
            return RHI_Barrier_Scope::Graphics;
        }

        return RHI_Barrier_Scope::All;
    }

#ifdef DEBUG
    namespace
    {
        bool is_generic_slot_name(const string& name)
        {
            static const char* names[] =
            {
                "tex", "tex2", "tex3", "tex4", "tex5", "tex6", "tex3d",
                "tex_uav", "tex_uav2", "tex_uav3", "tex_uav4", "tex_uav5", "tex3d_uav",
                "tex_uav_sss", "tex_uav_uint", "tex_uav_mips"
            };
            for (const char* candidate : names)
            {
                if (name == candidate)
                {
                    return true;
                }
            }
            return false;
        }

        void log_bind_once(uint64_t key, const char* fmt, const char* pass, const char* shader, const char* resource, uint32_t slot)
        {
            static mutex log_mutex;
            static unordered_set<uint64_t> logged;
            lock_guard<mutex> lock(log_mutex);
            if (logged.insert(key).second)
            {
                SP_LOG_WARNING(fmt, pass, shader, resource, slot);
            }
        }
    }
#endif

    void RHI_CommandList::ValidateBindings()
    {
#ifdef DEBUG
        const char* pass_name = m_pso.name ? m_pso.name : "unnamed";
        const uint64_t pso_hash = m_pso.GetHash();

        auto shader_name = [](RHI_Shader* shader) -> const char*
        {
            if (!shader)
            {
                return "unknown";
            }
            const string& name = shader->GetObjectName();
            return name.empty() ? shader->GetFilePath().c_str() : name.c_str();
        };

        auto slot_bound = [&](const RHI_Descriptor& descriptor) -> bool
        {
            if (descriptor.type == RHI_Descriptor_Type::Image)
            {
                const uint32_t slot = descriptor.slot - rhi_shader_register_shift_t;
                return slot < m_max_tracked_resource_slots && m_tracked_textures_srv[slot].texture != nullptr;
            }
            if (descriptor.type == RHI_Descriptor_Type::TextureStorage)
            {
                const uint32_t slot = descriptor.slot - rhi_shader_register_shift_u;
                return slot < m_max_tracked_resource_slots && m_tracked_textures_uav[slot].texture != nullptr;
            }
            if (descriptor.type == RHI_Descriptor_Type::StructuredBuffer)
            {
                uint32_t slot = descriptor.slot;
                if (slot >= rhi_shader_register_shift_u && slot < rhi_shader_register_shift_b)
                {
                    slot -= rhi_shader_register_shift_u;
                }
                else if (slot >= rhi_shader_register_shift_t)
                {
                    slot -= rhi_shader_register_shift_t;
                }
                return slot < m_max_tracked_resource_slots && m_tracked_buffers[slot].buffer != nullptr;
            }
            if (descriptor.type == RHI_Descriptor_Type::ConstantBuffer)
            {
                if (m_pso.use_standard_resources)
                {
                    return true;
                }
                // d3d12 root cbv at b0 and root constants at b1, not a descriptor set
                const uint32_t unshifted = descriptor.slot >= rhi_shader_register_shift_b
                    ? descriptor.slot - rhi_shader_register_shift_b
                    : descriptor.slot;
                if (unshifted == 0 && m_constant_buffer_bound)
                {
                    return true;
                }
                if (unshifted == 1 && m_push_constant_size > 0)
                {
                    return true;
                }
#if defined(API_GRAPHICS_VULKAN)
                if (m_descriptor_layout_current)
                {
                    const vector<RHI_Descriptor>& descriptors = m_descriptor_layout_current->GetDescriptors();
                    const vector<RHI_DescriptorBinding>& bindings = m_descriptor_layout_current->GetBindings();
                    for (size_t i = 0; i < descriptors.size() && i < bindings.size(); i++)
                    {
                        if (descriptors[i].slot == descriptor.slot && bindings[i].resource != nullptr)
                        {
                            return true;
                        }
                    }
                }
#endif
                return false;
            }
#if defined(API_GRAPHICS_METAL)
            if (descriptor.type == RHI_Descriptor_Type::AccelerationStructure)
            {
                const uint32_t slot = descriptor.slot - rhi_shader_register_shift_t;
                return slot < m_max_tracked_resource_slots && m_tracked_acceleration_structures[slot];
            }
#elif defined(API_GRAPHICS_VULKAN)
            if (descriptor.type == RHI_Descriptor_Type::AccelerationStructure && m_descriptor_layout_current)
            {
                const vector<RHI_Descriptor>& descriptors = m_descriptor_layout_current->GetDescriptors();
                const vector<RHI_DescriptorBinding>& bindings = m_descriptor_layout_current->GetBindings();
                for (size_t i = 0; i < descriptors.size() && i < bindings.size(); i++)
                {
                    if (descriptors[i].slot == descriptor.slot && bindings[i].resource != nullptr)
                    {
                        return true;
                    }
                }
            }
#endif
            return false;
        };

        for (RHI_Shader* shader : m_pso.shaders)
        {
            if (!shader)
            {
                continue;
            }

            for (const RHI_Descriptor& descriptor : shader->GetDescriptors())
            {
                if (descriptor.IsBindless() || descriptor.type == RHI_Descriptor_Type::PushConstantBuffer)
                {
                    continue;
                }
                if (!descriptor.used)
                {
                    continue;
                }
                if (is_generic_slot_name(descriptor.name))
                {
                    continue;
                }
                if (slot_bound(descriptor))
                {
                    continue;
                }

                const uint64_t key = rhi_hash_combine(pso_hash, rhi_hash_combine(static_cast<uint64_t>(descriptor.slot), static_cast<uint64_t>(descriptor.type)));
                log_bind_once(key, "%s (%s): shader uses \"%s\" at slot %u, nothing bound", pass_name, shader_name(shader), descriptor.name.c_str(), descriptor.slot);
            }

            for (const RHI_Descriptor& descriptor : shader->GetDescriptors())
            {
                if (descriptor.type != RHI_Descriptor_Type::PushConstantBuffer)
                {
                    continue;
                }
                if (m_push_constant_size == 0)
                {
                    continue;
                }
                if (descriptor.struct_size == 0 || m_push_constant_size == descriptor.struct_size)
                {
                    continue;
                }
                static mutex push_log_mutex;
                static unordered_set<uint64_t> push_logged;
                const uint64_t key = rhi_hash_combine(pso_hash, static_cast<uint64_t>(descriptor.struct_size));
                lock_guard<mutex> lock(push_log_mutex);
                if (push_logged.insert(key).second)
                {
                    SP_LOG_WARNING("%s (%s): push constant size %u does not match reflected %u", pass_name, shader_name(shader), m_push_constant_size, descriptor.struct_size);
                }
            }
        }

        auto slot_in_shaders = [&](uint32_t shifted_slot) -> bool
        {
            for (RHI_Shader* shader : m_pso.shaders)
            {
                if (!shader)
                {
                    continue;
                }
                for (const RHI_Descriptor& descriptor : shader->GetDescriptors())
                {
                    if (descriptor.IsBindless())
                    {
                        continue;
                    }
                    if (descriptor.slot == shifted_slot)
                    {
                        return true;
                    }
                }
            }
            return false;
        };

        for (uint32_t slot = 0; slot < m_max_tracked_resource_slots; slot++)
        {
            if (m_tracked_textures_srv[slot].texture && !slot_in_shaders(slot + rhi_shader_register_shift_t))
            {
                const uint64_t key = rhi_hash_combine(pso_hash, 0x1000ull + slot);
                log_bind_once(key, "%s (%s): unused bind of \"%s\" at srv slot %u", pass_name, pass_name, m_tracked_textures_srv[slot].texture->GetObjectName().c_str(), slot);
            }
            if (m_tracked_textures_uav[slot].texture && !slot_in_shaders(slot + rhi_shader_register_shift_u))
            {
                const uint64_t key = rhi_hash_combine(pso_hash, 0x2000ull + slot);
                log_bind_once(key, "%s (%s): unused bind of \"%s\" at uav slot %u", pass_name, pass_name, m_tracked_textures_uav[slot].texture->GetObjectName().c_str(), slot);
            }
            if (m_tracked_buffers[slot].buffer && !slot_in_shaders(slot + rhi_shader_register_shift_u) && !slot_in_shaders(slot + rhi_shader_register_shift_t))
            {
                const uint64_t key = rhi_hash_combine(pso_hash, 0x3000ull + slot);
                log_bind_once(key, "%s (%s): unused bind of \"%s\" at buffer slot %u", pass_name, pass_name, m_tracked_buffers[slot].buffer->GetObjectName().c_str(), slot);
            }
        }
#endif
    }

    void RHI_CommandList::SynchronizeRenderTargets()
    {
        m_tracked_attachments.fill(RHI_Tracked_Texture_Binding{});
        uint32_t attachment_index = 0;
        for (RHI_Texture* texture : m_pso.render_target_color_textures)
        {
            if (texture)
            {
                RHI_Tracked_Texture_Binding& binding = m_tracked_attachments[attachment_index++];
                binding.texture   = texture;
                binding.mip_range = 1;
                binding.access    = RHI_Resource_Access::ReadWrite;
                binding.usage     = RHI_Resource_Usage::Attachment;
                binding.layout    = RHI_Image_Layout::General;
            }
        }

        if (m_pso.render_target_depth_texture)
        {
            RHI_Tracked_Texture_Binding& binding = m_tracked_attachments[attachment_index++];
            binding.texture   = m_pso.render_target_depth_texture;
            binding.mip_range = 1;
            const bool depth_write = rhi_depth_desc(m_pso.depth_mode).write_enabled;
            binding.access    = depth_write ? RHI_Resource_Access::ReadWrite : RHI_Resource_Access::Read;
            binding.usage     = RHI_Resource_Usage::Attachment;
            binding.layout    = RHI_Image_Layout::General;
        }

        if (m_pso.vrs_input_texture)
        {
            RHI_Tracked_Texture_Binding& binding = m_tracked_attachments[attachment_index];
            binding.texture   = m_pso.vrs_input_texture;
            binding.mip_range = 1;
            binding.access    = RHI_Resource_Access::Read;
            binding.usage     = RHI_Resource_Usage::ShadingRate;
            binding.layout    = RHI_Image_Layout::General;
        }

        SynchronizeResources(false);
        m_tracked_attachments.fill(RHI_Tracked_Texture_Binding{});
    }

    void RHI_CommandList::SynchronizeResources(const bool include_bindings)
    {
        if (
            include_bindings &&
            !m_resources_dirty &&
            !m_resources_have_write_bindings
        )
        {
            return;
        }

#ifdef DEBUG
        if (include_bindings)
        {
            ValidateBindings();
        }
#endif

        m_batch_barrier_flush = true;
        m_current_texture_usage.clear();
        const RHI_Barrier_Scope current_scope = GetResourceScope();
        const RHI_Queue_Type current_queue    = m_queue ? m_queue->GetType() : RHI_Queue_Type::Max;
        const bool vulkan                     = RHI_Device::GetApiType() == RHI_Api_Type::Vulkan;

        auto collect_texture = [&](const RHI_Tracked_Texture_Binding& binding)
        {
            if (!binding.texture)
            {
                return;
            }

            TrackedTextureCurrent* found = nullptr;
            for (TrackedTextureCurrent& entry : m_current_texture_usage)
            {
                if (entry.texture == binding.texture)
                {
                    found = &entry;
                    break;
                }
            }
            if (!found)
            {
                m_current_texture_usage.emplace_back();
                found = &m_current_texture_usage.back();
                found->texture = binding.texture;
            }

            auto& usages           = found->usages;
            const uint32_t mip_end = min(binding.mip_index + binding.mip_range, binding.texture->GetResidentMipCount());
            for (uint32_t mip = binding.mip_index; mip < mip_end; mip++)
            {
                usages[mip].access = resource_tracker::merge(usages[mip].access, binding.access);
                usages[mip].usage  = binding.usage;
                usages[mip].scope  = current_scope;
                usages[mip].queue  = current_queue;
                usages[mip].layout = binding.layout;
            }
        };

        if (include_bindings)
        {
            resource_tracker::for_each_slot(m_tracked_srv_mask, [&](uint32_t slot) { collect_texture(m_tracked_textures_srv[slot]); });
            resource_tracker::for_each_slot(m_tracked_uav_mask, [&](uint32_t slot) { collect_texture(m_tracked_textures_uav[slot]); });
        }
        for (const RHI_Tracked_Texture_Binding& binding : m_tracked_attachments)
        {
            collect_texture(binding);
        }

        for (TrackedTextureCurrent& entry : m_current_texture_usage)
        {
            RHI_Texture* texture  = entry.texture;
            auto& current_usages  = entry.usages;
            const uint64_t resource_id = texture->GetObjectId();
            auto [history_it, inserted] = m_tracked_texture_history.try_emplace(resource_id);
            if (inserted)
            {
                lock_guard<mutex> lock(resource_tracker::global_mutex);
                auto global_it = resource_tracker::texture_history.find(resource_id);
                if (global_it != resource_tracker::texture_history.end())
                {
                    history_it->second = global_it->second;
                    for (RHI_Tracked_Usage& usage : history_it->second)
                    {
                        usage.unsynced = resource_tracker::writes(usage.access);
                    }
                }
            }

            auto& previous_usages = history_it->second;
            bool mip_chain = false;
            if (vulkan && include_bindings)
            {
                resource_tracker::for_each_slot(m_tracked_srv_mask, [&](uint32_t srv_slot)
                {
                    if (!mip_chain && m_tracked_textures_srv[srv_slot].texture == texture)
                    {
                        resource_tracker::for_each_slot(m_tracked_uav_mask, [&](uint32_t uav_slot)
                        {
                            if (m_tracked_textures_uav[uav_slot].texture == texture)
                            {
                                mip_chain = true;
                            }
                        });
                    }
                });
            }
            uint32_t barrier_start = rhi_all_mips;
            RHI_Tracked_Usage barrier_previous;
            RHI_Tracked_Usage barrier_current;
            auto flush_range = [&](uint32_t barrier_end)
            {
                if (barrier_start == rhi_all_mips)
                {
                    return;
                }

                const bool cross_queue = barrier_previous.queue != RHI_Queue_Type::Max && barrier_current.queue != RHI_Queue_Type::Max && barrier_previous.queue != barrier_current.queue;
                RHI_Barrier barrier = RHI_Barrier::image_sync(texture, barrier_previous.access, barrier_current.access, barrier_start, barrier_end - barrier_start);
                barrier.from(cross_queue ? RHI_Barrier_Scope::None : barrier_previous.scope).to(barrier_current.scope);
                barrier.access_src = cross_queue ? RHI_Resource_Access::None : barrier_previous.access;
                barrier.usage_src = cross_queue ? RHI_Resource_Usage::None : barrier_previous.usage;
                barrier.usage_dst = barrier_current.usage;
                InsertBarrier(barrier);
                barrier_start = rhi_all_mips;
            };

            const uint32_t resident_mips = texture->GetResidentMipCount();
            for (uint32_t mip = 0; mip < resident_mips; mip++)
            {
                RHI_Tracked_Usage& previous = previous_usages[mip];
                RHI_Tracked_Usage& current  = current_usages[mip];
                const RHI_Image_Layout desired_layout = RHI_Image_Layout::General;
                const bool layout_transition = current.access != RHI_Resource_Access::None && GetTrackedTextureLayout(texture, mip) != desired_layout;
                if (layout_transition)
                {
                    const bool cross_queue = previous.queue != RHI_Queue_Type::Max && current.queue != RHI_Queue_Type::Max && previous.queue != current.queue;
                    RHI_Barrier barrier = RHI_Barrier::image_layout(texture, desired_layout, mip, 1);
                    barrier.from(cross_queue ? RHI_Barrier_Scope::None : (previous.access == RHI_Resource_Access::None ? RHI_Barrier_Scope::All : previous.scope)).to(current.scope);
                    barrier.access_src = cross_queue ? RHI_Resource_Access::None : previous.access;
                    barrier.access_dst = current.access;
                    barrier.usage_src  = cross_queue ? RHI_Resource_Usage::None : previous.usage;
                    barrier.usage_dst  = current.usage;
                    InsertBarrier(barrier);
                }
                const bool cross_queue_mip = previous.queue != RHI_Queue_Type::Max && current.queue != RHI_Queue_Type::Max && previous.queue != current.queue;
                const bool same_rp_attachment = m_render_pass_active && previous.usage == RHI_Resource_Usage::Attachment && current.usage == RHI_Resource_Usage::Attachment;
                const bool hazard = previous.access != RHI_Resource_Access::None && current.access != RHI_Resource_Access::None && (resource_tracker::writes(previous.access) || resource_tracker::writes(current.access));
                const bool scope_change = previous.scope != current.scope && previous.scope != RHI_Barrier_Scope::None && current.scope != RHI_Barrier_Scope::None;
                const bool attachment_release = previous.usage == RHI_Resource_Usage::Attachment && current.usage != RHI_Resource_Usage::Attachment;
                const bool needs_barrier = hazard && !layout_transition && !same_rp_attachment &&
                    (
                        cross_queue_mip ||
                        scope_change ||
                        attachment_release ||
                        previous.unsynced
                    );
                const bool extends_range = barrier_start != rhi_all_mips && needs_barrier && previous.access == barrier_previous.access && previous.usage == barrier_previous.usage && previous.scope == barrier_previous.scope && previous.queue == barrier_previous.queue && current.access == barrier_current.access && current.usage == barrier_current.usage && current.scope == barrier_current.scope && current.queue == barrier_current.queue;

                if (vulkan && needs_barrier)
                {
                    m_force_memory_sync = true;
                    if (
                        mip_chain ||
                        (previous.unsynced && !m_pass_boundary) ||
                        cross_queue_mip ||
                        scope_change ||
                        attachment_release
                    )
                    {
                        m_immediate_memory_sync = true;
                    }
                }
                else if (!extends_range)
                {
                    flush_range(mip);
                    if (needs_barrier)
                    {
                        barrier_start    = mip;
                        barrier_previous = previous;
                        barrier_current  = current;
                    }
                }

                if (current.access != RHI_Resource_Access::None)
                {
                    current.unsynced = resource_tracker::writes(current.access);
                    previous = current;
                }
            }
            flush_range(resident_mips);
        }

        if (!include_bindings)
        {
            m_batch_barrier_flush = false;
            return;
        }

        m_current_buffer_usage.clear();
        auto collect_buffer = [&](const RHI_Tracked_Buffer_Binding& binding)
        {
            if (!binding.buffer)
            {
                return;
            }

            TrackedBufferCurrent* found = nullptr;
            for (TrackedBufferCurrent& entry : m_current_buffer_usage)
            {
                if (entry.buffer == binding.buffer)
                {
                    found = &entry;
                    break;
                }
            }
            if (!found)
            {
                m_current_buffer_usage.emplace_back();
                found = &m_current_buffer_usage.back();
                found->buffer = binding.buffer;
            }

            RHI_Tracked_Usage& usage = found->usage;
            usage.access = resource_tracker::merge(usage.access, binding.access);
            if (
                usage.usage == RHI_Resource_Usage::None ||
                binding.usage == RHI_Resource_Usage::Indirect ||
                (binding.usage != RHI_Resource_Usage::Shader && usage.usage == RHI_Resource_Usage::Shader)
            )
            {
                usage.usage = binding.usage;
            }
            usage.scope = current_scope;
            usage.queue = current_queue;
        };
        resource_tracker::for_each_slot(m_tracked_buf_mask, [&](uint32_t slot) { collect_buffer(m_tracked_buffers[slot]); });
        for (const RHI_Tracked_Buffer_Binding& binding : m_tracked_buffers_read)
        {
            collect_buffer(binding);
        }

        for (TrackedBufferCurrent& entry : m_current_buffer_usage)
        {
            RHI_Buffer* buffer         = entry.buffer;
            RHI_Tracked_Usage& current = entry.usage;
            const uint64_t resource_id = buffer->GetObjectId();
            auto [history_it, inserted] = m_tracked_buffer_history.try_emplace(resource_id);
            if (inserted)
            {
                lock_guard<mutex> lock(resource_tracker::global_mutex);
                auto global_it = resource_tracker::buffer_history.find(resource_id);
                if (global_it != resource_tracker::buffer_history.end())
                {
                    history_it->second = global_it->second;
                    history_it->second.unsynced = resource_tracker::writes(history_it->second.access);
                }
            }

            RHI_Tracked_Usage& previous = history_it->second;
            const bool wrote = resource_tracker::writes(previous.access) || resource_tracker::writes(current.access);
            const bool compute_to_graphics =
                previous.scope == RHI_Barrier_Scope::Compute &&
                current.scope == RHI_Barrier_Scope::Graphics &&
                resource_tracker::writes(previous.access);
            const bool cross_queue = previous.queue != RHI_Queue_Type::Max && current.queue != RHI_Queue_Type::Max && previous.queue != current.queue;
            const bool vulkan = RHI_Device::GetApiType() == RHI_Api_Type::Vulkan;
            // Repeated indirect reads need no dependency on one another. Keep
            // the transition from a producer or another usage synchronized.
            const bool to_indirect = current.usage == RHI_Resource_Usage::Indirect && previous.usage != RHI_Resource_Usage::Indirect;
            if (previous.access != RHI_Resource_Access::None && (wrote || compute_to_graphics || to_indirect) &&
                (cross_queue || compute_to_graphics || to_indirect || previous.unsynced))
            {
                if (vulkan)
                {
                    m_force_memory_sync = true;
                    if (cross_queue || compute_to_graphics || to_indirect || previous.unsynced)
                    {
                        m_immediate_memory_sync = true;
                    }
                }
                else
                {
                    RHI_Barrier barrier = RHI_Barrier::buffer_sync(buffer, previous.access, current.access);
                    barrier.from(cross_queue ? RHI_Barrier_Scope::None : previous.scope).to(current.scope);
                    barrier.access_src = cross_queue ? RHI_Resource_Access::None : previous.access;
                    barrier.usage_src = cross_queue ? RHI_Resource_Usage::None : previous.usage;
                    barrier.usage_dst = current.usage;
                    InsertBarrier(barrier);
                }
            }
            current.unsynced = resource_tracker::writes(current.access);
            previous = current;
        }

        for (RHI_Tracked_Buffer_Binding& binding : m_tracked_buffers_read)
        {
            if (binding.usage == RHI_Resource_Usage::Indirect)
            {
                binding = {};
            }
        }
        m_resources_dirty = false;
        m_batch_barrier_flush = false;
    }

    void RHI_CommandList::CommitTrackedResources()
    {
        lock_guard<mutex> lock(resource_tracker::global_mutex);
        for (auto& [texture, layouts] : m_tracked_texture_layouts)
        {
            for (uint32_t mip = 0; mip < texture->GetResidentMipCount(); mip++)
            {
                texture->SetLayoutDirect(mip, 1, layouts[mip]);
            }
        }
        for (const auto& [resource_id, usages] : m_tracked_texture_history)
        {
            resource_tracker::texture_history[resource_id] = usages;
        }
        for (const auto& [resource_id, usage] : m_tracked_buffer_history)
        {
            resource_tracker::buffer_history[resource_id] = usage;
        }
    }

    void RHI_CommandList::prepare_for_present(RHI_SwapChain* swapchain)
    {
        if (swapchain)
        {
            InsertBarrier(swapchain->GetRhiRt(), swapchain->GetFormat(), 0, 1, 1, RHI_Image_Layout::Present_Source);
        }
    }

    void RHI_CommandList::prepare_texture_for_upload(RHI_Texture* texture)
    {
        if (texture)
        {
            render_pass_end();
            InsertBarrier(texture, RHI_Image_Layout::General, 0, texture->GetResidentMipCount());
            FlushBarriers();
        }
    }

    void RHI_CommandList::PrepareTextureForSampling(RHI_Texture* texture)
    {
        if (texture && texture->GetRhiResource() && texture->GetResourceState() == ResourceState::PreparedForGpu)
        {
            const RHI_Image_Layout layout = RHI_Image_Layout::General;
            InsertBarrier(texture, layout, 0, texture->GetResidentMipCount());
            TrackExternalTextureUsage(texture, RHI_Resource_Access::Read, layout, RHI_Barrier_Scope::All);
        }
    }

    void RHI_CommandList::prepare_textures_for_sampling(const array<RHI_Texture*, rhi_max_array_size>* textures)
    {
        if (textures)
        {
            for (RHI_Texture* texture : *textures)
            {
                PrepareTextureForSampling(texture);
            }
        }
    }

    void RHI_CommandList::prepare_buffer_for_compute(RHI_Buffer* buffer)
    {
        if (buffer)
        {
            InsertBarrier(RHI_Barrier::buffer_sync(buffer).from(RHI_Barrier_Scope::Transfer).to(RHI_Barrier_Scope::Compute));
            if (RHI_Device::GetApiType() != RHI_Api_Type::D3d12)
            {
                FlushBarriers();
            }
        }
    }

    void RHI_CommandList::prepare_buffer_for_readback(RHI_Buffer* buffer)
    {
        if (buffer)
        {
            InsertBarrier(RHI_Barrier::buffer_sync(buffer).from(RHI_Barrier_Scope::Compute).to(RHI_Barrier_Scope::Transfer));
            if (RHI_Device::GetApiType() != RHI_Api_Type::D3d12)
            {
                FlushBarriers();
            }
        }
    }

    void RHI_CommandList::prepare_buffer_for_graphics(RHI_Buffer* buffer)
    {
        if (buffer)
        {
            InsertBarrier(RHI_Barrier::buffer_sync(buffer).from(RHI_Barrier_Scope::Compute).to(RHI_Barrier_Scope::Graphics));
            if (RHI_Device::GetApiType() != RHI_Api_Type::D3d12)
            {
                FlushBarriers();
            }
        }
    }

    void RHI_CommandList::dispatch(RHI_Texture* texture, float resolution_scale /*= 1.0f*/)
    {
        const uint32_t thread_group_size = 8;

        // scaled dimensions
        const uint32_t scaled_width  = RHI_Device::ScaleDimension(texture->GetResidentWidth(), resolution_scale);
        const uint32_t scaled_height = RHI_Device::ScaleDimension(texture->GetResidentHeight(), resolution_scale);
        const uint32_t scaled_depth  = (texture->GetType() == RHI_Texture_Type::Type3D) ? RHI_Device::ScaleDimension(texture->GetDepth(), resolution_scale) : 1;

        // conservative dispatch counts
        const uint32_t dispatch_x = (scaled_width + thread_group_size - 1) / thread_group_size;
        const uint32_t dispatch_y = (scaled_height + thread_group_size - 1) / thread_group_size;
        const uint32_t dispatch_z = (scaled_depth + thread_group_size - 1) / thread_group_size;

        dispatch(dispatch_x, dispatch_y, dispatch_z);
    }

    namespace
    {
        uint32_t descriptor_slot_unshifted(const RHI_Descriptor& descriptor)
        {
            switch (descriptor.type)
            {
            case RHI_Descriptor_Type::Image:
            case RHI_Descriptor_Type::AccelerationStructure:
                return descriptor.slot - rhi_shader_register_shift_t;
            case RHI_Descriptor_Type::TextureStorage:
                return descriptor.slot - rhi_shader_register_shift_u;
            case RHI_Descriptor_Type::ConstantBuffer:
                return descriptor.slot - rhi_shader_register_shift_b;
            case RHI_Descriptor_Type::StructuredBuffer:
                if (descriptor.slot >= rhi_shader_register_shift_t)
                {
                    return descriptor.slot - rhi_shader_register_shift_t;
                }
                return descriptor.slot - rhi_shader_register_shift_u;
            default:
                return descriptor.slot;
            }
        }

        bool find_descriptor(const RHI_PipelineState& pso, const char* name, uint32_t& slot, RHI_Descriptor_Type& type)
        {
            if (!name)
            {
                return false;
            }

            for (RHI_Shader* shader : pso.shaders)
            {
                if (shader && shader->FindDescriptor(name, slot, type))
                {
                    return true;
                }
            }

            return false;
        }
    }

    void RHI_CommandList::set_texture(const char* name, RHI_Texture* texture, const uint32_t mip_index, uint32_t mip_range, const uint32_t array_layer)
    {
        uint32_t slot = 0;
        RHI_Descriptor_Type type = RHI_Descriptor_Type::Max;
        if (!find_descriptor(m_pso, name, slot, type))
        {
            return;
        }

        if (type != RHI_Descriptor_Type::Image && type != RHI_Descriptor_Type::TextureStorage)
        {
            return;
        }

        const bool uav = type == RHI_Descriptor_Type::TextureStorage;
        set_texture(slot, texture, mip_index, mip_range, uav, array_layer);
    }

    void RHI_CommandList::set_buffer(const char* name, RHI_Buffer* buffer)
    {
        uint32_t slot = 0;
        RHI_Descriptor_Type type = RHI_Descriptor_Type::Max;
        if (!find_descriptor(m_pso, name, slot, type) || type != RHI_Descriptor_Type::StructuredBuffer)
        {
            return;
        }

        set_buffer(slot, buffer);
    }

    void RHI_CommandList::set_constant_buffer(const char* name, RHI_Buffer* constant_buffer)
    {
        uint32_t slot = 0;
        RHI_Descriptor_Type type = RHI_Descriptor_Type::Max;
        if (!find_descriptor(m_pso, name, slot, type) || type != RHI_Descriptor_Type::ConstantBuffer)
        {
            return;
        }

        set_constant_buffer(slot, constant_buffer);
    }

    void RHI_CommandList::set_acceleration_structure(const char* name, RHI_AccelerationStructure* tlas)
    {
        uint32_t slot = 0;
        RHI_Descriptor_Type type = RHI_Descriptor_Type::Max;
        if (!find_descriptor(m_pso, name, slot, type) || type != RHI_Descriptor_Type::AccelerationStructure)
        {
            return;
        }

        set_acceleration_structure(slot, tlas);
    }

    void RHI_CommandList::reset_pass(const char* name)
    {
        CommitPendingClear();
        ResetPassState();
        m_pso_pending          = RHI_PipelineState();
        m_pso_pending.name     = name;
        m_pipeline_state_dirty = name != nullptr;
        m_pass_boundary        = true;
    }

    bool RHI_CommandList::IsPendingPipelineReady() const
    {
        for (RHI_Shader* shader : m_pso_pending.shaders)
        {
            if (shader && !shader->IsCompiled())
                return false;
        }
        if (m_pso_pending.IsCompute())
        {
            RHI_Shader* shader = m_pso_pending.shaders[static_cast<uint32_t>(RHI_Shader_Type::Compute)];
            return shader && shader->IsCompiled();
        }

        if (m_pso_pending.IsRayTracing())
        {
            RHI_Shader* raygen = m_pso_pending.shaders[static_cast<uint32_t>(RHI_Shader_Type::RayGeneration)];
            RHI_Shader* miss = m_pso_pending.shaders[static_cast<uint32_t>(RHI_Shader_Type::RayMiss)];
            RHI_Shader* hit = m_pso_pending.shaders[static_cast<uint32_t>(RHI_Shader_Type::RayHit)];
            return raygen && raygen->IsCompiled()
                && miss && miss->IsCompiled()
                && hit && hit->IsCompiled();
        }

        if (m_pso_pending.IsGraphics())
        {
            const bool has_target =
                m_pso_pending.render_target_color_textures[0]
                || m_pso_pending.render_target_depth_texture
                || m_pso_pending.render_target_swapchain;
            RHI_Shader* vs = m_pso_pending.shaders[static_cast<uint32_t>(RHI_Shader_Type::Vertex)];
            RHI_Shader* ms = m_pso_pending.shaders[static_cast<uint32_t>(RHI_Shader_Type::MeshShader)];
            const bool has_compiled_shader =
                (vs && vs->IsCompiled()) || (ms && ms->IsCompiled());
            return has_target && has_compiled_shader;
        }

        return false;
    }

    void RHI_CommandList::PreparePipelineState(RHI_PipelineState& pso)
    {
        SP_ASSERT(m_state == RHI_CommandListState::Recording);
        pso.Prepare();
        ResetTrackedBindings();
        if (!pso.IsGraphics())
            return;

        // A PSO can be shared by different views. Decide whether to continue
        // loading each attachment from the actual targets and layer.
        const bool same_pass = m_pso.shaders[RHI_Shader_Type::Vertex] &&
            m_pso.shaders[RHI_Shader_Type::Vertex] == pso.shaders[RHI_Shader_Type::Vertex] &&
            m_pso.render_target_array_index == pso.render_target_array_index &&
            m_pso.is_multiview == pso.is_multiview;
        m_load_depth_render_target = same_pass && pso.render_target_depth_texture == m_pso.render_target_depth_texture;
        for (uint32_t i = 0; i < rhi_max_render_target_count; ++i)
        {
            m_load_color_render_targets[i] = same_pass && pso.render_target_color_textures[i] == m_pso.render_target_color_textures[i];
        }
        if (pso.render_target_swapchain)
            m_load_color_render_targets[0] = same_pass && pso.render_target_swapchain == m_pso.render_target_swapchain;
    }

    void RHI_CommandList::TryBindPendingPipeline()
    {
        if (!m_pipeline_state_dirty)
            return;
        if (!IsPendingPipelineReady())
        {
            m_pipeline = nullptr;
            return;
        }
        if (m_pending_cull_mode != RHI_CullMode::Max)
            m_pso_pending.cull_mode = m_pending_cull_mode;

        // an unnamed pass takes the name of its first shader
        if (!m_pso_pending.name)
        {
            for (RHI_Shader* shader : m_pso_pending.shaders)
            {
                if (shader)
                {
                    m_pso_pending.name = shader->GetObjectName().c_str();
                    break;
                }
            }
        }

        // indirect argument reads are tracked right before the draw that binds the pipeline
        const auto buffers_read = m_tracked_buffers_read;

        m_binding_replay = true;
        set_pipeline_state(m_pso_pending);
        m_tracked_buffers_read = buffers_read;
        if (!m_pipeline)
        {
            m_binding_replay = false;
            return;
        }
        m_resources_dirty      = true;

        for (const RHI_Pass_Binding& binding : m_pass_bindings)
        {
            ApplyBinding(binding);
        }

        if (m_pending_viewport_set)
        {
            set_viewport(m_pending_viewport);
            m_pending_viewport_set = false;
        }

        if (m_pending_scissor_set)
        {
            set_scissor_rectangle(math::Rectangle(m_pending_scissor[0], m_pending_scissor[1], m_pending_scissor[2], m_pending_scissor[3]));
            m_pending_scissor_set = false;
        }

        if (m_pending_cull_mode != RHI_CullMode::Max)
        {
            set_cull_mode(m_pending_cull_mode);
            m_pending_cull_mode = RHI_CullMode::Max;
        }

        if (m_pending_push_size != 0)
        {
            push_constants(m_pending_push_offset, m_pending_push_size, m_pending_push_constants.data());
            m_pending_push_size = 0;
        }
        m_binding_replay = false;
    }

    void RHI_CommandList::CommitPendingClear()
    {
        // a graphics pipeline that clears its targets must clear them even when nothing is drawn
        if (m_pipeline_state_dirty && m_pso_pending.IsGraphics() && m_pso_pending.HasClearValues())
        {
            TryBindPendingPipeline();
        }
    }

    void RHI_CommandList::ResetPassState()
    {
        m_pass_bindings.clear();
        m_pending_viewport_set = false;
        m_pending_scissor_set  = false;
        m_pending_cull_mode    = RHI_CullMode::Max;
        m_pending_push_size    = 0;
    }

    void RHI_CommandList::Bind(const RHI_Pass_Binding& binding)
    {
        // bindings made while a pipeline binds (standard resources) belong to that pipeline, not to the pass
        if (!m_binding_replay)
        {
            auto same_target = [&binding](const RHI_Pass_Binding& other)
            {
                if (other.kind != binding.kind || other.uav != binding.uav)
                {
                    return false;
                }
                if (other.name || binding.name)
                {
                    return other.name && binding.name && strcmp(other.name, binding.name) == 0;
                }
                return other.slot == binding.slot;
            };

            auto it = find_if(m_pass_bindings.begin(), m_pass_bindings.end(), same_target);
            if (it != m_pass_bindings.end())
            {
                m_pass_bindings.erase(it);
            }
            m_pass_bindings.push_back(binding);
        }

        if (m_binding_replay || IsPipelineBound())
        {
            ApplyBinding(binding);
        }
    }

    void RHI_CommandList::ApplyBinding(const RHI_Pass_Binding& binding)
    {
        switch (binding.kind)
        {
        case RHI_Pass_Binding::Kind::Texture:
        {
            RHI_Texture* texture = static_cast<RHI_Texture*>(binding.resource);
            if (binding.name)
            {
                set_texture(binding.name, texture, binding.mip_index, binding.mip_range, binding.array_layer);
            }
            else
            {
                set_texture(binding.slot, texture, binding.mip_index, binding.mip_range, binding.uav, binding.array_layer);
            }
            break;
        }
        case RHI_Pass_Binding::Kind::Buffer:
        {
            RHI_Buffer* buffer = static_cast<RHI_Buffer*>(binding.resource);
            if (binding.name)
            {
                set_buffer(binding.name, buffer);
            }
            else
            {
                set_buffer(binding.slot, buffer);
            }
            break;
        }
        case RHI_Pass_Binding::Kind::ConstantBuffer:
        {
            RHI_Buffer* buffer = static_cast<RHI_Buffer*>(binding.resource);
            if (binding.name)
            {
                set_constant_buffer(binding.name, buffer);
            }
            else
            {
                set_constant_buffer(binding.slot, buffer);
            }
            break;
        }
        case RHI_Pass_Binding::Kind::AccelerationStructure:
        {
            RHI_AccelerationStructure* tlas = static_cast<RHI_AccelerationStructure*>(binding.resource);
            if (binding.name)
            {
                set_acceleration_structure(binding.name, tlas);
            }
            else
            {
                set_acceleration_structure(binding.slot, tlas);
            }
            break;
        }
        }
    }

    void RHI_CommandList::PrepareDispatch()
    {
        TryBindPendingPipeline();
        if (!m_pipeline)
        {
            return;
        }
        if (m_pso.use_standard_resources && m_push_constant_size == 0)
        {
            uint32_t size = 0;
            if (const void* data = RHI_Device::GetDefaultPushConstants(size))
            {
                push_constants(0, size, data);
            }
        }
    }

    bool RHI_CommandList::IsPipelineReady()
    {
        return RHI_Device::Cmd()->IsPipelineBound();
    }

    void RHI_CommandList::BeginPass(const char* name, const bool gpu_timing)
    {
        // a pass can outlive the list it began on (submit and rebind mid pass), the stack remembers where it started
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        SP_ASSERT(cmd_list != nullptr);
        cmd_list->CommitPendingClear();
        cmd_list->begin_timeblock(name, true, gpu_timing);
        timeblock_cmd_lists.push(cmd_list);
        cmd_list->reset_pass(name);
    }

    void RHI_CommandList::EndPass()
    {
        SP_ASSERT(!timeblock_cmd_lists.empty());
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        if (cmd_list)
        {
            cmd_list->CommitPendingClear();
            cmd_list->reset_pass(nullptr);
        }

        RHI_CommandList* cmd_list_begin = timeblock_cmd_lists.top();
        timeblock_cmd_lists.pop();
        cmd_list_begin->end_timeblock();
    }

    void RHI_CommandList::SetPassName(const char* name)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.name = name;
    }

    void RHI_CommandList::SetShader(RHI_Shader* shader, const char* name)
    {
        SP_ASSERT(shader != nullptr);
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        RHI_PipelineState& pso    = cmd_list->m_pso_pending;

        // a compute shader is a whole pipeline on its own, so it starts from a clean state
        const RHI_Shader_Type stage = shader->GetShaderStage();
        if (stage == RHI_Shader_Type::Compute)
        {
            cmd_list->CommitPendingClear();
            const char* keep_name = name ? name : pso.name;
            pso      = RHI_PipelineState();
            pso.name = keep_name;
        }
        else if (name)
        {
            pso.name = name;
        }

        pso.shaders[static_cast<uint32_t>(stage)] = shader;
        cmd_list->m_pipeline_state_dirty          = true;
    }

    void RHI_CommandList::SetShaders(RHI_Shader* shader_a, RHI_Shader* shader_b, RHI_Shader* shader_c, RHI_Shader* shader_d)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.shaders.fill(nullptr);
        cmd_list->m_pipeline_state_dirty = true;
        for (RHI_Shader* shader : { shader_a, shader_b, shader_c, shader_d })
        {
            if (shader)
            {
                SetShader(shader);
            }
        }
    }

    void RHI_CommandList::SetColorTarget(RHI_Texture* texture, const Color& clear_color)
    {
        SetColorTargets(texture);
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.clear_color[0] = clear_color;
    }

    void RHI_CommandList::SetColorTargets(
        RHI_Texture* t0,
        RHI_Texture* t1,
        RHI_Texture* t2,
        RHI_Texture* t3,
        RHI_Texture* t4,
        RHI_Texture* t5,
        RHI_Texture* t6,
        RHI_Texture* t7
    )
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        const bool had_target = cmd_list->m_pso_pending.render_target_swapchain != nullptr ||
            std::any_of(cmd_list->m_pso_pending.render_target_color_textures.begin(), cmd_list->m_pso_pending.render_target_color_textures.end(), [](RHI_Texture* t) { return t != nullptr; });
        if (had_target)
        {
            cmd_list->CommitPendingClear();
        }
        cmd_list->m_pso_pending.SetColorTargets(t0, t1, t2, t3, t4, t5, t6, t7);
        cmd_list->m_pipeline_state_dirty = true;
    }

    void RHI_CommandList::SetDepthTarget(RHI_Texture* texture, const float clear_depth)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        if (cmd_list->m_pso_pending.render_target_depth_texture != nullptr)
        {
            cmd_list->CommitPendingClear();
        }
        cmd_list->m_pso_pending.SetDepthTarget(texture);
        cmd_list->m_pso_pending.clear_depth = clear_depth;
        cmd_list->m_pipeline_state_dirty    = true;
    }

    void RHI_CommandList::SetSwapChain(RHI_SwapChain* swapchain, const Color& clear_color)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        const bool had_target = cmd_list->m_pso_pending.render_target_swapchain != nullptr ||
            std::any_of(cmd_list->m_pso_pending.render_target_color_textures.begin(), cmd_list->m_pso_pending.render_target_color_textures.end(), [](RHI_Texture* t) { return t != nullptr; });
        if (had_target)
        {
            cmd_list->CommitPendingClear();
        }
        cmd_list->m_pso_pending.render_target_color_textures.fill(nullptr);
        cmd_list->m_pso_pending.render_target_swapchain = swapchain;
        cmd_list->m_pso_pending.clear_color[0]          = clear_color;
        cmd_list->m_pipeline_state_dirty                = true;
    }

    void RHI_CommandList::SetBlend(RHI_BlendMode mode)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.blend_mode = mode;
        cmd_list->m_pipeline_state_dirty   = true;
    }

    void RHI_CommandList::SetRasterizer(RHI_RasterizerMode mode)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.rasterizer_mode = mode;
        cmd_list->m_pipeline_state_dirty        = true;
    }

    void RHI_CommandList::SetDepth(RHI_DepthMode mode)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.depth_mode = mode;
        cmd_list->m_pipeline_state_dirty   = true;
    }

    void RHI_CommandList::SetPrimitiveTopology(RHI_PrimitiveTopology topology)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.primitive_topology = topology;
        cmd_list->m_pipeline_state_dirty           = true;
    }

    void RHI_CommandList::SetClearColor(const Color& color)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        for (uint32_t i = 0; i < rhi_max_render_target_count; i++)
        {
            if (cmd_list->m_pso_pending.render_target_color_textures[i] || (i == 0 && cmd_list->m_pso_pending.render_target_swapchain))
            {
                cmd_list->m_pso_pending.clear_color[i] = color;
            }
        }
        cmd_list->m_pipeline_state_dirty = true;
    }

    void RHI_CommandList::SetClearColor(uint32_t index, const Color& color)
    {
        SP_ASSERT(index < rhi_max_render_target_count);
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.clear_color[index] = color;
        cmd_list->m_pipeline_state_dirty           = true;
    }

    void RHI_CommandList::SetClearDepth(float depth)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.clear_depth = depth;
        cmd_list->m_pipeline_state_dirty    = true;
    }

    void RHI_CommandList::SetVrsTexture(RHI_Texture* texture)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.vrs_input_texture = texture;
        cmd_list->m_pipeline_state_dirty          = true;
    }

    void RHI_CommandList::SetResolutionScale(bool enabled)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.resolution_scale = enabled;
        cmd_list->m_pipeline_state_dirty         = true;
    }

    void RHI_CommandList::SetMultiview(bool enabled)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.is_multiview = enabled;
        cmd_list->m_pipeline_state_dirty     = true;
    }

    void RHI_CommandList::SetArrayIndex(uint32_t index)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.render_target_array_index = index;
        cmd_list->m_pipeline_state_dirty                  = true;
    }

    void RHI_CommandList::SetUseStandardResources(bool enabled)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->m_pso_pending.use_standard_resources = enabled;
        cmd_list->m_pipeline_state_dirty               = true;
    }

    void RHI_CommandList::ClearTexture(RHI_Texture* texture, const Color& clear_color, const float clear_depth, const uint32_t clear_stencil)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->CommitPendingClear();
        cmd_list->clear_texture(texture, clear_color, clear_depth, clear_stencil);
    }

    void RHI_CommandList::Draw(const uint32_t vertex_count, const uint32_t vertex_start_index)
    {
        RHI_Device::Cmd()->draw(vertex_count, vertex_start_index);
    }

    void RHI_CommandList::DrawIndexed(const uint32_t index_count, const uint32_t index_offset, const uint32_t vertex_offset, const uint32_t instance_index, const uint32_t instance_count)
    {
        RHI_Device::Cmd()->draw_indexed(index_count, index_offset, vertex_offset, instance_index, instance_count);
    }

    void RHI_CommandList::DrawIndexedIndirect(RHI_Buffer* args_buffer, const uint32_t args_offset, const uint32_t draw_count)
    {
        RHI_Device::Cmd()->draw_indexed_indirect(args_buffer, args_offset, draw_count);
    }

    void RHI_CommandList::DrawIndirect(RHI_Buffer* args_buffer, const uint32_t args_offset)
    {
        RHI_Device::Cmd()->draw_indirect(args_buffer, args_offset);
    }

    void RHI_CommandList::DrawMeshTasksIndirect(RHI_Buffer* args_buffer, const uint32_t args_offset)
    {
        RHI_Device::Cmd()->draw_mesh_tasks_indirect(args_buffer, args_offset);
    }

    void RHI_CommandList::Dispatch(uint32_t x, uint32_t y, uint32_t z)
    {
        RHI_Device::Cmd()->dispatch(x, y, z);
    }

    void RHI_CommandList::Dispatch(RHI_Texture* texture, float resolution_scale)
    {
        RHI_Device::Cmd()->dispatch(texture, resolution_scale);
    }

    void RHI_CommandList::DispatchIndirect(RHI_Buffer* args_buffer, const uint32_t args_offset)
    {
        RHI_Device::Cmd()->dispatch_indirect(args_buffer, args_offset);
    }

    void RHI_CommandList::TraceRays(const uint32_t width, const uint32_t height)
    {
        RHI_Device::Cmd()->trace_rays(width, height);
    }

    void RHI_CommandList::Blit(RHI_Texture* source, RHI_Texture* destination, const bool blit_mips, const float source_scaling)
    {
        RHI_Device::Cmd()->blit(source, destination, blit_mips, source_scaling);
    }

    void RHI_CommandList::Blit(RHI_Texture* source, RHI_SwapChain* destination)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->CommitPendingClear();
        cmd_list->blit(source, destination);
    }

    void RHI_CommandList::BlitToArrayLayer(RHI_Texture* source, RHI_Texture* destination, uint32_t dst_layer)
    {
        RHI_Device::Cmd()->blit_to_array_layer(source, destination, dst_layer);
    }

    void RHI_CommandList::BlitToXrSwapchain(RHI_Texture* source)
    {
        RHI_Device::Cmd()->blit_to_xr_swapchain(source);
    }

    void RHI_CommandList::PrepareForPresent(RHI_SwapChain* swapchain)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->CommitPendingClear();
        cmd_list->prepare_for_present(swapchain);
    }

    void RHI_CommandList::PrepareTextureForUpload(RHI_Texture* texture)
    {
        RHI_Device::Cmd()->prepare_texture_for_upload(texture);
    }

    void RHI_CommandList::PrepareTexturesForSampling(const std::array<RHI_Texture*, rhi_max_array_size>* textures)
    {
        RHI_Device::Cmd()->prepare_textures_for_sampling(textures);
    }

    void RHI_CommandList::PrepareTexturesForSampling(const std::vector<std::shared_ptr<RHI_Texture>>& textures)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        for (const auto& texture : textures)
        {
            cmd_list->PrepareTextureForSampling(texture.get());
        }
    }

    void RHI_CommandList::PrepareTextureForCompute(RHI_Texture* texture)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        if (!cmd_list || !texture)
        {
            return;
        }

        cmd_list->EnsureComputeShaderResource(texture, true);
    }

    void RHI_CommandList::PrepareBufferForCompute(RHI_Buffer* buffer)
    {
        RHI_Device::Cmd()->prepare_buffer_for_compute(buffer);
    }

    void RHI_CommandList::PrepareBufferForReadback(RHI_Buffer* buffer)
    {
        RHI_Device::Cmd()->prepare_buffer_for_readback(buffer);
    }

    void RHI_CommandList::PrepareBufferForGraphics(RHI_Buffer* buffer)
    {
        RHI_Device::Cmd()->prepare_buffer_for_graphics(buffer);
    }

    void RHI_CommandList::Copy(RHI_Texture* source, RHI_Texture* destination, const bool blit_mips)
    {
        RHI_Device::Cmd()->copy(source, destination, blit_mips);
    }

    void RHI_CommandList::Copy(RHI_Texture* source, RHI_SwapChain* destination)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->CommitPendingClear();
        cmd_list->copy(source, destination);
    }

    void RHI_CommandList::SetViewport(const RHI_Viewport& viewport)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        if (cmd_list->IsPipelineBound())
        {
            cmd_list->set_viewport(viewport);
            return;
        }
        cmd_list->m_pending_viewport     = viewport;
        cmd_list->m_pending_viewport_set = true;
    }

    void RHI_CommandList::SetScissorRectangle(const math::Rectangle& scissor_rectangle)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        if (cmd_list->IsPipelineBound())
        {
            cmd_list->set_scissor_rectangle(scissor_rectangle);
            return;
        }
        cmd_list->m_pending_scissor     = { scissor_rectangle.x, scissor_rectangle.y, scissor_rectangle.width, scissor_rectangle.height };
        cmd_list->m_pending_scissor_set = true;
    }

    void RHI_CommandList::SetCullMode(const RHI_CullMode cull_mode)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        if (cmd_list->IsPipelineBound())
        {
            cmd_list->set_cull_mode(cull_mode);
            return;
        }
        cmd_list->m_pending_cull_mode = cull_mode;
    }

    void RHI_CommandList::SetBufferVertex(const RHI_Buffer* vertex, RHI_Buffer* instance)
    {
        RHI_Device::Cmd()->set_buffer_vertex(vertex, instance);
    }

    void RHI_CommandList::SetBufferIndex(const RHI_Buffer* buffer)
    {
        RHI_Device::Cmd()->set_buffer_index(buffer);
    }

    void RHI_CommandList::SetBuffer(const uint32_t slot, RHI_Buffer* buffer)
    {
        RHI_Pass_Binding binding;
        binding.kind     = RHI_Pass_Binding::Kind::Buffer;
        binding.slot     = slot;
        binding.resource = buffer;
        RHI_Device::Cmd()->Bind(binding);
    }

    void RHI_CommandList::SetBuffer(const char* name, RHI_Buffer* buffer)
    {
        RHI_Pass_Binding binding;
        binding.kind     = RHI_Pass_Binding::Kind::Buffer;
        binding.name     = name;
        binding.resource = buffer;
        RHI_Device::Cmd()->Bind(binding);
    }

    void RHI_CommandList::SetConstantBuffer(const uint32_t slot, RHI_Buffer* constant_buffer)
    {
        RHI_Pass_Binding binding;
        binding.kind     = RHI_Pass_Binding::Kind::ConstantBuffer;
        binding.slot     = slot;
        binding.resource = constant_buffer;
        RHI_Device::Cmd()->Bind(binding);
    }

    void RHI_CommandList::SetConstantBuffer(const char* name, RHI_Buffer* constant_buffer)
    {
        RHI_Pass_Binding binding;
        binding.kind     = RHI_Pass_Binding::Kind::ConstantBuffer;
        binding.name     = name;
        binding.resource = constant_buffer;
        RHI_Device::Cmd()->Bind(binding);
    }

    void RHI_CommandList::PushConstants(const uint32_t offset, const uint32_t size, const void* data)
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        if (cmd_list->m_binding_replay || cmd_list->IsPipelineBound())
        {
            cmd_list->push_constants(offset, size, data);
            return;
        }
        SP_ASSERT(offset + size <= cmd_list->m_pending_push_constants.size());
        memcpy(cmd_list->m_pending_push_constants.data() + offset, data, size);
        cmd_list->m_pending_push_offset = offset;
        cmd_list->m_pending_push_size   = size;
    }

    void RHI_CommandList::SetTexture(const uint32_t slot, RHI_Texture* texture, const uint32_t mip_index, uint32_t mip_range, const bool uav, const uint32_t array_layer)
    {
        RHI_Pass_Binding binding;
        binding.kind        = RHI_Pass_Binding::Kind::Texture;
        binding.slot        = slot;
        binding.uav         = uav;
        binding.resource    = texture;
        binding.mip_index   = mip_index;
        binding.mip_range   = mip_range;
        binding.array_layer = array_layer;
        RHI_Device::Cmd()->Bind(binding);
    }

    void RHI_CommandList::SetTexture(const char* name, RHI_Texture* texture, const uint32_t mip_index, uint32_t mip_range, const uint32_t array_layer)
    {
        RHI_Pass_Binding binding;
        binding.kind        = RHI_Pass_Binding::Kind::Texture;
        binding.name        = name;
        binding.resource    = texture;
        binding.mip_index   = mip_index;
        binding.mip_range   = mip_range;
        binding.array_layer = array_layer;
        RHI_Device::Cmd()->Bind(binding);
    }

    void RHI_CommandList::SetAccelerationStructure(const uint32_t slot, RHI_AccelerationStructure* tlas)
    {
        RHI_Pass_Binding binding;
        binding.kind     = RHI_Pass_Binding::Kind::AccelerationStructure;
        binding.slot     = slot;
        binding.resource = tlas;
        RHI_Device::Cmd()->Bind(binding);
    }

    void RHI_CommandList::SetAccelerationStructure(const char* name, RHI_AccelerationStructure* tlas)
    {
        RHI_Pass_Binding binding;
        binding.kind     = RHI_Pass_Binding::Kind::AccelerationStructure;
        binding.name     = name;
        binding.resource = tlas;
        RHI_Device::Cmd()->Bind(binding);
    }

    void RHI_CommandList::BeginMarker(const char* name)
    {
        RHI_Device::Cmd()->begin_marker(name);
    }

    void RHI_CommandList::EndMarker()
    {
        RHI_Device::Cmd()->end_marker();
    }

    void RHI_CommandList::WriteGpuBreadcrumb(RHI_Buffer* buffer, uint32_t slot, uint32_t value)
    {
        RHI_Device::Cmd()->write_gpu_breadcrumb(buffer, slot, value);
    }

#if !defined(API_GRAPHICS_D3D12)
    // D3D12 packs all regions into one staging allocation, the other backends stage each run on its own.
    bool RHI_CommandList::UpdateBufferRegions(RHI_Buffer* buffer, const BufferUpdate* regions, uint32_t count)
    {
        if (!buffer || !regions || !count)
            return false;

        // Join small neighbours, large regions already fill a transfer.
        constexpr uint64_t merge_limit = 64u * 1024u;
        thread_local vector<uint8_t> merged;
        for (uint32_t i = 0; i < count; )
        {
            const uint64_t offset = regions[i].offset;
            uint64_t size         = regions[i].size;
            uint32_t end          = i + 1;
            while (end < count && regions[end].offset == offset + size && size + regions[end].size <= merge_limit)
                size += regions[end++].size;

            const void* data = regions[i].data;
            if (end - i > 1)
            {
                merged.clear();
                for (uint32_t j = i; j < end; ++j)
                {
                    const uint8_t* bytes = static_cast<const uint8_t*>(regions[j].data);
                    merged.insert(merged.end(), bytes, bytes + regions[j].size);
                }
                data = merged.data();
            }
            UpdateBuffer(buffer, offset, size, data, false);
            i = end;
        }
        return true;
    }

    RHI_CommandList::BufferUpload::BufferUpload(uint64_t bytes) : size(bytes)
    {
    }

    RHI_CommandList::BufferUpload::~BufferUpload()
    {
    }

    void RHI_CommandList::UploadBufferRegions(RHI_Buffer* buffer, const BufferUpdate* regions, uint32_t count, BufferUpload& upload, uint64_t start)
    {
        SP_ASSERT_MSG(false, "BufferUpload is never mapped on this backend");
    }
#endif

    void RHI_CommandList::UpdateBuffer(RHI_Buffer* buffer, const uint64_t offset, const uint64_t size, const void* data, const bool use_mapped_memory)
    {
        RHI_Device::Cmd()->update_buffer(buffer, offset, size, data, use_mapped_memory);
    }

    void RHI_CommandList::RenderPassEnd()
    {
        RHI_CommandList* cmd_list = RHI_Device::Cmd();
        cmd_list->CommitPendingClear();
        cmd_list->render_pass_end();
    }

    void RHI_CommandList::RestoreAfterExternalPass()
    {
        RHI_Device::Cmd()->restore_after_external_pass();
    }

    void RHI_CommandList::CopyTextureToBuffer(RHI_Texture* source, RHI_Buffer* destination)
    {
        RHI_Device::Cmd()->copy_texture_to_buffer(source, destination);
    }

    void RHI_CommandList::CopyBuffer(RHI_Buffer* source, RHI_Buffer* destination, uint64_t size)
    {
        CopyBufferRegion(source, 0, destination, 0, size);
    }

    void RHI_CommandList::CopyBufferRegion(RHI_Buffer* source, uint64_t source_offset, RHI_Buffer* destination, uint64_t destination_offset, uint64_t size)
    {
        if (!source || !destination || size == 0)
        {
            return;
        }

        const bool immediate      = !RHI_Device::IsRecording();
        RHI_CommandList* cmd_list = immediate ? ImmediateExecutionBegin(RHI_Queue_Type::Graphics) : RHI_Device::Cmd();
        if (!cmd_list)
        {
            return;
        }

        if (source->GetType() != RHI_Buffer_Type::Upload)
        {
            cmd_list->InsertBarrier(RHI_Barrier::buffer_sync(source).from(RHI_Barrier_Scope::All).to(RHI_Barrier_Scope::Transfer));
        }
        if (destination != source && destination->GetType() != RHI_Buffer_Type::Readback)
        {
            cmd_list->InsertBarrier(RHI_Barrier::buffer_sync(destination).from(RHI_Barrier_Scope::All).to(RHI_Barrier_Scope::Transfer));
        }
        cmd_list->FlushBarriers();

        cmd_list->copy_buffer(source, source_offset, destination, destination_offset, size);

        if (destination->GetType() != RHI_Buffer_Type::Readback)
        {
            cmd_list->InsertBarrier(RHI_Barrier::buffer_sync(destination).from(RHI_Barrier_Scope::Transfer).to(RHI_Barrier_Scope::All));
            cmd_list->FlushBarriers();
        }

        if (immediate)
        {
            ImmediateExecutionEnd(cmd_list, false);
        }
    }
}
