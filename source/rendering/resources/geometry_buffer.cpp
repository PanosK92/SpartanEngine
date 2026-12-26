/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================
#include "pch.h"
#include "../../core/stopwatch.h"
#include "geometry_buffer.h"
#include "../renderer.h"
#include <map>
#include "../../geometry/generated_cache.h"
#include "../../geometry/geometry_processing.h"
#include "../../geometry/mesh.h"
#include "../../core/thread_pool.h"
#include "../../world/entity.h"
#include "../../world/world.h"
#include "../../rhi/command_list.h"
#include "../../rhi/buffer.h"
#include "../../rhi/device.h"
#include <algorithm>
#include <mutex>
//===============================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan
{
    namespace
    {
        // the gpu buffers are the only full copy of the world geometry, the cpu keeps just the tail
        // appended since the last upload, meshes own their source data so a full mirror would double it
        template<typename T>
        struct Stream
        {
            vector<T> tail;         // elements [committed, size)
            uint32_t committed = 0; // elements already resident on the gpu
            uint64_t submitted = 0; // byte prefix of the tail copied during a time-sliced world load

            uint64_t pending_bytes() const { return tail.size() * sizeof(T) - submitted; }
            uint64_t gpu_bytes() const { return static_cast<uint64_t>(committed) * sizeof(T) + submitted; }

            uint32_t size() const
            {
                return committed + static_cast<uint32_t>(tail.size());
            }

            void release_tail()
            {
                submitted = 0;
                // a world load pushes gigabytes through the tail, don't keep that capacity around
                constexpr size_t keep_bytes = 4ull * 1024 * 1024;
                if (tail.capacity() * sizeof(T) > keep_bytes)
                {
                    vector<T>().swap(tail);
                }
                else
                {
                    tail.clear();
                }
            }

            void reset()
            {
                vector<T>().swap(tail);
                committed = 0;
                submitted = 0;
            }
        };

        // Micro-indices are meshlet-local byte values on both CPU and GPU.
        // Keep their existing corner offsets and four-byte block alignment.
        Stream<RHI_Vertex_PosTexNorTan> vertices;
        Stream<uint32_t> indices;
        Stream<Sb_MeshletBounds> meshlet_bounds;
        Stream<uint32_t> meshlet_vertices;
        Stream<uint8_t> meshlet_micro_indices;
        Stream<Instance> instances;

        // micro index packing, a corner is a meshlet local vertex id below MESHLET_MAX_VERTICES so a byte is enough
        // every append pads to a multiple of this so a mesh block never straddles a uint and sub-region uploads stay aligned
        constexpr uint32_t micro_indices_per_uint = 4;

        uint32_t packed_micro_count(const uint32_t corner_count)
        {
            return (corner_count + micro_indices_per_uint - 1) / micro_indices_per_uint;
        }

        // gpu buffers
        unique_ptr<RHI_Buffer> vertex_buffer;
        unique_ptr<RHI_Buffer> index_buffer;
        unique_ptr<RHI_Buffer> meshlet_bounds_buffer;
        unique_ptr<RHI_Buffer> meshlet_vertex_buffer;
        unique_ptr<RHI_Buffer> meshlet_micro_index_buffer;
        unique_ptr<RHI_Buffer> instance_buffer;

        // actual gpu buffer element counts, only written after a successful alloc
        uint32_t vertex_capacity         = 0;
        uint32_t index_capacity          = 0;
        uint32_t meshlet_bounds_capacity = 0;
        uint32_t meshlet_vertex_capacity = 0;
        uint32_t meshlet_micro_capacity  = 0;
        uint32_t instance_capacity       = 0;

        // requested floors from Reserve, must not overwrite the gpu sizes above
        uint32_t vertex_reserve         = 0;
        uint32_t index_reserve          = 0;
        uint32_t meshlet_bounds_reserve = 0;
        uint32_t meshlet_vertex_reserve = 0;
        uint32_t meshlet_micro_reserve  = 0;
        uint32_t instance_reserve       = 0;

        bool dirty = false;
        mutex buffer_mutex;

        // committed vertex and index counts mirrored for lock free residency checks from draw preparation threads
        atomic<uint32_t> resident_vertices{0};
        atomic<uint32_t> resident_indices{0};
        atomic<uint32_t> resident_meshlet_bounds{0};
        atomic<uint32_t> resident_meshlet_vertices{0};
        atomic<uint32_t> resident_meshlet_micro{0};

        // hard-cap learned from previous oom failures, prevents retrying ever-larger allocations every frame
        // once set, AppendInstances drops new instances and BuildIfDirty stops attempting to grow past it
        uint32_t instance_capacity_failed_at = 0;

        // logs the oom error exactly once per session so async grass tile arrivals don't spam the same message
        bool oom_logged = false;

        // growth factor applied when allocating gpu buffers
        constexpr float growth_factor = 1.25f;

        uint64_t pending_upload_bytes()
        {
            return vertices.pending_bytes() + indices.pending_bytes() + meshlet_bounds.pending_bytes() +
                meshlet_vertices.pending_bytes() + meshlet_micro_indices.pending_bytes() + instances.pending_bytes();
        }

        constexpr uint64_t upload_chunk_bytes = 16ull * 1024 * 1024;

        uint64_t upload(RHI_Buffer* buffer, const void* data, uint64_t offset, uint64_t size, float budget_ms = 0.0f)
        {
            const Stopwatch timer;
            if (RHI_Device::IsRecording())
            {
                RHI_CommandList::UpdateBuffer(buffer, offset, size, data, false);
            }
            else
            {
                // Each immediate graphics list retains its copy source until its fence completes.
                // Stay inside the staging pool's reusable size so the list ring can recycle it.
                for (uint64_t copied = 0; copied < size; copied += upload_chunk_bytes)
                {
                    buffer->UploadSubRegion(static_cast<const uint8_t*>(data) + copied, offset + copied, min(upload_chunk_bytes, size - copied));
                    if (budget_ms > 0.0f && timer.GetElapsedTimeMs() >= budget_ms)
                    {
                        size = min(size, copied + upload_chunk_bytes);
                        break;
                    }
                }
            }
            if (size >= 64ull * 1024 * 1024)
            {
                const std::string name = buffer->GetObjectName();
                SP_LOG_INFO("Geometry upload '%s': %.1f MB, %.2f ms", name.c_str(),
                    size / (1024.0 * 1024.0), timer.GetElapsedTimeMs());
            }
            return size;
        }

        // deferred uploads for ranges already on the gpu
        //
        // UploadSubRegion on a device local buffer stages and submits an immediate copy, which
        // costs a queue submit and a wait. one skinned character per frame is fine, a crowd is not,
        // so writes are staged per range and the frame flush merges adjacent ones into a handful of copies
        // keyed by first element, rewriting the same range within a frame replaces the staged copy
        // Keep allocation reuse separate from this frame's work. Map iterators stay
        // valid across insertions and all writes and flushes hold buffer_mutex.
        template<typename T>
        struct StagedWrites
        {
            // Keep the size as well as the allocation. Recreating a pose with
            // resize() after clear() would zero every vertex before copying it.
            struct Range
            {
                vector<T> data;
                bool active = false;
                bool retry = false;
                bool deferred = false;
                shared_ptr<RHI_CommandList::BufferUpload> upload;
                uint64_t start = 0, bytes = 0;
            };
            using Ranges = map<uint32_t, Range>;
            Ranges ranges;
            vector<typename Ranges::iterator> active;
            size_t retained = 0;
            bool has_deferred = false;

            // A shorter write must not drop the rest of a longer one that is still waiting at the same address.
            // A refilled slice would keep whatever geometry lived there before.
            void keep_rest(typename Ranges::iterator it, uint32_t count)
            {
                auto pending = [](const Range& range) { return range.upload ? static_cast<size_t>(range.bytes / sizeof(T)) : range.data.size(); };
                const Range& range = it->second;
                const size_t size  = pending(range);
                if (!range.active || size <= count) return;
                const uint32_t end = it->first + static_cast<uint32_t>(size);
                uint32_t first     = it->first + count;
                while (first < end)
                {
                    // what already starts here was written later
                    auto next = ranges.find(first);
                    if (next == ranges.end() || !next->second.active || !pending(next->second)) break;
                    first += static_cast<uint32_t>(pending(next->second));
                }
                if (first >= end) return;
                const T* source = range.upload ? reinterpret_cast<const T*>(static_cast<const uint8_t*>(range.upload->mapped) + range.start) : range.data.data();
                vector<T> rest(source + (first - it->first), source + size);
                begin_write(first).data = move(rest);
            }

            Range& begin_write(uint32_t offset, uint32_t count = UINT32_MAX)
            {
                auto it = ranges.try_emplace(offset).first;
                keep_rest(it, count);
                if (!it->second.active)
                {
                    active.push_back(it);
                    it->second.active = true;
                    retained -= it->second.data.capacity() * sizeof(T);
                }
                it->second.upload.reset();
                it->second.deferred = false;
                return it->second;
            }

            vector<T>& operator[](uint32_t offset) { return begin_write(offset).data; }

            bool empty() const { return active.empty(); }
            uint64_t capacity_bytes() const
            {
                uint64_t bytes = retained + active.capacity() * sizeof(typename Ranges::iterator);
                for (auto it : active) bytes += it->second.data.capacity() * sizeof(T);
                return bytes;
            }

            void clear()
            {
                active.clear();
                ranges.clear();
                retained = 0;
                has_deferred = false;
            }
        };
        StagedWrites<RHI_Vertex_PosTexNorTan> vertex_writes;
        StagedWrites<Instance> instance_writes;
        StagedWrites<uint32_t> index_writes;
        StagedWrites<Sb_MeshletBounds> meshlet_bounds_writes;
        StagedWrites<uint32_t> meshlet_vertex_writes;
        StagedWrites<uint8_t> meshlet_micro_writes;

        // Only animated ranges get history storage; static geometry keeps its compact layout.
        struct VertexHistory
        {
            uint32_t offset = 0;
            uint32_t count = 0;
            uint64_t frame = UINT64_MAX;
            bool gpu_initialized = false;
            vector<RHI_Vertex_PosTexNorTan> pose; // used only until history range is committed on gpu
        };
        struct VertexHistoryCopy
        {
            uint32_t src_offset = 0;
            uint32_t dst_offset = 0;
            uint32_t count = 0;
        };
        map<uint32_t, VertexHistory> vertex_history;
        map<uint32_t, VertexHistoryCopy> vertex_history_copies;
        atomic<uint32_t> first_history_vertex{UINT32_MAX};

        // Ranges deformed this frame, sorted by source offset. Draw preparation queries
        // every draw and LOD, often from several threads, so it must not take buffer_mutex.
        struct HistoryRange
        {
            uint32_t first = 0;
            uint32_t count = 0;
            uint32_t delta = 0;
        };
        vector<HistoryRange> history_snapshot;
        atomic<uint64_t> history_snapshot_frame{UINT64_MAX};

        // writes into whichever side holds the range, the gpu part is staged when staged is given, uploaded right away otherwise
        template<typename T>
        void write(Stream<T>& stream, StagedWrites<T>* staged, RHI_Buffer* buffer, const T* data, uint32_t offset, uint32_t count)
        {
            if (count == 0)
            {
                return;
            }

            const uint32_t end = offset + count;
            if (offset < stream.committed)
            {
                const uint32_t gpu_count = min(end, stream.committed) - offset;
                if (staged)
                {
                    staged->begin_write(offset, gpu_count).data.assign(data, data + gpu_count);
                }
                else if (buffer)
                {
                    buffer->UploadSubRegion(data, static_cast<uint64_t>(offset) * sizeof(T), static_cast<uint64_t>(gpu_count) * sizeof(T));
                }
            }

            if (end > stream.committed)
            {
                const uint32_t first = max(offset, stream.committed);
                // Replay any already submitted tail bytes touched between preparation ticks.
                stream.submitted = min(stream.submitted, static_cast<uint64_t>(first - stream.committed) * sizeof(T));
                memcpy(stream.tail.data() + (first - stream.committed), data + (first - offset), static_cast<size_t>(end - first) * sizeof(T));
            }
        }

        template<typename T>
        void upload_staged(StagedWrites<T>& staged, RHI_Buffer* buffer, const uint32_t committed)
        {
            sort(staged.active.begin(), staged.active.end(), [](const auto& a, const auto& b) { return a->first < b->first; });

            // Record old edits first even if a newer write starts at a lower
            // address. A fresh write to the same key already replaced its data.
            if (staged.has_deferred)
            {
                stable_partition(staged.active.begin(), staged.active.end(), [](const auto& it) { return it->second.deferred; });
                staged.has_deferred = false;
            }
            // Gather disjoint edits straight into one upload allocation. Overlapping
            // writes need a new batch to preserve the original copy ordering.
            if (RHI_Device::IsRecording())
            {
                array<RHI_CommandList::BufferUpdate, 128> batch;
                uint32_t count = 0;
                uint64_t bytes = 0;
                uint64_t source_start = 0;
                RHI_CommandList::BufferUpload* source = nullptr;
                auto submit = [&]()
                {
                    if (source)
                        RHI_CommandList::UploadBufferRegions(buffer, batch.data(), count, *source, source_start);
                    else if (!RHI_CommandList::UpdateBufferRegions(buffer, batch.data(), count))
                    {
                        // CPU ranges are keyed by their first element. Retain only
                        // this batch, never re-submit an in-flight pose allocation.
                        for (uint32_t i = 0; i < count; ++i)
                            staged.ranges.at(static_cast<uint32_t>(batch[i].offset / sizeof(T))).retry = true;
                    }
                };
                for (auto it : staged.active)
                {
                    const auto& [offset, range] = *it;
                    const auto& data = range.data;
                    const uint64_t start = static_cast<uint64_t>(offset) * sizeof(T);
                    const uint64_t size = range.upload ? range.bytes : data.size() * sizeof(T);
                    if (!size || start + size > static_cast<uint64_t>(committed) * sizeof(T)) continue;
                    if (count && (count == batch.size() || bytes + size > upload_chunk_bytes ||
                        source != range.upload.get() || (source && source_start + bytes != range.start) ||
                        start < batch[count - 1].offset + batch[count - 1].size))
                    {
                        submit();
                        count = 0;
                        bytes = 0;
                    }
                    if (!count)
                    {
                        source = range.upload.get();
                        source_start = range.start;
                    }
                    // An upload's source bytes are contiguous within this batch.
                    if (source && count && start == batch[count - 1].offset + batch[count - 1].size)
                        batch[count - 1].size += size;
                    else
                        batch[count++] = {start, size, source ? nullptr : data.data()};
                    bytes += size;
                }
                if (count) submit();
                return;
            }

            vector<T>* merged = nullptr;
            uint32_t merged_offset = 0;
            auto submit = [&]()
            {
                if (merged && !merged->empty())
                    upload(buffer, merged->data(), static_cast<uint64_t>(merged_offset) * sizeof(T), merged->size() * sizeof(T));
            };
            for (auto it : staged.active)
            {
                auto& [offset, range] = *it;
                auto& data = range.data;
                if (data.empty() || offset + data.size() > committed) continue;
                // Coalesce small edits. Large animated sections already fill a transfer
                // on their own, so avoid copying them through another CPU vector.
                constexpr size_t merge_limit = 64u * 1024u;
                if (merged && offset == merged_offset + merged->size() &&
                    (merged->size() + data.size()) * sizeof(T) <= merge_limit)
                {
                    merged->insert(merged->end(), data.begin(), data.end());
                    continue;
                }
                submit();
                merged_offset = offset;
                merged = &data;
            }
            submit();
        }

        template<typename T>
        void flush_staged(StagedWrites<T>& staged, RHI_Buffer* buffer, const uint32_t committed)
        {
            if (staged.empty()) return;
            if (!buffer)
            {
                staged.clear();
                return;
            }

            upload_staged(staged, buffer, committed);

            // Loading can stage an entire island. Bound reusable scratch memory
            // instead of retaining those one-off uploads for the rest of the session.
            constexpr size_t budget = 64ull * 1024 * 1024;
            vector<pair<uint32_t, vector<T>>> retry;
            for (size_t index = 0; index < staged.active.size(); ++index)
            {
                auto it = staged.active[index];
                if (it->second.retry)
                {
                    it->second.retry = false;
                    // A later batch may have replaced part of this failed edit.
                    // Replay only the gaps, including any suffix after an overlap.
                    auto& data = it->second.data;
                    const uint32_t end = it->first + static_cast<uint32_t>(data.size());
                    uint32_t first = it->first;
                    auto keep = [&](uint32_t stop)
                    {
                        if (first >= stop) return;
                        if (first == it->first && stop == end)
                            retry.emplace_back(first, std::move(data));
                        else
                            retry.emplace_back(first, vector<T>(data.begin() + (first - it->first), data.begin() + (stop - it->first)));
                    };
                    for (size_t j = index + 1; j < staged.active.size(); ++j)
                    {
                        auto next = staged.active[j];
                        const auto& range = next->second;
                        if (range.deferred) continue; // retained gaps are disjoint
                        if (next->first >= end) break;
                        const size_t length = range.upload ? range.bytes / sizeof(T) : range.data.size();
                        if (!length || next->first + length > committed) continue;
                        keep(next->first);
                        first = max(first, next->first + static_cast<uint32_t>(length));
                        if (first >= end) break;
                    }
                    keep(end);
                }
                it->second.upload.reset();
                const size_t bytes = it->second.data.capacity() * sizeof(T);
                if (bytes > 16ull * 1024 * 1024 || staged.retained + bytes > budget)
                {
                    staged.ranges.erase(it);
                }
                else
                {
                    staged.retained += bytes;
                    it->second.active = false;
                }
            }
            staged.active.clear();
            for (auto& [offset, data] : retry)
            {
                staged[offset] = std::move(data);
                staged.ranges.at(offset).deferred = true;
            }
            staged.has_deferred = !retry.empty();
        }

        template<typename T>
        bool upload_tail(Stream<T>& stream, RHI_Buffer* buffer, const Stopwatch& slice, float budget_ms)
        {
            if (!stream.tail.empty())
            {
                const float remaining_ms = budget_ms > 0.0f ? budget_ms - slice.GetElapsedTimeMs() : 0.0f;
                if (budget_ms > 0.0f && remaining_ms <= 0.0f) return false;
                const auto* data = reinterpret_cast<const uint8_t*>(stream.tail.data()) + stream.submitted;
                stream.submitted += upload(buffer, data, stream.gpu_bytes(), stream.pending_bytes(), remaining_ms);
                if (stream.pending_bytes()) return false;
            }
            stream.committed = stream.size();
            stream.release_tail();
            return true;
        }

        // Free slices of one stream, merged with their neighbours. The smallest slice that fits is taken first.
        struct FreeSlices
        {
            map<uint32_t, uint32_t> by_offset;
            set<pair<uint32_t, uint32_t>> by_size; // count, offset
            uint64_t total = 0;

            void insert(uint32_t offset, uint32_t count)
            {
                total += count;
                auto next = by_offset.lower_bound(offset);
                if (next != by_offset.end() && offset + count == next->first)
                {
                    count += next->second;
                    by_size.erase({next->second, next->first});
                    next = by_offset.erase(next);
                }
                if (next != by_offset.begin())
                {
                    auto previous = prev(next);
                    if (previous->first + previous->second == offset)
                    {
                        offset = previous->first;
                        count += previous->second;
                        by_size.erase({previous->second, previous->first});
                        by_offset.erase(previous);
                    }
                }
                by_offset.emplace(offset, count);
                by_size.emplace(count, offset);
            }

            bool take(uint32_t count, uint32_t& offset)
            {
                auto found = by_size.lower_bound({count, 0});
                if (count == 0 || found == by_size.end()) return false;
                const uint32_t available = found->first;
                offset = found->second;
                by_offset.erase(offset);
                by_size.erase(found);
                if (available > count)
                {
                    by_offset.emplace(offset + count, available - count);
                    by_size.emplace(available - count, offset + count);
                }
                total -= count;
                return true;
            }

            void clear()
            {
                by_offset.clear();
                by_size.clear();
                total = 0;
            }
        };
        array<FreeSlices, static_cast<size_t>(GeometryAllocation::Stream::Count)> free_slices;
        FreeSlices& free_of(GeometryAllocation::Stream stream) { return free_slices[static_cast<size_t>(stream)]; }

        // Frames in flight, acceleration structure builds and ray hits kept from earlier frames can still read a slice.
        constexpr uint64_t retire_frames = 8;
        struct RetiredSlice
        {
            GeometryAllocation::Stream stream;
            uint32_t offset, count;
            uint64_t frame;
        };
        deque<RetiredSlice> retired;
        atomic<uint32_t> allocation_epoch{1};
        atomic<uint64_t> upload_generation{1};

        void collect_retired()
        {
            const uint64_t frame = Renderer::GetFrameNumber();
            while (!retired.empty() && retired.front().frame + retire_frames < frame)
            {
                const RetiredSlice& slice = retired.front();
                free_of(slice.stream).insert(slice.offset, slice.count);
                retired.pop_front();
            }
        }

        template<typename T>
        shared_ptr<GeometryAllocation> allocate(GeometryAllocation::Stream type, Stream<T>& stream,
            StagedWrites<T>& staged, RHI_Buffer* buffer, const T* data, uint32_t count)
        {
            FreeSlices& slices = free_of(type);
            auto result    = make_shared<GeometryAllocation>();
            result->stream = type;
            result->count  = count;
            result->epoch  = allocation_epoch.load(memory_order_relaxed);
            collect_retired();
            if (slices.take(count, result->offset))
            {
                result->reused = true;
                result->upload = upload_generation.load(memory_order_relaxed);
                write(stream, &staged, buffer, data, result->offset, count);
            }
            else
            {
                result->offset = stream.size();
                stream.tail.insert(stream.tail.end(), data, data + count);
            }
            result->base = result->offset;
            dirty = true;
            return result;
        }

        // growth keeps offsets and contents, the committed range moves gpu side so the cpu never needs it back
        void adopt(unique_ptr<RHI_Buffer>& current, unique_ptr<RHI_Buffer>& replacement, uint64_t committed_bytes)
        {
            if (current && committed_bytes > 0)
            {
                RHI_CommandList::CopyBuffer(current.get(), replacement.get(), committed_bytes);
            }
            current = std::move(replacement);
        }
    }

    GeometryAllocation::~GeometryAllocation()
    {
        if (count == 0 || epoch != allocation_epoch.load(memory_order_acquire)) return;
        lock_guard<mutex> lock(buffer_mutex);
        if (epoch != allocation_epoch.load(memory_order_relaxed)) return;
        const uint64_t frame = Renderer::GetFrameNumber();
        retired.push_back({stream, offset, count, frame});
        if (stream != Stream::Vertices) return;

        // an animated slice also owns the copy of its previous pose
        for (auto it = vertex_history.lower_bound(offset); it != vertex_history.end() && it->first < offset + count;)
        {
            if (it->second.count) retired.push_back({Stream::Vertices, it->second.offset, it->second.count, frame});
            vertex_history_copies.erase(it->first);
            it = vertex_history.erase(it);
            history_snapshot_frame.store(UINT64_MAX, memory_order_release);
        }
    }

    bool GeometryAllocation::IsResident() const
    {
        static const array<const atomic<uint32_t>*, static_cast<size_t>(Stream::Count)> resident = {
            &resident_vertices, &resident_indices, &resident_meshlet_bounds, &resident_meshlet_vertices, &resident_meshlet_micro };
        const uint32_t committed = resident[static_cast<size_t>(stream)]->load(memory_order_acquire);
        return offset + count <= committed && (!reused || upload_generation.load(memory_order_acquire) > upload);
    }

    shared_ptr<GeometryAllocation> GeometryBuffer::AllocateVertices(const RHI_Vertex_PosTexNorTan* data, uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);
        return allocate(GeometryAllocation::Stream::Vertices, vertices, vertex_writes, vertex_buffer.get(), data, count);
    }

    shared_ptr<GeometryAllocation> GeometryBuffer::AllocateIndices(const uint32_t* data, uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);
        return allocate(GeometryAllocation::Stream::Indices, indices, index_writes, index_buffer.get(), data, count);
    }

    shared_ptr<GeometryAllocation> GeometryBuffer::AllocateMeshletBounds(const Sb_MeshletBounds* data, uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);
        return allocate(GeometryAllocation::Stream::MeshletBounds, meshlet_bounds, meshlet_bounds_writes, meshlet_bounds_buffer.get(), data, count);
    }

    shared_ptr<GeometryAllocation> GeometryBuffer::AllocateMeshletVertices(const uint32_t* data, uint32_t count, const uint32_t* packed)
    {
        lock_guard<mutex> lock(buffer_mutex);
        // A reused slice can only start earlier than an appended one, so the end of the stream bounds both.
        const bool compact = packed && uint64_t(meshlet_vertices.size()) * 2 + count <= packed_remap_bit;
        if (!compact && uint64_t(meshlet_vertices.size()) + count > packed_remap_bit)
            throw overflow_error("Meshlet vertex buffer exceeds the 31-bit remap address space");
        auto result = allocate(GeometryAllocation::Stream::MeshletVertices, meshlet_vertices, meshlet_vertex_writes, meshlet_vertex_buffer.get(),
            compact ? packed : data, compact ? (count + 1) / 2 : count);
        if (compact) result->base = packed_remap_bit | (result->offset * 2);
        return result;
    }

    shared_ptr<GeometryAllocation> GeometryBuffer::AllocateMeshletMicroIndices(const uint32_t* data, uint32_t count)
    {
        // whole uints only, so every slice and every remainder of a split slice stays aligned
        vector<uint8_t> bytes(static_cast<size_t>(packed_micro_count(count)) * micro_indices_per_uint, 0u);
        for (uint32_t i = 0; i < count; ++i) bytes[i] = static_cast<uint8_t>(data[i]);
        lock_guard<mutex> lock(buffer_mutex);
        return allocate(GeometryAllocation::Stream::MeshletMicro, meshlet_micro_indices, meshlet_micro_writes, meshlet_micro_index_buffer.get(),
            bytes.data(), static_cast<uint32_t>(bytes.size()));
    }

    shared_ptr<GeometryAllocation> GeometryBuffer::Adopt(GeometryAllocation::Stream stream, uint32_t offset, uint32_t count)
    {
        auto result    = make_shared<GeometryAllocation>();
        result->stream = stream;
        result->offset = offset;
        result->base   = offset;
        result->count  = count;
        result->epoch  = allocation_epoch.load(memory_order_acquire);
        return result;
    }

    uint32_t GeometryBuffer::AppendVertices(const RHI_Vertex_PosTexNorTan* data, uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);

        uint32_t base_offset = vertices.size();
        vertices.tail.insert(vertices.tail.end(), data, data + count);
        dirty = true;

        return base_offset;
    }

    uint32_t GeometryBuffer::AppendIndices(const uint32_t* data, uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);

        uint32_t base_offset = indices.size();
        indices.tail.insert(indices.tail.end(), data, data + count);
        dirty = true;

        return base_offset;
    }

    uint32_t GeometryBuffer::AppendMeshletBounds(const Sb_MeshletBounds* data, uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);

        uint32_t base_offset = meshlet_bounds.size();
        if (count > 0)
        {
            meshlet_bounds.tail.insert(meshlet_bounds.tail.end(), data, data + count);
            dirty = true;
        }

        return base_offset;
    }

    uint32_t GeometryBuffer::AppendMeshletVertices(const uint32_t* data, uint32_t count, const uint32_t* packed)
    {
        lock_guard<mutex> lock(buffer_mutex);

        // Choose the format under the append lock so the last mesh-local index cannot
        // carry into the tag. Large arenas can still use full-width word offsets.
        const uint32_t base_offset = meshlet_vertices.size();
        const bool compact = packed && uint64_t(base_offset) * 2 + count <= packed_remap_bit;
        if (compact)
        {
            data = packed;
            count = (count + 1) / 2;
        }
        else if (uint64_t(base_offset) + count > packed_remap_bit)
        {
            throw overflow_error("Meshlet vertex buffer exceeds the 31-bit remap address space");
        }
        if (count > 0)
        {
            meshlet_vertices.tail.insert(meshlet_vertices.tail.end(), data, data + count);
            dirty = true;
        }

        return compact ? packed_remap_bit | (base_offset * 2) : base_offset;
    }

    uint32_t GeometryBuffer::AppendMeshletMicroIndices(const uint32_t* data, uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);

        uint32_t base_offset = meshlet_micro_indices.size();
        if (count > 0)
        {
            vector<uint8_t>& tail   = meshlet_micro_indices.tail;
            const size_t tail_start = tail.size();
            tail.resize(tail_start + count);
            for (uint32_t i = 0; i < count; ++i)
                tail[tail_start + i] = static_cast<uint8_t>(data[i]);

            // pad so the next block starts on a uint boundary, the padding corners are never indexed by a meshlet
            // committed always ends on a boundary, so aligning the tail aligns the whole stream
            const size_t remainder = tail.size() % micro_indices_per_uint;
            if (remainder != 0)
            {
                tail.resize(tail.size() + (micro_indices_per_uint - remainder), 0u);
            }

            dirty = true;
        }

        return base_offset;
    }

    uint32_t GeometryBuffer::AppendInstances(const Instance* data, uint32_t count, uint32_t capacity)
    {
        lock_guard<mutex> lock(buffer_mutex);

        // seed slot 0 with an identity instance so non-instanced draws can read identity at offset 0
        if (instances.size() == 0)
        {
            instances.tail.push_back(Instance::GetIdentity());
            dirty = true;
        }

        uint32_t base_offset = instances.size();

        // once an instance oom has been seen, refuse all further appends so the cpu vector never grows past the last gpu-resident size
        // also avoids the per-frame rebuild + log spam pattern (every async grass tile arrival would otherwise retry an alloc that already failed)
        if (instance_capacity_failed_at != 0)
        {
            return base_offset;
        }

        if (count > 0)
        {
            // A load appends vegetation in thousands of small patches. Reuse
            // the validated capacity hint, even after an earlier upload freed
            // the CPU tail, without retaining that memory during gameplay.
            if (World::IsPreparing() && instances.tail.empty() && instance_reserve > instances.committed)
                instances.tail.reserve(min<size_t>(instance_reserve - instances.committed, 256ull * 1024 * 1024 / sizeof(Instance)));
            instances.tail.insert(instances.tail.end(), data, data + count);
            // A streaming slot owns room for its largest cell, including after a
            // trip through an empty cell. Only the live prefix is ever drawn.
            if (capacity > count)
                instances.tail.resize(instances.tail.size() + capacity - count);
            dirty = true;
        }

        return base_offset;
    }

    bool GeometryBuffer::UpdateInstances(const Instance* data, uint32_t offset, uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);

        // slot 0 is the shared identity, never a writable range
        if (offset == 0 || count == 0 || offset + count > instances.size())
        {
            return false;
        }

        write(instances, &instance_writes, instance_buffer.get(), data, offset, count);
        return true;
    }

    static void prepare_vertex_write(const RHI_Vertex_PosTexNorTan* data, uint32_t offset, uint32_t count, bool track_motion)
    {
        SP_ASSERT(offset + count <= vertices.size());
        if (track_motion && count > 0)
        {
            VertexHistory& history = vertex_history[offset];
            history_snapshot_frame.store(UINT64_MAX, memory_order_release);
            first_history_vertex.store(min(first_history_vertex.load(memory_order_relaxed), offset), memory_order_release);
            if (history.count != count)
            {
                history.offset = vertices.size();
                history.count = count;
                history.frame = UINT64_MAX;
                history.gpu_initialized = false;
                history.pose.clear();
                vertices.tail.resize(vertices.tail.size() + count);
                dirty = true;
            }

            // Multiple animation/IK updates before a render must retain the last displayed pose.
            const uint64_t frame = Entity::GetTransformHistoryEpoch();
            if (history.frame != frame)
            {
                if (history.gpu_initialized && offset + count <= vertices.committed && history.offset + count <= vertices.committed)
                {
                    // Previous displayed pose is already resident in vertex_buffer at `offset`.
                    // Copy it GPU-to-GPU to `history.offset` before staging overwrites `offset`.
                    vertex_history_copies[offset] = { offset, history.offset, count };
                }
                else if (history.pose.size() == count && history.offset + count <= vertices.committed)
                {
                    // One-time bootstrap upload to GPU history range, then release CPU copy.
                    vertex_writes[history.offset].swap(history.pose);
                    vector<RHI_Vertex_PosTexNorTan>().swap(history.pose);
                    history.gpu_initialized = true;
                }
                else
                {
                    // New history ranges may still straddle the CPU tail.
                    const RHI_Vertex_PosTexNorTan* previous = history.pose.size() == count ? history.pose.data() : data;
                    write(vertices, &vertex_writes, vertex_buffer.get(), previous, history.offset, count);
                    if (history.offset + count <= vertices.committed)
                    {
                        vector<RHI_Vertex_PosTexNorTan>().swap(history.pose);
                        history.gpu_initialized = true;
                    }
                }
                history.frame = frame;
            }
            if (!history.gpu_initialized)
            {
                history.pose.assign(data, data + count);
            }
        }
    }

    void GeometryBuffer::UpdateVertices(const RHI_Vertex_PosTexNorTan* data, uint32_t offset, uint32_t count, bool track_motion)
    {
        lock_guard<mutex> lock(buffer_mutex);
        prepare_vertex_write(data, offset, count, track_motion);
        write(vertices, &vertex_writes, vertex_buffer.get(), data, offset, count);
    }

    void GeometryBuffer::UpdateVertexRanges(span<const VertexUpdate> ranges)
    {
        lock_guard<mutex> lock(buffer_mutex);

        // Skin sections can arrive in material order. Lay out both motion history
        // and the upload in address order so adjacent sections share a GPU copy.
        // Keep the original write order whenever two sections touch the same vertex.
        using Vertex = RHI_Vertex_PosTexNorTan;
        constexpr uint32_t chunk_vertices = 512u * 1024u / sizeof(Vertex);
        struct Copy { Vertex* dst; const Vertex* src; uint32_t count; };
        array<Copy, 128> copies;
        uint64_t total = 0, end = 0;
        bool ordered = true;
        for (const auto& range : ranges)
        {
            if (range.offset < end) ordered = false;
            end = max(end, static_cast<uint64_t>(range.offset) + range.count);
            total += range.count;
        }
        array<VertexUpdate, 128> sorted;
        if (!ordered && ranges.size() <= sorted.size())
        {
            auto last = copy(ranges.begin(), ranges.end(), sorted.begin());
            sort(sorted.begin(), last, [](const auto& a, const auto& b) { return a.offset < b.offset; });
            ordered = adjacent_find(sorted.begin(), last, [](const auto& a, const auto& b)
            {
                return static_cast<uint64_t>(a.offset) + a.count > b.offset;
            }) == last;
            if (ordered) ranges = {sorted.data(), ranges.size()};
        }
        const bool parallel = ordered && end <= vertices.committed && total * sizeof(Vertex) >= 512u * 1024u &&
            ranges.size() + total / chunk_vertices <= copies.size();
        // On large poses skip a complete extra read and write of the skinned
        // vertices. A subsequent write at the same offset supersedes this one.
        shared_ptr<RHI_CommandList::BufferUpload> upload;
        uint64_t cursor = 0;
        if (parallel && vertex_buffer && !RHI_Device::IsDeviceLost())
        {
            upload = make_shared<RHI_CommandList::BufferUpload>(total * sizeof(Vertex));
            if (!upload->mapped) upload.reset();
        }
        uint32_t count = 0;
        for (const auto& range : ranges)
        {
            if (!range.count) continue;
            prepare_vertex_write(range.data, range.offset, range.count, true);
            if (!parallel)
            {
                write(vertices, &vertex_writes, vertex_buffer.get(), range.data, range.offset, range.count);
                continue;
            }
            auto& output = vertex_writes.begin_write(range.offset, range.count);
            Vertex* dst;
            if (upload)
            {
                output.upload = upload;
                output.start = cursor;
                output.bytes = range.count * sizeof(Vertex);
                dst = reinterpret_cast<Vertex*>(static_cast<uint8_t*>(upload->mapped) + cursor);
                cursor += output.bytes;
            }
            else
            {
                output.data.resize(range.count);
                dst = output.data.data();
            }
            for (uint32_t i = 0; i < range.count; i += chunk_vertices)
                copies[count++] = {dst + i, range.data + i, min(chunk_vertices, range.count - i)};
        }
        // All history and vector changes are complete. Workers only copy vertex
        // bytes, and the caller keeps the source pose alive until they finish.
        if (count)
        {
            ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
            {
                for (uint32_t i = first; i < last; ++i)
                    memcpy(copies[i].dst, copies[i].src, copies[i].count * sizeof(Vertex));
            }, count);
        }
    }

    uint32_t GeometryBuffer::GetPreviousVertexOffset(uint32_t offset)
    {
        // Static geometry is appended before the deforming instances. Reject
        // that entire prefix without a mutex or an ordered-map traversal.
        if (offset < first_history_vertex.load(memory_order_acquire)) return 0;
        if (history_snapshot_frame.load(memory_order_acquire) == Entity::GetTransformHistoryEpoch())
        {
            auto it = upper_bound(history_snapshot.begin(), history_snapshot.end(), offset, [](uint32_t value, const HistoryRange& range) { return value < range.first; });
            if (it == history_snapshot.begin()) return 0;
            --it;
            return offset - it->first < it->count ? it->delta : 0;
        }
        lock_guard<mutex> lock(buffer_mutex);
        auto it = vertex_history.upper_bound(offset);
        if (it == vertex_history.begin()) return 0;
        --it;
        const VertexHistory& history = it->second;
        // A paused or throttled animator must not replay its last motion vector.
        if (offset - it->first >= history.count || history.frame != Entity::GetTransformHistoryEpoch()) return 0;
        return history.offset - it->first;
    }

    void GeometryBuffer::SnapshotVertexHistory()
    {
        lock_guard<mutex> lock(buffer_mutex);
        const uint64_t frame = Entity::GetTransformHistoryEpoch();
        history_snapshot.clear();
        for (const auto& [first, history] : vertex_history)
        {
            if (history.frame == frame && history.count > 0)
            {
                history_snapshot.push_back({ first, history.count, history.offset - first });
            }
        }
        history_snapshot_frame.store(frame, memory_order_release);
    }

    void GeometryBuffer::UpdateIndices(const uint32_t* data, const uint32_t offset, const uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);

        SP_ASSERT(offset + count <= indices.size());
        write(indices, &index_writes, index_buffer.get(), data, offset, count);
    }

    void GeometryBuffer::UpdateMeshletBounds(const Sb_MeshletBounds* data, const uint32_t offset, const uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);

        SP_ASSERT(offset + count <= meshlet_bounds.size());
        write(meshlet_bounds, &meshlet_bounds_writes, meshlet_bounds_buffer.get(), data, offset, count);
    }

    void GeometryBuffer::UpdateMeshletVertices(const uint32_t* data, const uint32_t offset, const uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);

        SP_ASSERT(offset + count <= meshlet_vertices.size());
        write(meshlet_vertices, &meshlet_vertex_writes, meshlet_vertex_buffer.get(), data, offset, count);
    }

    void GeometryBuffer::UpdateMeshletMicroIndices(const uint32_t* data, const uint32_t offset, const uint32_t count)
    {
        lock_guard<mutex> lock(buffer_mutex);

        SP_ASSERT(offset + count <= meshlet_micro_indices.size());
        if (count == 0)
        {
            return;
        }

        // callers rewrite whole mesh blocks, which start on a uint and own the zero padding up to the next one
        SP_ASSERT(offset % micro_indices_per_uint == 0);
        const uint32_t padded_count = min(packed_micro_count(count) * micro_indices_per_uint, meshlet_micro_indices.size() - offset);
        vector<uint8_t> bytes(padded_count, 0u);
        for (uint32_t i = 0; i < count; ++i)
            bytes[i] = static_cast<uint8_t>(data[i]);

        write(meshlet_micro_indices, &meshlet_micro_writes, meshlet_micro_index_buffer.get(), bytes.data(), offset, padded_count);
    }

    namespace
    {
        // Vertices and remaps vary with vertex sharing. Recycle their slices
        // independently so every topology slot can accept any page size.
        struct PageVertexPool
        {
            uint32_t capacity;
            uint32_t allocated = 0;
            vector<pair<uint32_t, uint32_t>> available = {};

            void upload(GeometryPage& page, ResidentGeometryPage& address)
            {
                if (available.empty())
                {
                    page.vertices.resize(capacity);
                    page.remaps.resize(capacity);
                    address.vertices = GeometryBuffer::AppendVertices(page.vertices.data(), capacity);
                    address.remaps = GeometryBuffer::AppendMeshletVertices(page.remaps.data(), capacity);
                    ++allocated;
                }
                else
                {
                    address.vertices = available.back().first;
                    address.remaps = available.back().second;
                    available.pop_back();
                    GeometryBuffer::UpdateVertices(page.vertices.data(), address.vertices, address.vertex_count);
                    GeometryBuffer::UpdateMeshletVertices(page.remaps.data(), address.remaps, static_cast<uint32_t>(page.remaps.size()));
                }
            }
        };
        PageVertexPool regular_pages{448};
        PageVertexPool medium_pages{800};
        PageVertexPool large_pages{GeometryPage::max_corners};

        // Dense foliage and road details often need the middle size. Reserve
        // a quarter of the pool for those and a further 1/32 for full-size
        // slices. All three pools can append more slices on demand.
        uint32_t page_vertex_reserve(uint32_t slots)
        {
            return slots * regular_pages.capacity + ((slots + 3) / 4) * medium_pages.capacity +
                ((slots + 31) / 32) * large_pages.capacity;
        }

        uint32_t allocated_page_vertices()
        {
            return regular_pages.allocated * regular_pages.capacity + medium_pages.allocated * medium_pages.capacity +
                large_pages.allocated * large_pages.capacity;
        }

        // One atomic stamp per page, shared by parallel view/instance selection.
        // Keep the worst projected error across all requests in the same frame.
        struct PageUse
        {
            uint32_t frame;
            float error;
        };
        static_assert(atomic<PageUse>::is_always_lock_free);

        struct GeometryPageSlot
        {
            shared_ptr<const GeometryPageSource> source;
            shared_ptr<GeometryPage> decoded;
            future<void> read;
            ResidentGeometryPage address = {};
            atomic<PageUse> last_use{PageUse{0, 0.0f}};
            PageVertexPool* vertex_pool = nullptr;
            bool topology_allocated = false;
            bool failed = false;

            GeometryPageSlot() = default;
            GeometryPageSlot(GeometryPageSlot&& other) noexcept
                : source(move(other.source))
                , decoded(move(other.decoded))
                , read(move(other.read))
                , address(other.address)
                , last_use(other.last_use.load(memory_order_relaxed))
                , vertex_pool(other.vertex_pool)
                , topology_allocated(other.topology_allocated)
                , failed(other.failed)
            {
            }
            GeometryPageSlot& operator=(GeometryPageSlot&& other) noexcept
            {
                if (this != &other)
                {
                    source = move(other.source);
                    decoded = move(other.decoded);
                    read = move(other.read);
                    address = other.address;
                    last_use.store(other.last_use.load(memory_order_relaxed), memory_order_relaxed);
                    topology_allocated = other.topology_allocated;
                    vertex_pool = other.vertex_pool;
                    failed = other.failed;
                }
                return *this;
            }
        };
        // One pool shared by all cameras. Only the render thread mutates the slots.
        TConsoleVar<float> page_budget("r.geometry_page_budget", 8192.0f, "Maximum active streamed geometry pages; pool storage is reclaimed on world unload");
        constexpr size_t geometry_reads_in_flight = 16;
        constexpr size_t warmup_reads_in_flight = 256;
        // Reserve the generator's worst case for a full page (25 meshlets for 512 triangles).
        const uint32_t page_meshlet_capacity = static_cast<uint32_t>(geometry_processing::meshlet_count_bound(GeometryPage::max_corners));
        vector<GeometryPageSlot> page_slots;
        struct PageRequest
        {
            shared_ptr<const GeometryPageSource> source;
            float error;
        };
        vector<PageRequest> page_requests;
        vector<uint32_t> pending_read_slots;
        size_t pending_page_reads = 0;
        uint32_t resident_page_count = 0;
        uint32_t allocated_page_count = 0;
        atomic<uint32_t> resident_requests_this_frame{0};
        bool page_pool_reserved = false;
        bool building_blas = false;
        string capacity_resources;
        vector<uint32_t> capacity_hint;
        future<void> capacity_write;
        GeometryBuffer::PageStatistics page_statistics;

        void evict_page(GeometryPageSlot& slot)
        {
            slot.source->slot_index = UINT32_MAX;
            slot.source.reset();
            if (slot.vertex_pool)
            {
                slot.vertex_pool->available.emplace_back(slot.address.vertices, slot.address.remaps);
                slot.vertex_pool = nullptr;
                --resident_page_count;
            }
            ++page_statistics.evictions;
        }

        uint64_t cached_frame = 0;
        size_t cached_budget = 6144;
        uint32_t cached_resident_vertices = 0;
        uint32_t cached_resident_indices  = 0;

        size_t effective_page_budget(float requested = page_budget.GetValue())
        {
            static uint64_t cached_vram_mb = 0;
            if (cached_vram_mb == 0)
            {
                cached_vram_mb = RHI_Device::MemoryGetTotalMb();
            }
            const uint64_t total_vram_mb = cached_vram_mb;
            const float max_budget = (total_vram_mb > 0 && total_vram_mb < 10000) ? 4096.0f : ((total_vram_mb >= 14000) ? 12288.0f : 8192.0f);
            // Upgrade legacy 4096/6144 defaults on high-VRAM GPUs to reduce evictions in dense worlds.
            if (requested == 4096.0f || requested == 6144.0f)
            {
                if (total_vram_mb >= 14000)
                {
                    requested = 8192.0f;
                }
                else if (total_vram_mb >= 10000)
                {
                    requested = 6144.0f;
                }
            }
            return static_cast<size_t>(clamp(requested, 1.0f, max_budget));
        }

        uint32_t page_pool_reserve_slots(const size_t budget)
        {
            const uint64_t total_vram_mb = RHI_Device::MemoryGetTotalMb();
            if (total_vram_mb >= 10000)
            {
                return static_cast<uint32_t>(budget);
            }
            if (total_vram_mb >= 6000)
            {
                return static_cast<uint32_t>(budget / 2);
            }
            return 0u;
        }

        // The arena also grows after load, notably when the detailed BLAS meshes arrive.
        // Preserve the remaining pool in each replacement. Evictions reuse their slices.
        void reserve_remaining_pages()
        {
            const uint32_t slots = page_pool_reserve_slots(effective_page_budget());
            const uint32_t remaining = slots - min(slots, allocated_page_count);
            const uint32_t reserved = page_vertex_reserve(slots);
            const uint32_t remaining_vertices = reserved - min(reserved, allocated_page_vertices());
            if (!remaining && !remaining_vertices) return;
            const uint32_t corners = remaining * GeometryPage::max_corners;
            vertex_reserve         = max(vertex_reserve,         vertices.size() + remaining_vertices);
            index_reserve          = max(index_reserve,          indices.size() + corners);
            meshlet_bounds_reserve = max(meshlet_bounds_reserve, meshlet_bounds.size() + remaining * page_meshlet_capacity);
            meshlet_vertex_reserve = max(meshlet_vertex_reserve, meshlet_vertices.size() + remaining_vertices);
            meshlet_micro_reserve  = max(meshlet_micro_reserve,  meshlet_micro_indices.size() + corners);
        }

        vector<uint32_t> static_geometry_counts()
        {
            // The next run adds its own pool budget. Only persist actual non-pool geometry.
            const uint32_t corners = allocated_page_count * GeometryPage::max_corners;
            const uint32_t page_vertices = allocated_page_vertices();
            return {vertices.size() - page_vertices, indices.size() - corners,
                meshlet_bounds.size() - allocated_page_count * page_meshlet_capacity,
                meshlet_vertices.size() - page_vertices, meshlet_micro_indices.size() - corners, instances.size()};
        }

        // Version 2 counts shared scatter transforms once per range.
        constexpr uint64_t capacity_cache_key = 5; // meshes beyond their draw distance are not resident

        void save_capacity(const string& resources, const vector<uint32_t>& counts)
        {
            generated_cache::Save(generated_cache::Path(resources, "geometry_capacity", capacity_cache_key), capacity_cache_key, counts);
        }

        // Keep late geometry learned on a previous run until this run finishes.
        // Interrupted sessions still benefit from any higher counts we observed.
        void record_capacity_growth()
        {
            if (capacity_resources.empty() ||
                (capacity_write.valid() && capacity_write.wait_for(chrono::seconds(0)) != future_status::ready))
                return;

            auto counts = static_geometry_counts();
            for (size_t i = 0; i < capacity_hint.size(); ++i)
                counts[i] = max(counts[i], capacity_hint[i]);
            if (counts == capacity_hint) return;
            capacity_hint = counts;
            capacity_write = ThreadPool::AddTask([resources = capacity_resources, counts = move(counts)]()
            {
                save_capacity(resources, counts);
            });
        }

        size_t find_page_slot(const GeometryPageSource* source)
        {
            if (!source)
            {
                return SIZE_MAX;
            }
            const uint32_t idx = source->slot_index;
            if (idx < page_slots.size() && page_slots[idx].source.get() == source)
            {
                return idx;
            }
            return SIZE_MAX;
        }
    }

    static uint32_t select_pages_impl(const GeometryCluster& cluster, float density, ResidentGeometryPage* pages, float* errors, vector<GeometryBuffer::GeometryPageRequest>* local_requests)
    {
        const float projected_error = cluster.error * density;
        if (cluster.refinements.empty() || projected_error <= 1.0f) return 0;
        size_t choice = 0;
        while (choice + 1 < cluster.refinements.size() && cluster.refinements[choice + 1].error * density <= 1.0f) ++choice;
        const uint32_t frame = static_cast<uint32_t>(cached_frame);
        const size_t budget  = cached_budget;
        auto mark_used = [frame](GeometryPageSlot& slot, float priority)
        {
            PageUse use = slot.last_use.load(memory_order_relaxed);
            while (use.frame != frame || priority > use.error)
            {
                if (slot.last_use.compare_exchange_weak(use, PageUse{frame, priority}, memory_order_relaxed))
                {
                    if (priority > 0.0f && (use.frame != frame || use.error == 0.0f))
                        resident_requests_this_frame.fetch_add(1, memory_order_relaxed);
                    break;
                }
            }
        };

        // Walk from the root towards the requested detail. Only a drawable page
        // reduces the screen-space error that the next refinement would replace.
        float priority = projected_error;
        GeometryPageSlot* fallback = nullptr;
        uint32_t count = 0;
        for (size_t i = cluster.refinements.size(); i-- > choice; )
        {
            const auto& level = cluster.refinements[i];
            const size_t slot_idx = find_page_slot(level.page.get());
            const bool want_request = (i == choice || errors);
            if (slot_idx != SIZE_MAX && slot_idx < budget)
            {
                auto& slot = page_slots[slot_idx];
                if (!slot.failed)
                {
                    if (want_request) mark_used(slot, priority);
                    if (!slot.vertex_pool ||
                        slot.address.vertices + slot.address.vertex_count > cached_resident_vertices ||
                        slot.address.indices + GeometryPage::max_corners > cached_resident_indices) continue;
                    if (errors)
                    {
                        pages[count] = slot.address;
                        errors[count++] = level.error;
                    }
                    else if (i == choice)
                    {
                        pages[0] = slot.address;
                        return 1;
                    }
                    else
                    {
                        fallback = &slot;
                    }
                    priority = level.error * density;
                    continue;
                }
                else if (want_request && frame - slot.last_use.load(memory_order_relaxed).frame < 120)
                {
                    continue;
                }
            }

            if (want_request)
            {
                if (local_requests)
                {
                    local_requests->push_back({ level.page, priority });
                }
                else
                {
                    const size_t index = level.page->request_index;
                    if (index < page_requests.size() && page_requests[index].source.get() == level.page.get())
                        page_requests[index].error = max(page_requests[index].error, priority);
                    else
                    {
                        level.page->request_index = page_requests.size();
                        page_requests.push_back({level.page, priority});
                    }
                }
            }
        }
        if (fallback)
        {
            // Retain the displayed fallback ahead of unused pages, but let the
            // requested refinement replace it even when every slot is visible.
            mark_used(*fallback, 0.0f);
            pages[0] = fallback->address;
            return 1;
        }
        // Instance draws consume the available levels finest first.
        if (count > 1)
        {
            reverse(pages, pages + count);
            reverse(errors, errors + count);
        }
        return count;
    }

    uint32_t GeometryBuffer::SelectInstancePages(const GeometryCluster& cluster, float density, ResidentGeometryPage* pages, float* errors)
    {
        return select_pages_impl(cluster, density, pages, errors, nullptr);
    }

    bool GeometryBuffer::SelectPage(const GeometryCluster& cluster, float density, ResidentGeometryPage& resident)
    {
        return select_pages_impl(cluster, density, &resident, nullptr, nullptr) != 0;
    }

    uint32_t GeometryBuffer::SelectInstancePagesParallel(const GeometryCluster& cluster, float density, ResidentGeometryPage* pages, float* errors, vector<GeometryPageRequest>& pending_requests)
    {
        return select_pages_impl(cluster, density, pages, errors, &pending_requests);
    }

    bool GeometryBuffer::SelectPageParallel(const GeometryCluster& cluster, float density, ResidentGeometryPage& resident, vector<GeometryPageRequest>& pending_requests)
    {
        return select_pages_impl(cluster, density, &resident, nullptr, &pending_requests) != 0;
    }

    void GeometryBuffer::MergePageRequests(const vector<GeometryPageRequest>& pending_requests)
    {
        for (const GeometryPageRequest& req : pending_requests)
        {
            if (!req.source)
            {
                continue;
            }
            const size_t index = req.source->request_index;
            if (index < page_requests.size() && page_requests[index].source.get() == req.source.get())
            {
                page_requests[index].error = max(page_requests[index].error, req.error);
            }
            else
            {
                req.source->request_index = page_requests.size();
                page_requests.push_back({ req.source, req.error });
            }
        }
    }

    GeometryBuffer::PageStatistics GeometryBuffer::GetPageStatistics()
    {
        return page_statistics;
    }

    void GeometryBuffer::UploadReadyPages()
    {
        const bool warming = World::IsWarmingUp();
        const size_t read_limit = warming ? warmup_reads_in_flight : geometry_reads_in_flight;
        // Only transfer ownership at the frame boundary, before any camera records
        // its draws. The graphics queue orders old vertex reads before the copies.
        const uint64_t frame = Renderer::GetFrameNumber();
        const size_t budget = effective_page_budget();
        cached_frame = frame;
        cached_budget = budget;
        cached_resident_vertices = resident_vertices.load(memory_order_acquire);
        cached_resident_indices  = resident_indices.load(memory_order_acquire);
        // A build burst can consume pool space without overflowing the arena. Restore
        // the floor as soon as it finishes, before driving starts requesting new pages.
        const bool building = Renderer::GetBlasStatus().active;
        if (building_blas && !building && page_pool_reserved)
        {
            lock_guard<mutex> lock(buffer_mutex);
            reserve_remaining_pages();
            dirty = true;
        }
        building_blas = building;

        page_statistics.requested = resident_requests_this_frame + static_cast<uint32_t>(page_requests.size());
        resident_requests_this_frame = 0;
        auto& wanted = page_requests;
        if (!pending_read_slots.empty())
        {
            // Pace uploads during rapid camera motion/driving so a burst of ready pages
            // never spikes CPU upload/staging time on a single frame. Iterate only the
            // active in-flight slots rather than scanning the entire 8192-slot pool.
            const uint32_t max_uploads_per_frame = warming ? warmup_reads_in_flight : 8;
            uint32_t uploads_this_frame = 0;
            for (size_t k = 0; k < pending_read_slots.size(); )
            {
                if (uploads_this_frame >= max_uploads_per_frame)
                {
                    break;
                }
                const uint32_t slot_index = pending_read_slots[k];
                if (slot_index >= page_slots.size())
                {
                    pending_read_slots[k] = pending_read_slots.back();
                    pending_read_slots.pop_back();
                    continue;
                }
                auto& slot = page_slots[slot_index];
                if (!slot.read.valid())
                {
                    pending_read_slots[k] = pending_read_slots.back();
                    pending_read_slots.pop_back();
                    continue;
                }
                if (slot.read.wait_for(chrono::seconds(0)) != future_status::ready)
                {
                    ++k;
                    continue;
                }
                pending_read_slots[k] = pending_read_slots.back();
                pending_read_slots.pop_back();
                ++uploads_this_frame;
                try { slot.read.get(); }
                catch (const exception&) { slot.decoded->meshlets.clear(); }
                --pending_page_reads;
                auto data = move(slot.decoded);
                // A page cooked with different meshlet limits must fit before we allocate or reuse a slot.
                if (data->meshlets.empty() || data->meshlets.size() > page_meshlet_capacity)
                {
                    slot.failed = true;
                    SP_LOG_WARNING("Failed to load virtual geometry page, retaining its coarse surface");
                    continue;
                }
                auto& address = slot.address;
                address.vertex_count = static_cast<uint32_t>(data->vertices.size());
                address.meshlet_count = static_cast<uint32_t>(data->meshlets.size());
                address.index_count = static_cast<uint32_t>(data->indices.size());
                if (!slot.topology_allocated)
                {
                    if (!page_pool_reserved)
                    {
                        lock_guard<mutex> lock(buffer_mutex);
                        page_pool_reserved = true;
                        reserve_remaining_pages();
                    }
                    data->indices.resize(GeometryPage::max_corners);
                    data->meshlets.resize(page_meshlet_capacity);
                    data->micro.resize(GeometryPage::max_corners);
                    address.indices = AppendIndices(data->indices.data(), GeometryPage::max_corners);
                    address.meshlets = AppendMeshletBounds(data->meshlets.data(), page_meshlet_capacity);
                    address.micro = AppendMeshletMicroIndices(data->micro.data(), GeometryPage::max_corners);
                    slot.topology_allocated = true;
                    ++allocated_page_count;
                }
                else
                {
                    UpdateIndices(data->indices.data(), address.indices, static_cast<uint32_t>(data->indices.size()));
                    UpdateMeshletBounds(data->meshlets.data(), address.meshlets, address.meshlet_count);
                    UpdateMeshletMicroIndices(data->micro.data(), address.micro, static_cast<uint32_t>(data->micro.size()));
                }
                const size_t required = max(data->vertices.size(), data->remaps.size());
                slot.vertex_pool = required <= regular_pages.capacity ? &regular_pages :
                    required <= medium_pages.capacity ? &medium_pages : &large_pages;
                slot.vertex_pool->upload(*data, address);
                ++resident_page_count;
                ++page_statistics.uploads;
            }
        }
        for (size_t i = budget; i < page_slots.size(); ++i)
        {
            auto& slot = page_slots[i];
            if (!slot.read.valid() && slot.source)
            {
                evict_page(slot);
            }
        }
        if (!wanted.empty() && pending_page_reads < read_limit)
        {
            page_slots.reserve(budget);
            const size_t max_new_reads = read_limit - pending_page_reads;
            // Prefer the highest screen-space error and break ties by content, independent of allocation order.
            const size_t reads = min(wanted.size(), max_new_reads);
            partial_sort(wanted.begin(), wanted.begin() + reads, wanted.end(), [](const PageRequest& a, const PageRequest& b)
            {
                return a.error == b.error ? a.source->checksum < b.source->checksum : a.error > b.error;
            });

            // Prefer unused pages, oldest first. When the visible set itself exceeds
            // the budget, replace its lowest-error pages first. The render thread
            // consumes the previous frame's requests before recording this frame.
            struct Candidate
            {
                size_t index;
                uint32_t age;
                float error;
            };
            auto preferred = [](const Candidate& a, const Candidate& b)
            {
                return a.age != b.age ? a.age > b.age : a.error < b.error;
            };
            array<Candidate, warmup_reads_in_flight> candidates;
            size_t evict_count = 0;
            size_t evict_cursor = 0;
            if (page_slots.size() + reads > budget)
            {
                for (size_t i = 0; i < min(budget, page_slots.size()); ++i)
                {
                    const auto& slot = page_slots[i];
                    if (slot.read.valid()) continue;
                    const PageUse use = slot.last_use.load(memory_order_relaxed);
                    const uint32_t age = slot.source ? static_cast<uint32_t>(frame) - use.frame : UINT32_MAX;
                    if (!age) continue;
                    const Candidate candidate{i, age, use.error};
                    // Only maintain a heap of the few slots we might actually reuse.
                    if (evict_count == reads)
                    {
                        if (!preferred(candidate, candidates.front())) continue;
                        pop_heap(candidates.begin(), candidates.begin() + evict_count, preferred);
                        --evict_count;
                    }
                    candidates[evict_count++] = candidate;
                    push_heap(candidates.begin(), candidates.begin() + evict_count, preferred);
                }
                sort_heap(candidates.begin(), candidates.begin() + evict_count, preferred);
            }

            for (const auto& request : wanted)
            {
                if (pending_page_reads >= read_limit) break;
                const size_t found_idx = find_page_slot(request.source.get());
                if (found_idx != SIZE_MAX)
                {
                    auto& slot = page_slots[found_idx];
                    if (!slot.failed || static_cast<uint32_t>(frame) - slot.last_use.load(memory_order_relaxed).frame < 120) continue;
                    slot.source->slot_index = UINT32_MAX;
                    slot.source.reset();
                }
                size_t index = page_slots.size();
                if (index < budget) page_slots.emplace_back();
                else
                {
                    if (evict_cursor >= evict_count) break;
                    const Candidate& victim = candidates[evict_cursor++];
                    // Require a meaningful improvement to evict an actively requested page.
                    if (victim.age == 1 && request.error <= victim.error * 1.1f) break;
                    index = victim.index;
                }
                auto& slot = page_slots[index];
                if (slot.source)
                {
                    evict_page(slot);
                }
                slot.source = request.source;
                slot.source->slot_index = static_cast<uint32_t>(index);
                slot.last_use.store(PageUse{static_cast<uint32_t>(frame), request.error}, memory_order_relaxed);
                slot.failed = false;
                slot.decoded = make_shared<GeometryPage>();
                slot.read = ThreadPool::AddTask([source = slot.source, page = slot.decoded]()
                {
                    vector<uint8_t> bytes;
                    if (!source->Read(bytes) || !page->Decode(bytes)) page->meshlets.clear();
                });
                pending_read_slots.push_back(static_cast<uint32_t>(index));
                ++pending_page_reads;
            }
        }
        page_statistics.resident = resident_page_count;
        page_statistics.medium_resident = medium_pages.allocated - static_cast<uint32_t>(medium_pages.available.size());
        page_statistics.medium_peak = medium_pages.allocated;
        page_statistics.large_resident = large_pages.allocated - static_cast<uint32_t>(large_pages.available.size());
        page_statistics.large_peak = large_pages.allocated;
        page_statistics.pending = static_cast<uint32_t>(pending_page_reads);
        page_requests.clear();
    }

    bool GeometryBuffer::BuildIfDirty(float upload_budget_ms)
    {
        lock_guard<mutex> lock(buffer_mutex);

        // Flush both deformation and topology edits once per frame. In-place writes
        // do not mark the arena dirty, so these must run before the early out.
        const bool has_staged =
            !vertex_history_copies.empty() || !vertex_writes.empty() || !instance_writes.empty() || !index_writes.empty() ||
            !meshlet_bounds_writes.empty() || !meshlet_vertex_writes.empty() || !meshlet_micro_writes.empty();
        if (has_staged)
        {
            // When called outside an active command list, batch all staged copies into one
            // immediate submit instead of submitting and stalling per non-contiguous range.
            RHI_CommandList* immediate = !RHI_Device::IsRecording()
                ? RHI_CommandList::ImmediateExecutionBegin(RHI_Queue_Type::Graphics)
                : nullptr;
            if (!vertex_history_copies.empty())
            {
                if (vertex_buffer)
                {
                    // Sections sharing contiguous source and history storage need
                    // just one GPU copy and one set of transfer barriers.
                    VertexHistoryCopy pending;
                    auto submit = [&]()
                    {
                        if (!pending.count) return;
                        constexpr uint64_t stride = sizeof(RHI_Vertex_PosTexNorTan);
                        RHI_CommandList::CopyBufferRegion(
                            vertex_buffer.get(), pending.src_offset * stride,
                            vertex_buffer.get(), pending.dst_offset * stride, pending.count * stride);
                    };
                    for (const auto& [src_key, copy] : vertex_history_copies)
                    {
                        const uint64_t src_end = static_cast<uint64_t>(copy.src_offset) + copy.count;
                        const uint64_t dst_end = static_cast<uint64_t>(copy.dst_offset) + copy.count;
                        if (!copy.count || src_end > vertices.committed || dst_end > vertices.committed) continue;
                        if (pending.count && pending.src_offset + pending.count == copy.src_offset &&
                            pending.dst_offset + pending.count == copy.dst_offset &&
                            (src_end <= pending.dst_offset || dst_end <= pending.src_offset))
                        {
                            pending.count += copy.count;
                            continue;
                        }
                        submit();
                        pending = copy;
                    }
                    submit();
                }
                vertex_history_copies.clear();
            }
            flush_staged(vertex_writes, vertex_buffer.get(), vertices.committed);
            flush_staged(instance_writes, instance_buffer.get(), instances.committed);
            flush_staged(index_writes, index_buffer.get(), indices.committed);
            flush_staged(meshlet_bounds_writes, meshlet_bounds_buffer.get(), meshlet_bounds.committed);
            flush_staged(meshlet_vertex_writes, meshlet_vertex_buffer.get(), meshlet_vertices.committed);
            flush_staged(meshlet_micro_writes, meshlet_micro_index_buffer.get(), meshlet_micro_indices.committed);
            if (immediate)
            {
                RHI_CommandList::ImmediateExecutionEnd(immediate, false);
            }
        }
        // slices refilled before this point now hold their new contents
        upload_generation.fetch_add(1, memory_order_release);

        if (!dirty || vertices.size() == 0 || indices.size() == 0)
        {
            return true;
        }

        // ensure slot 0 always has an identity entry so non-instanced indirect draws read identity
        if (instances.size() == 0)
        {
            instances.tail.push_back(Instance::GetIdentity());
            dirty = true;
        }

        uint32_t vertex_count         = vertices.size();
        uint32_t index_count          = indices.size();
        uint32_t meshlet_bounds_count = meshlet_bounds.size();
        uint32_t meshlet_vertex_count = meshlet_vertices.size();
        uint32_t meshlet_micro_count  = meshlet_micro_indices.size();
        uint32_t instance_count       = instances.size();

        bool needs_full_rebuild = !vertex_buffer || !index_buffer || !meshlet_bounds_buffer ||
                                  !meshlet_vertex_buffer || !meshlet_micro_index_buffer || !instance_buffer ||
                                  vertex_count > vertex_capacity ||
                                  index_count > index_capacity ||
                                  meshlet_bounds_count > meshlet_bounds_capacity ||
                                  meshlet_vertex_count > meshlet_vertex_capacity ||
                                  meshlet_micro_count > meshlet_micro_capacity ||
                                  instance_count > instance_capacity ||
                                  vertex_reserve > vertex_capacity ||
                                  index_reserve > index_capacity ||
                                  meshlet_bounds_reserve > meshlet_bounds_capacity ||
                                  meshlet_vertex_reserve > meshlet_vertex_capacity ||
                                  meshlet_micro_reserve > meshlet_micro_capacity ||
                                  instance_reserve > instance_capacity;

        if (needs_full_rebuild)
        {
            if (page_pool_reserved && vertex_buffer)
                reserve_remaining_pages();

            // allocate with headroom so late-arriving meshes don't trigger another rebuild
            // Keep growth slack bounded across the six streams; 64 MiB per stream adds up on 8 GiB cards.
            auto add_headroom = [](uint64_t count, uint64_t stride, uint64_t max_slack_bytes) -> uint32_t
            {
                uint64_t default_grown_count = static_cast<uint64_t>(static_cast<double>(count) * static_cast<double>(growth_factor));
                uint64_t default_slack_bytes = (default_grown_count - count) * stride;
                if (default_slack_bytes > max_slack_bytes)
                {
                    uint64_t capped_extra = max_slack_bytes / max<uint64_t>(stride, 1);
                    return static_cast<uint32_t>(count + capped_extra);
                }
                return static_cast<uint32_t>(default_grown_count);
            };

            // A learned or authored world reserve already covers late meshes and the page pool.
            // Only pay the full growth allowance when we actually outgrow that estimate.
            const uint64_t max_slack_bytes = !vertex_buffer && !capacity_hint.empty() ? 4ull * 1024 * 1024 :
                (RHI_Device::MemoryGetTotalMb() >= 10000 ? 64ull : 16ull) * 1024 * 1024;
            uint32_t new_vertex_capacity         = max(add_headroom(max(vertex_count, vertex_reserve), sizeof(RHI_Vertex_PosTexNorTan), max_slack_bytes), vertex_capacity);
            uint32_t new_index_capacity          = max(add_headroom(max(index_count, index_reserve), sizeof(uint32_t), max_slack_bytes), index_capacity);
            uint32_t new_meshlet_bounds_capacity = max(add_headroom(max(meshlet_bounds_count, meshlet_bounds_reserve), sizeof(Sb_MeshletBounds), max_slack_bytes), max(meshlet_bounds_capacity, 1u));
            uint32_t new_meshlet_vertex_capacity = max(add_headroom(max(max(meshlet_vertex_count, meshlet_vertex_reserve), 1u), sizeof(uint32_t), max_slack_bytes), max(meshlet_vertex_capacity, 1u));
            uint32_t new_meshlet_micro_capacity  = max(add_headroom(max(max(meshlet_micro_count, meshlet_micro_reserve), 1u), sizeof(uint32_t), max_slack_bytes), max(meshlet_micro_capacity, 1u));
            uint32_t new_instance_capacity       = max(add_headroom(max(instance_count, instance_reserve), sizeof(Instance), max_slack_bytes), max(instance_capacity, 1u));

            // allocate into temporaries so a failure leaves the previously working buffers in place
            auto new_vertex_buffer = (!vertex_buffer || max(vertex_count, vertex_reserve) > vertex_capacity) ? make_unique<RHI_Buffer>(
                RHI_Buffer_Type::Vertex,
                sizeof(RHI_Vertex_PosTexNorTan),
                new_vertex_capacity,
                nullptr,
                false,
                "geometry_buffer_vertex", RHI_Buffer_Placement::BulkGeometry
            ) : nullptr;

            auto new_index_buffer = (!index_buffer || max(index_count, index_reserve) > index_capacity) ? make_unique<RHI_Buffer>(
                RHI_Buffer_Type::Index,
                sizeof(uint32_t),
                new_index_capacity,
                nullptr,
                false,
                "geometry_buffer_index", RHI_Buffer_Placement::BulkGeometry
            ) : nullptr;

            auto new_meshlet_bounds_buffer = (!meshlet_bounds_buffer || max(meshlet_bounds_count, meshlet_bounds_reserve) > meshlet_bounds_capacity) ? make_unique<RHI_Buffer>(
                RHI_Buffer_Type::Storage,
                sizeof(Sb_MeshletBounds),
                new_meshlet_bounds_capacity,
                nullptr,
                false,
                "geometry_buffer_meshlet_bounds"
            ) : nullptr;

            auto new_meshlet_vertex_buffer = (!meshlet_vertex_buffer || max(meshlet_vertex_count, meshlet_vertex_reserve) > meshlet_vertex_capacity) ? make_unique<RHI_Buffer>(
                RHI_Buffer_Type::Storage,
                sizeof(uint32_t),
                new_meshlet_vertex_capacity,
                nullptr,
                false,
                "geometry_buffer_meshlet_vertices", RHI_Buffer_Placement::BulkGeometry
            ) : nullptr;

            auto new_meshlet_micro_index_buffer = (!meshlet_micro_index_buffer || max(meshlet_micro_count, meshlet_micro_reserve) > meshlet_micro_capacity) ? make_unique<RHI_Buffer>(
                RHI_Buffer_Type::Storage,
                sizeof(uint32_t),
                packed_micro_count(new_meshlet_micro_capacity),
                nullptr,
                false,
                "geometry_buffer_meshlet_micro_indices", RHI_Buffer_Placement::BulkGeometry
            ) : nullptr;

            auto new_instance_buffer = (!instance_buffer || max(instance_count, instance_reserve) > instance_capacity) ? make_unique<RHI_Buffer>(
                RHI_Buffer_Type::Instance,
                sizeof(Instance),
                new_instance_capacity,
                nullptr,
                false,
                "geometry_buffer_instances"
            ) : nullptr;

            bool allocation_failed = (new_vertex_buffer && !new_vertex_buffer->GetRhiResource())              ||
                                     (new_index_buffer && !new_index_buffer->GetRhiResource())               ||
                                     (new_meshlet_bounds_buffer && !new_meshlet_bounds_buffer->GetRhiResource())      ||
                                     (new_meshlet_vertex_buffer && !new_meshlet_vertex_buffer->GetRhiResource())      ||
                                     (new_meshlet_micro_index_buffer && !new_meshlet_micro_index_buffer->GetRhiResource()) ||
                                     (new_instance_buffer && !new_instance_buffer->GetRhiResource());
            if (allocation_failed)
            {
                // log once per session, the same world will hit this every time AppendInstances marks the buffer dirty during async loading and we don't need a wall of identical errors
                // Shutdown() resets the flag so the next world-load gets its own fresh log
                if (!oom_logged)
                {
                    SP_LOG_ERROR("Failed to allocate global geometry buffer (vertex_capacity=%u, index_capacity=%u, meshlet_capacity=%u, meshlet_vertex_capacity=%u, meshlet_micro_capacity=%u, instance_capacity=%u), the world is too large for the available device memory, dropping further appends",
                        new_vertex_capacity, new_index_capacity, new_meshlet_bounds_capacity, new_meshlet_vertex_capacity, new_meshlet_micro_capacity, new_instance_capacity);
                    oom_logged = true;
                }

                // record the failed instance count, future AppendInstances calls bail out so instances never grows past this point again
                instance_capacity_failed_at = instance_count;

                // drop the pending instance tail back to whatever the last successful gpu commit holds (zero on a first-build failure, identity slot 0 is reseeded on the next append)
                // without this, instances would stay at the failed size and the next rebuild would re-attempt the same too-big alloc
                instances.tail.clear();
                instances.submitted = 0;

                dirty = false;
                return true;
            }

            if (new_vertex_buffer)
            {
                adopt(vertex_buffer, new_vertex_buffer, vertices.gpu_bytes());
                vertex_capacity = new_vertex_capacity;
            }
            if (new_index_buffer)
            {
                adopt(index_buffer, new_index_buffer, indices.gpu_bytes());
                index_capacity = new_index_capacity;
            }
            if (new_meshlet_bounds_buffer)
            {
                adopt(meshlet_bounds_buffer, new_meshlet_bounds_buffer, meshlet_bounds.gpu_bytes());
                meshlet_bounds_capacity = new_meshlet_bounds_capacity;
            }
            if (new_meshlet_vertex_buffer)
            {
                adopt(meshlet_vertex_buffer, new_meshlet_vertex_buffer, meshlet_vertices.gpu_bytes());
                meshlet_vertex_capacity = new_meshlet_vertex_capacity;
            }
            if (new_meshlet_micro_index_buffer)
            {
                adopt(meshlet_micro_index_buffer, new_meshlet_micro_index_buffer, meshlet_micro_indices.gpu_bytes());
                meshlet_micro_capacity = new_meshlet_micro_capacity;
            }
            if (new_instance_buffer)
            {
                adopt(instance_buffer, new_instance_buffer, instances.gpu_bytes());
                instance_capacity = new_instance_capacity;
            }

            record_capacity_growth();

            SP_LOG_INFO("Global geometry buffer built: %u vertices (%.2f MB), %u indices (%.2f MB), %u meshlets (%.2f MB), %u meshlet verts, %u micro indices, %u instances, capacity: %u/%u/%u/%u/%u/%u",
                vertex_count,
                (vertex_count * sizeof(RHI_Vertex_PosTexNorTan)) / (1024.0f * 1024.0f),
                index_count,
                (index_count * sizeof(uint32_t)) / (1024.0f * 1024.0f),
                meshlet_bounds_count,
                (meshlet_bounds_count * sizeof(Sb_MeshletBounds)) / (1024.0f * 1024.0f),
                meshlet_vertex_count,
                meshlet_micro_count,
                instance_count,
                vertex_capacity,
                index_capacity,
                meshlet_bounds_capacity,
                meshlet_vertex_capacity,
                meshlet_micro_capacity,
                instance_capacity
            );
        }

        // Batch small appends. For bulk loads let upload() submit chunks as it goes,
        // so the GPU can consume earlier copies while the CPU stages the remaining streams.
        const uint64_t tail_bytes = pending_upload_bytes();
        const uint64_t threshold = upload_budget_ms > 0.0f ? upload_chunk_bytes : 128ull * 1024 * 1024;
        const bool bulk_upload = tail_bytes >= threshold;
        RHI_CommandList* immediate = (tail_bytes && !bulk_upload && !RHI_Device::IsRecording())
            ? RHI_CommandList::ImmediateExecutionBegin(RHI_Queue_Type::Graphics)
            : nullptr;
        // Only yield between closed immediate lists. Nothing in the renderer sees a
        // new resident range until every associated stream has been submitted.
        const Stopwatch slice;
        const float budget = bulk_upload && !RHI_Device::IsRecording() ? upload_budget_ms : 0.0f;
        const bool finished =
            upload_tail(vertices, vertex_buffer.get(), slice, budget) &&
            upload_tail(indices, index_buffer.get(), slice, budget) &&
            upload_tail(meshlet_bounds, meshlet_bounds_buffer.get(), slice, budget) &&
            upload_tail(meshlet_vertices, meshlet_vertex_buffer.get(), slice, budget) &&
            upload_tail(meshlet_micro_indices, meshlet_micro_index_buffer.get(), slice, budget) &&
            upload_tail(instances, instance_buffer.get(), slice, budget);
        if (immediate)
        {
            RHI_CommandList::ImmediateExecutionEnd(immediate, false);
        }
        if (!finished) return false;
        resident_vertices.store(vertices.committed, memory_order_release);
        resident_indices.store(indices.committed, memory_order_release);
        resident_meshlet_bounds.store(meshlet_bounds.committed, memory_order_release);
        resident_meshlet_vertices.store(meshlet_vertices.committed, memory_order_release);
        resident_meshlet_micro.store(meshlet_micro_indices.committed, memory_order_release);
        cached_resident_vertices = vertices.committed;
        cached_resident_indices  = indices.committed;

        dirty = false;
        return true;
    }

    uint64_t GeometryBuffer::GetCpuBytes()
    {
        lock_guard<mutex> lock(buffer_mutex);
        uint64_t bytes = vertices.tail.capacity() * sizeof(RHI_Vertex_PosTexNorTan) +
            indices.tail.capacity() * sizeof(uint32_t) +
            meshlet_bounds.tail.capacity() * sizeof(Sb_MeshletBounds) +
            meshlet_vertices.tail.capacity() * sizeof(uint32_t) +
            meshlet_micro_indices.tail.capacity() +
            instances.tail.capacity() * sizeof(Instance) ;
        bytes += vertex_writes.capacity_bytes() + instance_writes.capacity_bytes() + index_writes.capacity_bytes() +
            meshlet_bounds_writes.capacity_bytes() + meshlet_vertex_writes.capacity_bytes() + meshlet_micro_writes.capacity_bytes();
        for (const auto& [offset, history] : vertex_history) bytes += history.pose.capacity() * sizeof(RHI_Vertex_PosTexNorTan);
        return bytes;
    }

    bool GeometryBuffer::IsResident(uint32_t vertex_end, uint32_t index_end)
    {
        return vertex_end <= resident_vertices.load(memory_order_acquire) && index_end <= resident_indices.load(memory_order_acquire);
    }

    bool GeometryBuffer::HasDeferredMeshUploads()
    {
        lock_guard<mutex> lock(buffer_mutex);
        return vertex_writes.has_deferred || index_writes.has_deferred;
    }

    GeometryBuffer::Usage GeometryBuffer::GetUsage()
    {
        lock_guard<mutex> lock(buffer_mutex);
        Usage usage;
        usage.page_vertices = allocated_page_vertices();
        usage.page_indices  = static_cast<uint64_t>(allocated_page_count) * GeometryPage::max_corners;
        usage.vertices      = vertices.size() - usage.page_vertices;
        usage.indices       = indices.size() - usage.page_indices;
        collect_retired();
        usage.free_vertices = free_of(GeometryAllocation::Stream::Vertices).total;
        usage.free_indices  = free_of(GeometryAllocation::Stream::Indices).total;
        return usage;
    }

    uint64_t GeometryBuffer::GetPendingUploadBytes()
    {
        lock_guard<mutex> lock(buffer_mutex);
        return pending_upload_bytes();
    }

    void GeometryBuffer::Reserve(
        uint32_t vertex_count,
        uint32_t index_count,
        uint32_t meshlet_bounds_count,
        uint32_t meshlet_vertex_count,
        uint32_t meshlet_micro_count,
        uint32_t instance_count
    )
    {
        lock_guard<mutex> lock(buffer_mutex);

        vertex_reserve         = max(vertex_reserve,         vertex_count);
        index_reserve          = max(index_reserve,          index_count);
        meshlet_bounds_reserve = max(meshlet_bounds_reserve, meshlet_bounds_count);
        meshlet_vertex_reserve = max(meshlet_vertex_reserve, meshlet_vertex_count);
        meshlet_micro_reserve  = max(meshlet_micro_reserve,  meshlet_micro_count);
        instance_reserve       = max(instance_reserve,       instance_count);
    }

    void GeometryBuffer::ReserveForWorldLoad(const string& resources, const Capacity& minimum, float world_page_budget)
    {
        vector<uint32_t> counts;
        if (!generated_cache::Load(generated_cache::Path(resources, "geometry_capacity", capacity_cache_key), capacity_cache_key, counts) || counts.size() != minimum.size())
        {
            if (minimum == Capacity{}) return;
            counts.assign(minimum.begin(), minimum.end());
        }
        // The authored minimum only serves a packaged world's first launch, which has nothing learned yet.
        // Instances do not stream, so late arrivals (e.g. a race grid) keep their floor.
        counts.back() = max(counts.back(), minimum.back());
        const size_t budget = world_page_budget > 0.0f ? effective_page_budget(world_page_budget) : effective_page_budget();
        const uint32_t reserve_slots = page_pool_reserve_slots(budget);
        const uint32_t pool_corners = reserve_slots * GeometryPage::max_corners;
        const uint32_t pool_vertices = page_vertex_reserve(reserve_slots);
        const uint32_t pool_meshlets = reserve_slots * page_meshlet_capacity;
        for (uint32_t count : counts)
            if (count > UINT32_MAX - max(pool_corners, pool_vertices)) return;
        const uint32_t v_cap = counts[0] + pool_vertices;
        const uint32_t i_cap = counts[1] + pool_corners;
        const uint32_t mb_cap = counts[2] + pool_meshlets;
        const uint32_t mv_cap = counts[3] + pool_vertices;
        const uint32_t mm_cap = counts[4] + pool_corners;
        const uint64_t bytes = uint64_t(v_cap) * sizeof(RHI_Vertex_PosTexNorTan) +
            uint64_t(i_cap) * sizeof(uint32_t) + uint64_t(mb_cap) * sizeof(Sb_MeshletBounds) +
            uint64_t(mv_cap) * sizeof(uint32_t) + uint64_t(mm_cap) * sizeof(uint8_t) + uint64_t(counts[5]) * sizeof(Instance);
        // A corrupt/stale hint must not request an unbounded allocation. the floors
        // size the first gpu allocation only; appends still initialize and validate all data.
        if (bytes > 16ull * 1024 * 1024 * 1024) return;
        Reserve(v_cap, i_cap, mb_cap, mv_cap, mm_cap, counts[5]);
        lock_guard<mutex> lock(buffer_mutex);
        page_pool_reserved = reserve_slots > 0;
        capacity_hint = move(counts);
    }

    void GeometryBuffer::SaveWorldLoadCapacity(const string& resources)
    {
        lock_guard<mutex> lock(buffer_mutex);
        capacity_resources = resources;
        if (page_pool_reserved)
            reserve_remaining_pages();
        record_capacity_growth();
    }

    void GeometryBuffer::Shutdown()
    {
        // Include geometry created during gameplay, after world preparation.
        if (capacity_write.valid())
            capacity_write.wait();
        capacity_write = {};
        if (!capacity_resources.empty() && !oom_logged)
        {
            const auto counts = static_geometry_counts();
            if (counts != capacity_hint)
                save_capacity(capacity_resources, counts);
        }
        capacity_hint.clear();
        capacity_resources.clear();
        // meshes that outlive the buffers must not free slices of the next ones
        allocation_epoch.fetch_add(1, memory_order_acq_rel);
        retired.clear();
        for (auto& slices : free_slices) slices.clear();
        page_requests.clear();
        page_statistics = {};
        for (auto& slot : page_slots)
        {
            if (slot.source) slot.source->slot_index = UINT32_MAX;
        }
        page_slots.clear();
        pending_read_slots.clear();
        pending_page_reads = 0;
        resident_page_count = 0;
        allocated_page_count = 0;
        regular_pages.allocated = medium_pages.allocated = large_pages.allocated = 0;
        regular_pages.available.clear();
        medium_pages.available.clear();
        large_pages.available.clear();
        resident_requests_this_frame = 0;
        page_pool_reserved = false;
        building_blas = false;
        vertex_buffer              = nullptr;
        index_buffer               = nullptr;
        meshlet_bounds_buffer      = nullptr;
        meshlet_vertex_buffer      = nullptr;
        meshlet_micro_index_buffer = nullptr;
        instance_buffer            = nullptr;
        vertex_history.clear();
        vertex_history_copies.clear();
        history_snapshot.clear();
        history_snapshot_frame.store(UINT64_MAX, memory_order_release);
        first_history_vertex.store(UINT32_MAX, memory_order_release);
        vertices.reset();
        indices.reset();
        resident_vertices.store(0, memory_order_release);
        resident_indices.store(0, memory_order_release);
        resident_meshlet_bounds.store(0, memory_order_release);
        resident_meshlet_vertices.store(0, memory_order_release);
        resident_meshlet_micro.store(0, memory_order_release);
        cached_resident_vertices = 0;
        cached_resident_indices  = 0;
        meshlet_bounds.reset();
        meshlet_vertices.reset();
        meshlet_micro_indices.reset();
        instances.reset();
        vertex_writes.clear();
        instance_writes.clear();
        index_writes.clear();
        meshlet_bounds_writes.clear();
        meshlet_vertex_writes.clear();
        meshlet_micro_writes.clear();
        vertex_capacity                = 0;
        index_capacity                 = 0;
        meshlet_bounds_capacity        = 0;
        meshlet_vertex_capacity        = 0;
        meshlet_micro_capacity         = 0;
        instance_capacity              = 0;
        vertex_reserve                 = 0;
        index_reserve                  = 0;
        meshlet_bounds_reserve         = 0;
        meshlet_vertex_reserve         = 0;
        meshlet_micro_reserve          = 0;
        instance_reserve               = 0;
        instance_capacity_failed_at    = 0;
        dirty                          = false;
        oom_logged                     = false;
    }

    RHI_Buffer* GeometryBuffer::GetVertexBuffer()
    {
        return vertex_buffer.get();
    }

    RHI_Buffer* GeometryBuffer::GetIndexBuffer()
    {
        return index_buffer.get();
    }

    RHI_Buffer* GeometryBuffer::GetMeshletBoundsBuffer()
    {
        return meshlet_bounds_buffer.get();
    }

    RHI_Buffer* GeometryBuffer::GetMeshletVertexBuffer()
    {
        return meshlet_vertex_buffer.get();
    }

    RHI_Buffer* GeometryBuffer::GetMeshletMicroIndexBuffer()
    {
        return meshlet_micro_index_buffer.get();
    }

    RHI_Buffer* GeometryBuffer::GetInstanceBuffer()
    {
        return instance_buffer.get();
    }

}
