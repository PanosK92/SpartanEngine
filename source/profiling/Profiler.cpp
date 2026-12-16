/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========================
#include "pch.h"
#include "Profiler.h"
#include "ProfilerTrace.h"
#include "../rhi/RHI_Device.h"
#include "../rhi/RHI_CommandList.h"
#include "../rhi/RHI_SwapChain.h"
#include "../rhi/RHI_FrameGeneration.h"
#include "../rhi/RHI_Compiler.h"
#include "../core/ThreadPool.h"
#include "../core/Timer.h"
#include "../core/Window.h"
#include "../core/Engine.h"
#include "../font/Font.h"
#include "../rendering/Renderer.h"
#include "../rendering/RenderThread.h"
#include "../rhi/RHI_Viewport.h"
#include "../display/Display.h"
#include "../memory/Allocator.h"
#include "../file_system/FileSystem.h"
#include <array>
#include <deque>
#include <charconv>
#include <fstream>
#include <thread>
#include <unordered_set>
#ifdef _WIN32
#include <Windows.h>
#include <dwmapi.h>
#if defined(API_GRAPHICS_D3D12)
#include <dxgi.h>
#endif
#pragma comment(lib, "dwmapi.lib")
#endif
//====================================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan
{
    thread_local Profiler::RhiMetrics Profiler::m_rhi;

    namespace
    {
        // profiling
        TConsoleVar<float> cvar_performance_usage("r.performance_usage", 1.0f, "sample CPU and GPU utilization for the full overlay and profiler captures");
        const uint32_t initial_timeblock_capacity = 1024;
        bool profile_cpu               = true;
        bool profile_gpu               = true;
        float profiling_interval_sec   = 0.25f;
        float time_since_profiling_sec = 0.0f;
        bool poll_next_frame           = true;

        // time
        float time_frame_avg          = 0.0f;
        float time_frame_min          = numeric_limits<float>::max();
        float time_frame_max          = numeric_limits<float>::lowest();
        float time_frame_last         = 0.0f;
        float time_cpu_avg            = 0.0f;
        float time_cpu_min            = numeric_limits<float>::max();
        float time_cpu_max            = numeric_limits<float>::lowest();
        float time_cpu_last           = 0.0f;
        float time_gpu_avg            = 0.0f;
        float time_gpu_min            = numeric_limits<float>::max();
        float time_gpu_max            = numeric_limits<float>::lowest();
        float time_gpu_last           = 0.0f;
        uint32_t frames_to_accumulate = static_cast<uint32_t>(4.0f / profiling_interval_sec);
        float weight_delta            = 1.0f / static_cast<float>(frames_to_accumulate);
        float weight_history          = (1.0f - weight_delta);
        float m_fps                   = 0.0f;
        uint32_t timing_sample_count   = 0;

        // Live throughput is independent of the slower CPU/GPU profiling averages.
        constexpr double fps_update_interval_sec = 0.25;
        double fps_elapsed_sec = 0.0;
        uint32_t fps_frame_count = 0;

        // frames ffx interpolated in the same window, rendered plus generated is what the display receives
        float m_fps_generated          = 0.0f;
        uint64_t fps_generated_start   = 0;
        float latency_published_ms     = 0.0f;
        float latency_hold_published_ms = 0.0f;

        // The overlay counts real frame boundaries, including pacing. Generated frames have no separate CPU tick.
        constexpr double history_window_ms = 10000.0;
        deque<float> frame_history_ms;
        double history_elapsed_ms = 0.0;
        double pacing_elapsed_ms = 0.0;
        float pacing_avg_ms = 0.0f;

        // where the performance overlay landed in viewport pixels, zero sized when it was not drawn
        array<float, 4> performance_metrics_rect = {};

        // time blocks (double buffered)
        vector<int> open_time_blocks;
        vector<TimeBlock> m_time_blocks_write;
        vector<TimeBlock> m_time_blocks_read;
        // dedicated render thread time blocks (written exclusively on render thread, merged at frame sync point)
        constexpr uint32_t rt_timeblock_id_bit = 0x80000000u;
        // Worker CPU and GPU blocks in one wall frame can originate from different dispatches.
        constexpr uint32_t rt_gpu_id_bit = 0x40000000u;
        vector<int> open_rt_time_blocks;
        vector<TimeBlock> m_rt_time_blocks_write;
        vector<TimeBlock> m_rt_completed_blocks;
        mutex m_rt_blocks_mutex;
        bool rt_poll = false;
        bool rt_capture_gpu_sample = false;
        float time_rt_active_last = 0.0f;
        thread::id render_thread_id;
        uint64_t capture_revision = 0;
        uint64_t metrics_revision = 0;
        vector<TimeBlock> published_time_blocks;
        uint64_t captured_engine_frame = 0;
        double captured_frame_start_ms = 0.0;
        uint32_t captured_incomplete = 0;
        Profiler::RhiMetrics captured_rhi;
        Profiler::FrameMetadata captured_metadata;
        Profiler::FrameMetadata dispatched_view;
        Profiler::RhiMetrics rt_completed_rhi;
        uint32_t rt_incomplete_cpu = 0;
        uint32_t rt_incomplete_gpu = 0;
        uint32_t joined_incomplete_cpu = 0;
        // neighbouring frames are what show overlap between frames, so the profiler window samples every frame by default
        bool continuous = true;
        bool timeline_needs_wall = false;
        array<RHI_TimestampCalibration, static_cast<size_t>(RHI_Queue_Type::Max)> gpu_calibrations;
        decltype(gpu_calibrations) rt_gpu_calibrations;
        double rt_frame_start_cpu = 0.0;
        uint64_t rt_frame_number = 0;
        double joined_frame_start = -1.0;
        uint64_t joined_frame_number = 0;
        bool rt_recording = false;
        uint32_t incomplete_blocks_last = 0;

        // stutter detection
        float stutter_delta_ms = 1.0f;
        bool is_stuttering_cpu = false;
        bool is_stuttering_gpu = false;

        // misc
        bool poll          = false;
        bool is_visualized = false;
        thread::id profiling_thread_id;

        struct PendingTimeline
        {
            vector<TimeBlock> blocks;
            float duration;
            float pacing;
            uint64_t engine_frame;
            uint32_t incomplete;
            Profiler::RhiMetrics rhi;
            double frame_start;
            Profiler::FrameMetadata metadata;
        };
        deque<PendingTimeline> pending_timelines;

        bool resolve_time_blocks(vector<TimeBlock>& blocks)
        {
            for (TimeBlock& block : blocks)
                if (!block.TryResolveGpu()) return false;
            // Uncalibrated D3D12 queues have independent clocks. Find each
            // origin once, before converting the captured ticks to milliseconds.
            auto clock_index = [](const TimeBlock& block) -> size_t
            {
#if defined(API_GRAPHICS_D3D12)
                return static_cast<size_t>(block.GetQueueType());
#else
                return 0;
#endif
            };
            array<uint64_t, static_cast<size_t>(RHI_Queue_Type::Max) + 1> origins = {};
            for (const TimeBlock& block : blocks)
            {
                if (block.GetType() != TimeBlockType::Gpu) continue;
                const uint64_t tick = block.GetTimestampRawTick(block.GetTimestampIndexStart());
                uint64_t& origin = origins[clock_index(block)];
                if (tick && (!origin || tick < origin)) origin = tick;
            }
            const auto period = RHI_Device::Caps().timestamp_period;
            for (TimeBlock& block : blocks)
                if (block.GetType() == TimeBlockType::Gpu)
                    block.ResolveGpuTimestamps(origins[clock_index(block)], period);
            return true;
        }

        // frame start reference for timeline
        double frame_start_cpu = 0.0;
        float frame_duration_ms = 0.0f;
        float captured_frame_duration_ms = 0.0f;
        float captured_pacing_time_ms = 0.0f;

        uint64_t profiled_frame_number()
        {
            // Capture the same pre-render counter on both threaded and synchronous frames.
            return joined_frame_start == frame_start_cpu ? joined_frame_number : Renderer::GetFrameNumber();
        }

        void read_pending_timelines()
        {
            if (!pending_timelines.empty() && resolve_time_blocks(pending_timelines.front().blocks))
            {
                auto& frame = pending_timelines.front();
                published_time_blocks = move(frame.blocks);
                captured_engine_frame = frame.engine_frame;
                captured_frame_start_ms = frame.frame_start;
                captured_incomplete = frame.incomplete;
                captured_rhi = frame.rhi;
                captured_metadata = frame.metadata;
                ++capture_revision;
                captured_frame_duration_ms = frame.duration;
                captured_pacing_time_ms = frame.pacing;
                pending_timelines.pop_front();
                ProfilerTrace::Publish();
            }
        }


        // csv capture
        bool capture_requested = false;
        bool capture_this_frame = false;
        bool capture_gpu_sample_this_frame = false;
        bool capture_stop_pending = false;
        bool capture_reset_metrics_pending = false;
        uint64_t capture_frame_count = 0;
        double capture_start_time_ms = 0.0;
        string capture_file_path;
        string capture_error;
        string capture_buffer;
        string capture_writing;
        future<void> capture_writer;
        float writer_elapsed_ms = 0.0f;
        ofstream capture_stream;
        const size_t capture_buffer_flush_size =
            1024 * 1024;
        float capture_write_time_ms = 0.0f;

        // cpu
        const char* cpu_name = "N/A";
        bool is_cpu_wait(const char* name)
        {
            if (!name)
            {
                return false;
            }

            return
                strcmp(name, "frame_slot_wait") == 0 ||
                strcmp(name, "render_thread_wait") == 0 ||
                strcmp(name, "physics_wait") == 0 ||
                strcmp(name, "rt_collect_wait") == 0 ||
                strcmp(name, "indirect_upload_wait") == 0 ||
                strcmp(name, "frame_acquire") == 0 ||
                strcmp(name, "acquire_semaphore_wait") == 0 ||
                strcmp(name, "acquire_image_wait") == 0 ||
                strcmp(name, "frame_present") == 0 ||
                strcmp(name, "queue_present") == 0 ||
                strcmp(name, "queue_wait_idle") == 0 ||
                strncmp(name, "cmd_wait", 8) == 0;
        }

        const char* get_cpu_name()
        {
#ifdef _WIN32
            static char cpu_id_name[49] = { 0 };
            int cpu_info[4] = { -1 };
            __cpuid(cpu_info, 0x80000002);
            memcpy(cpu_id_name, cpu_info, sizeof(cpu_info));
            __cpuid(cpu_info, 0x80000003);
            memcpy(cpu_id_name + 16, cpu_info, sizeof(cpu_info));
            __cpuid(cpu_info, 0x80000004);
            memcpy(cpu_id_name + 32, cpu_info, sizeof(cpu_info));
            return cpu_id_name;
#elif __linux__
            static char name[128] = { 0 };
            ifstream cpuinfo("/proc/cpuinfo");
            string line;
            while (getline(cpuinfo, line))
            {
                if (line.find("model name") != string::npos)
                {
                    strncpy(name, line.substr(line.find(":") + 2).c_str(), sizeof(name) - 1);
                    name[sizeof(name) - 1] = '\0';
                    return name;
                }
            }
            strncpy(name, "Unknown CPU", sizeof(name) - 1);
            return name;
#else
            return "N/A";
#endif
        }

        enum CaptureColumn : uint32_t
        {
            CaptureColumn_RowType,
            CaptureColumn_CaptureFrame,
            CaptureColumn_EngineFrame,
            CaptureColumn_ElapsedMs,
            CaptureColumn_BlockIndex,
            CaptureColumn_BlockId,
            CaptureColumn_ParentId,
            CaptureColumn_TreeDepth,
            CaptureColumn_Name,
            CaptureColumn_BlockType,
            CaptureColumn_Queue,
            CaptureColumn_StartMs,
            CaptureColumn_EndMs,
            CaptureColumn_DurationMs,
            CaptureColumn_WallMs,
            CaptureColumn_CpuMs,
            CaptureColumn_GpuBusyMs,
            CaptureColumn_PacingMs,
            CaptureColumn_WaitMs,
            CaptureColumn_AcquireMs,
            CaptureColumn_SubmitMs,
            CaptureColumn_PresentMs,
            CaptureColumn_ProfilerReadbackMs,
            CaptureColumn_ProfilerSerializeMs,
            CaptureColumn_ProfilerWriteMsPrevious,
            CaptureColumn_FrameAvgMs,
            CaptureColumn_FrameMinMs,
            CaptureColumn_FrameMaxMs,
            CaptureColumn_CpuAvgMs,
            CaptureColumn_CpuMinMs,
            CaptureColumn_CpuMaxMs,
            CaptureColumn_GpuAvgMs,
            CaptureColumn_GpuMinMs,
            CaptureColumn_GpuMaxMs,
            CaptureColumn_Fps,
            CaptureColumn_FpsLimit,
            CaptureColumn_CpuStutter,
            CaptureColumn_GpuStutter,
            CaptureColumn_IncompleteBlocks,
            CaptureColumn_RhiDraws,
            CaptureColumn_RhiDispatches,
            CaptureColumn_RhiBarriers,
            CaptureColumn_RhiLayoutTransitions,
            CaptureColumn_RhiBindPipeline,
            CaptureColumn_RhiTimestampsDropped,
            CaptureColumn_RhiPipelineCount,
            CaptureColumn_VramAllocatedMb,
            CaptureColumn_VramAvailableMb,
            CaptureColumn_VramTotalMb,
            CaptureColumn_RamAllocatedMb,
            CaptureColumn_RamPeakMb,
            CaptureColumn_RamProcessMb,
            CaptureColumn_RamAvailableMb,
            CaptureColumn_RamTotalMb,
            CaptureColumn_Api,
            CaptureColumn_Mode,
            CaptureColumn_GpuTimingEnabled,
            CaptureColumn_GpuTimingValid,
            CaptureColumn_CpuScope,
            CaptureColumn_GpuSpanMs,
            CaptureColumn_GpuCalibrated,
            CaptureColumn_CalibrationDeviationMs,
            CaptureColumn_InvalidGpuScopes,
            CaptureColumn_FpsGenerated,
            CaptureColumn_FpsPresented,
            CaptureColumn_InputLatencyMs,
            CaptureColumn_FrameGenerationLatencyMs,
            CaptureColumn_CpuProcessPct,
            CaptureColumn_CpuSystemPct,
            CaptureColumn_GpuProcessPct,
            CaptureColumn_GpuSystemPct,
            CaptureColumn_Count
        };

        using CaptureRow = array<string, CaptureColumn_Count>;
        struct PendingCapture
        {
            CaptureRow frame;
            Profiler::RhiMetrics rhi;
            vector<TimeBlock> blocks;
            bool resolved = false;
        };
        deque<PendingCapture> pending_captures;

        // Only touch command lists between the worker join and the next handoff.
        // PostTick can then serialize the resolved blocks concurrently with rendering.
        void resolve_pending_samples()
        {
            for (auto& capture : pending_captures)
            {
                if (!capture.resolved)
                    capture.resolved = resolve_time_blocks(capture.blocks);
                if (!capture.resolved)
                    break;
            }
            read_pending_timelines();
        }

        void append_csv_field(string& destination, const string& value)
        {
            if (value.empty())
                return;
            if (value.find_first_of(",\"\r\n") == string::npos)
            {
                destination += value;
                return;
            }

            destination += '"';
            for (char c : value)
            {
                if (c == '"')
                    destination += '"';
                destination += c;
            }
            destination += '"';
        }

        string format_float(double value)
        {
            // Fixed notation can require up to 309 integral digits for a double.
            char text[320];
            auto result = to_chars(text, text + sizeof(text), value, chars_format::fixed, 6);
            return string(text, result.ptr);
        }

        void append_capture_row(
            string& destination,
            const array<
                string,
                CaptureColumn_Count
            >& fields
        )
        {
            for (
                uint32_t i = 0;
                i < CaptureColumn_Count;
                i++
            )
            {
                if (i != 0)
                {
                    destination += ',';
                }
                append_csv_field(destination, fields[i]);
            }
            destination += '\n';
        }

        const char* queue_name(
            const RHI_Queue_Type type
        )
        {
            switch (type)
            {
                case RHI_Queue_Type::Graphics:
                    return "graphics";
                case RHI_Queue_Type::Compute:
                    return "compute";
                case RHI_Queue_Type::Copy:
                    return "copy";
                case RHI_Queue_Type::Present:
                    return "present";
                default:
                    return "none";
            }
        }

        float captured_block_duration(
            const char* name
        )
        {
            float duration = 0.0f;
            for (
                const TimeBlock& block :
                m_time_blocks_read
            )
            {
                if (
                    block.IsComplete() &&
                    block.GetType() ==
                        TimeBlockType::Cpu &&
                    block.GetName() &&
                    strcmp(
                        block.GetName(),
                        name
                    ) == 0
                )
                {
                    duration += block.GetDuration();
                }
            }
            return duration;
        }

        // Only the writer touches the stream until its future has completed.
        // Keep at most one full batch in flight, preserving order and applying
        // backpressure if the disk falls behind the second buffer.
        bool finish_capture_write()
        {
            if (!capture_writer.valid())
                return true;

            bool written = false;
            try
            {
                capture_writer.get();
                written = capture_stream.good();
            }
            catch (const exception&)
            {
                // A cancelled pool task leaves the batch available for retry.
            }
            capture_write_time_ms = writer_elapsed_ms;
            if (!written)
            {
                capture_buffer.insert(0, capture_writing);
                capture_error = "failed to write profiler capture";
            }
            capture_writing.clear();
            return written;
        }

        bool write_capture_buffer()
        {
            if (!finish_capture_write())
                return false;
            if (
                capture_buffer.empty() ||
                !capture_stream.is_open()
            )
            {
                return true;
            }

            capture_stream.write(
                capture_buffer.data(),
                static_cast<streamsize>(
                    capture_buffer.size()
                )
            );
            if (!capture_stream.good())
            {
                capture_error =
                    "failed to write profiler capture";
                return false;
            }
            capture_buffer.clear();
            return true;
        }

        // Worker timestamps can arrive one frame later. Serialize the completed
        // set so each row uses the metadata of the frame that submitted it.
        void read_pending_captures()
        {
            while (!pending_captures.empty() && pending_captures.front().resolved)
            {
                auto& capture = pending_captures.front();
                float gpu_busy_ms = 0.0f;
                bool gpu_valid = false;
                bool calibrated = true;
                double deviation_ms = 0.0;
                uint32_t invalid_gpu = 0;
                float first_gpu = numeric_limits<float>::max(), last_gpu = numeric_limits<float>::lowest();
                vector<pair<float, float>> gpu_intervals;
                const auto serialize_start = chrono::steady_clock::now();
                // A capture can contain hundreds of scopes per frame. Reuse one
                // row and serialize it immediately, instead of allocating a full
                // table of mostly empty strings before the next simulation tick.
                static string block_rows;
                block_rows.clear();
                const auto& rhi = capture.rhi;
                capture.frame[CaptureColumn_RhiDraws]             = to_string(rhi.draws);
                capture.frame[CaptureColumn_RhiDispatches]        = to_string(rhi.dispatches);
                capture.frame[CaptureColumn_RhiPipelineCount]     = to_string(rhi.pipeline_count);
                capture.frame[CaptureColumn_RhiTimestampsDropped] = to_string(rhi.timestamps_dropped);
                if (Profiler::TracksBarriersAndPipelineBinds())
                {
                    capture.frame[CaptureColumn_RhiBarriers]          = to_string(rhi.barrier_batches);
                    capture.frame[CaptureColumn_RhiLayoutTransitions] = to_string(rhi.layout_transitions);
                    capture.frame[CaptureColumn_RhiBindPipeline]      = to_string(rhi.pipeline_binds);
                }
                CaptureRow row;
                for (auto column : {CaptureColumn_CaptureFrame, CaptureColumn_EngineFrame, CaptureColumn_Api, CaptureColumn_Mode,
                    CaptureColumn_GpuTimingEnabled, CaptureColumn_RhiTimestampsDropped})
                    row[column] = capture.frame[column];
                row[CaptureColumn_RowType] = "block";
                for (size_t i = 0; i < capture.blocks.size(); i++)
                {
                    const TimeBlock& block = capture.blocks[i];
                    row[CaptureColumn_BlockIndex] = to_string(i);
                    row[CaptureColumn_BlockId] = to_string(block.GetId());
                    row[CaptureColumn_ParentId] = to_string(block.GetParentId());
                    row[CaptureColumn_TreeDepth] = to_string(block.GetTreeDepth());
                    row[CaptureColumn_Name] = block.GetName() ? block.GetName() : "";
                    row[CaptureColumn_BlockType] = block.GetType() == TimeBlockType::Cpu ? "cpu" : "gpu";
                    row[CaptureColumn_Queue] = queue_name(block.GetQueueType());
                    row[CaptureColumn_CpuScope] = block.IsRenderThread() ? "render_thread" : "main_thread";
                    row[CaptureColumn_StartMs] = format_float(block.GetStartMs());
                    row[CaptureColumn_EndMs] = format_float(block.GetEndMs());
                    row[CaptureColumn_DurationMs] = format_float(block.GetDuration());
                    if (block.GetType() != TimeBlockType::Gpu)
                    {
                        row[CaptureColumn_GpuTimingValid].clear();
                        row[CaptureColumn_GpuCalibrated].clear();
                        row[CaptureColumn_CalibrationDeviationMs].clear();
                        append_capture_row(block_rows, row);
                        continue;
                    }
                    row[CaptureColumn_GpuTimingValid] = block.IsTimingValid() ? "1" : "0";
                    gpu_valid |= block.IsTimingValid();
                    row[CaptureColumn_GpuCalibrated] = block.IsGpuCalibrated() ? "1" : "0";
                    row[CaptureColumn_CalibrationDeviationMs] = format_float(static_cast<float>(block.GetCalibrationDeviationMs()));
                    if (block.IsTimingValid())
                    {
                        first_gpu = min(first_gpu, block.GetStartMs());
                        last_gpu = max(last_gpu, block.GetEndMs());
                        calibrated &= block.IsGpuCalibrated();
                        deviation_ms = max(deviation_ms, block.GetCalibrationDeviationMs());
                    }
                    else ++invalid_gpu;
                    if (block.IsTimingValid()) gpu_intervals.emplace_back(block.GetStartMs(), block.GetEndMs());
                    append_capture_row(block_rows, row);
                }
                sort(gpu_intervals.begin(), gpu_intervals.end());
                float gpu_end_ms = numeric_limits<float>::lowest();
                for (const auto& [start_ms, end_ms] : gpu_intervals)
                {
                    gpu_busy_ms += max(0.0f, end_ms - max(start_ms, gpu_end_ms));
                    gpu_end_ms = max(gpu_end_ms, end_ms);
                }
                capture.frame[CaptureColumn_GpuTimingValid] = gpu_valid ? "1" : "0";
                capture.frame[CaptureColumn_GpuBusyMs] = gpu_valid && calibrated ? format_float(gpu_busy_ms) : "";
                capture.frame[CaptureColumn_GpuSpanMs] = gpu_valid && calibrated ? format_float(last_gpu - first_gpu) : "";
                capture.frame[CaptureColumn_GpuCalibrated] = gpu_valid && calibrated ? "1" : "0";
                capture.frame[CaptureColumn_CalibrationDeviationMs] = format_float(static_cast<float>(deviation_ms));
                capture.frame[CaptureColumn_InvalidGpuScopes] = to_string(invalid_gpu);
                capture.frame[CaptureColumn_ProfilerSerializeMs] = format_float(
                    chrono::duration<float, milli>(chrono::steady_clock::now() - serialize_start).count());
                append_capture_row(capture_buffer, capture.frame);
                capture_buffer += block_rows;
                pending_captures.pop_front();
            }
        }

        void record_capture_frame(
            const float profiler_readback_ms
        )
        {
            const uint64_t engine_frame = profiled_frame_number();
            const string api =
                Renderer::GetRhiApiType() ==
                    RHI_Api_Type::Vulkan ?
                        "vulkan" :
                    Renderer::GetRhiApiType() ==
                    RHI_Api_Type::Metal ?
                        "metal" :
                    Renderer::GetRhiApiType() ==
                    RHI_Api_Type::WebGpu ?
                        "webgpu" :
                        "d3d12";
            const bool gpu_timing_enabled =
                cvar_debug_gpu_timing.GetValue();
            const char* capture_mode =
                capture_gpu_sample_this_frame ?
                    "cpu_gpu_per_frame" :
                    "low_overhead_cpu_per_frame";
            PendingCapture capture;
            vector<pair<float, float>> waits;
            float cpu_elapsed_ms = 0.0f;
            for (const auto& block : m_time_blocks_read)
            {
                if (block.GetType() != TimeBlockType::Cpu || block.IsRenderThread()) continue;
                if (!block.HasParent()) cpu_elapsed_ms += block.GetDuration();
                else if (is_cpu_wait(block.GetName())) waits.emplace_back(block.GetStartMs(), block.GetEndMs());
            }
            sort(waits.begin(), waits.end());
            float wait_ms = 0.0f, wait_end_ms = numeric_limits<float>::lowest();
            for (const auto& [start, end] : waits)
            {
                wait_ms += max(0.0f, end - max(start, wait_end_ms));
                wait_end_ms = max(wait_end_ms, end);
            }
            const float acquire_ms = captured_block_duration("acquire_image_wait");
            const float submit_ms =
                captured_block_duration(
                    "queue_submit_graphics"
                ) +
                captured_block_duration(
                    "queue_submit_compute"
                ) +
                captured_block_duration(
                    "queue_submit_copy"
                ) +
                captured_block_duration(
                    "queue_submit_present"
                ) +
                captured_block_duration(
                    "queue_submit"
                );
            const float present_ms =
                captured_block_duration(
                    "frame_present"
                );

            array<
                string,
                CaptureColumn_Count
            > fields;
            fields[CaptureColumn_RowType] = "frame";
            fields[CaptureColumn_CaptureFrame] =
                to_string(capture_frame_count);
            fields[CaptureColumn_EngineFrame] =
                to_string(engine_frame);
            fields[CaptureColumn_ElapsedMs] =
                format_float(
                    Timer::GetTimeMs() -
                    capture_start_time_ms
                );
            fields[CaptureColumn_WallMs] =
                format_float(
                    frame_duration_ms
                );
            fields[CaptureColumn_CpuMs] = format_float(max(0.0f, cpu_elapsed_ms - wait_ms));
            fields[CaptureColumn_GpuBusyMs] =
                format_float(time_gpu_last);
            fields[CaptureColumn_PacingMs] =
                format_float(
                    static_cast<float>(Timer::GetPacingTimeMs())
                );
            fields[CaptureColumn_WaitMs] =
                format_float(wait_ms);
            fields[CaptureColumn_AcquireMs] =
                format_float(acquire_ms);
            fields[CaptureColumn_SubmitMs] =
                format_float(submit_ms);
            fields[CaptureColumn_PresentMs] =
                format_float(present_ms);
            fields[CaptureColumn_ProfilerReadbackMs] =
                format_float(profiler_readback_ms);
            // Report a completed disk write on the first frame that can see
            // its result without blocking, even for a short recording.
            if (capture_writer.valid() && capture_writer.wait_for(chrono::seconds(0)) == future_status::ready &&
                !finish_capture_write())
            {
                capture_requested = false;
                capture_stop_pending = true;
            }
            fields[
                CaptureColumn_ProfilerWriteMsPrevious
            ] =
                format_float(
                    capture_write_time_ms
                );
            capture_write_time_ms = 0.0f;
            fields[CaptureColumn_FrameAvgMs] =
                format_float(time_frame_avg);
            fields[CaptureColumn_FrameMinMs] =
                format_float(time_frame_min);
            fields[CaptureColumn_FrameMaxMs] =
                format_float(time_frame_max);
            fields[CaptureColumn_CpuAvgMs] =
                format_float(time_cpu_avg);
            fields[CaptureColumn_CpuMinMs] =
                format_float(time_cpu_min);
            fields[CaptureColumn_CpuMaxMs] =
                format_float(time_cpu_max);
            fields[CaptureColumn_GpuAvgMs] =
                format_float(time_gpu_avg);
            fields[CaptureColumn_GpuMinMs] =
                format_float(time_gpu_min);
            fields[CaptureColumn_GpuMaxMs] =
                format_float(time_gpu_max);
            fields[CaptureColumn_Fps] =
                format_float(m_fps);
            fields[CaptureColumn_FpsLimit] =
                format_float(Timer::GetFpsLimit());
            fields[CaptureColumn_FpsGenerated] =
                format_float(m_fps_generated);
            fields[CaptureColumn_FpsPresented] =
                format_float(m_fps + m_fps_generated);
            fields[CaptureColumn_InputLatencyMs] =
                format_float(latency_published_ms);
            fields[CaptureColumn_FrameGenerationLatencyMs] =
                format_float(latency_hold_published_ms);
            fields[CaptureColumn_CpuStutter] =
                is_stuttering_cpu ? "1" : "0";
            fields[CaptureColumn_GpuStutter] =
                is_stuttering_gpu ? "1" : "0";
            fields[CaptureColumn_IncompleteBlocks] =
                to_string(incomplete_blocks_last);
            const auto& metadata = pending_timelines.back().metadata;
            const auto& usage = metadata.usage;
            if (usage.cpu_process >= 0.0f) fields[CaptureColumn_CpuProcessPct] = format_float(usage.cpu_process);
            if (usage.cpu_system >= 0.0f)  fields[CaptureColumn_CpuSystemPct]  = format_float(usage.cpu_system);
            if (usage.gpu_process >= 0.0f) fields[CaptureColumn_GpuProcessPct] = format_float(usage.gpu_process);
            if (usage.gpu_system >= 0.0f)  fields[CaptureColumn_GpuSystemPct]  = format_float(usage.gpu_system);
            fields[CaptureColumn_VramAllocatedMb] = format_float(metadata.vram_used_mb);
            fields[CaptureColumn_VramAvailableMb] = format_float(metadata.vram_budget_mb);
            fields[CaptureColumn_VramTotalMb] =
                format_float(
                    static_cast<double>(
                        RHI_Device::MemoryGetTotalMb()
                    )
                );
            fields[CaptureColumn_RamAllocatedMb] =
                format_float(
                    Allocator::GetMemoryAllocatedMb()
                );
            fields[CaptureColumn_RamPeakMb] =
                format_float(
                    Allocator::
                        GetMemoryAllocatedPeakMb()
                );
            fields[CaptureColumn_RamProcessMb] = format_float(metadata.ram_used_mb);
            fields[CaptureColumn_RamAvailableMb] =
                format_float(
                    Allocator::GetMemoryAvailableMb()
                );
            fields[CaptureColumn_RamTotalMb] =
                format_float(
                    Allocator::GetMemoryTotalMb()
                );
            fields[CaptureColumn_Api] = api;
            fields[CaptureColumn_Mode] =
                capture_mode;
            fields[CaptureColumn_GpuTimingEnabled] =
                gpu_timing_enabled ? "1" : "0";
            fields[CaptureColumn_CpuScope] =
                "main_thread";

            capture.frame = move(fields);
            capture.rhi = Profiler::m_rhi;
            capture.blocks = move(m_time_blocks_read);
            pending_captures.push_back(move(capture));
            capture_frame_count++;

            if (!capture_stop_pending && capture_buffer.size() >= capture_buffer_flush_size)
            {
                // Let the next batch grow through short disk stalls without blocking a frame.
                // Above the limit, wait for the writer instead of dropping capture rows.
                if (capture_writer.valid() && capture_buffer.size() < 32 * capture_buffer_flush_size &&
                    capture_writer.wait_for(chrono::seconds(0)) != future_status::ready)
                    return;
                if (!finish_capture_write())
                {
                    capture_requested = false;
                    capture_stop_pending = true;
                    return;
                }
                capture_buffer.swap(capture_writing);
                capture_writer = ThreadPool::AddTask([]()
                {
                    const auto start = chrono::steady_clock::now();
                    capture_stream.write(capture_writing.data(), static_cast<streamsize>(capture_writing.size()));
                    writer_elapsed_ms = chrono::duration<float, milli>(chrono::steady_clock::now() - start).count();
                });
            }
        }

        void close_capture()
        {
            const auto write_start =
                chrono::steady_clock::now();
            bool write_succeeded =
                write_capture_buffer();
            if (
                !write_succeeded &&
                capture_stream.is_open()
            )
            {
                capture_stream.clear();
                write_succeeded =
                    write_capture_buffer();
                if (write_succeeded)
                {
                    capture_error.clear();
                }
            }
            const float final_write_ms =
                static_cast<float>(
                    chrono::duration<double, milli>(
                        chrono::steady_clock::now() -
                        write_start
                    ).count()
                );
            if (write_succeeded)
            {
                array<
                    string,
                    CaptureColumn_Count
                > fields;
                fields[CaptureColumn_RowType] =
                    "capture_end";
                fields[CaptureColumn_CaptureFrame] =
                    to_string(capture_frame_count);
                fields[CaptureColumn_ElapsedMs] =
                    format_float(
                        Timer::GetTimeMs() -
                        capture_start_time_ms
                    );
                fields[
                    CaptureColumn_ProfilerWriteMsPrevious
                ] =
                    format_float(final_write_ms);
                append_capture_row(
                    capture_buffer,
                    fields
                );
                if (!write_capture_buffer())
                {
                    capture_stream.clear();
                    if (write_capture_buffer())
                    {
                        capture_error.clear();
                    }
                }
            }
            if (capture_stream.is_open())
            {
                capture_stream.flush();
                capture_stream.close();
            }

            capture_requested = false;
            capture_this_frame = false;
            capture_gpu_sample_this_frame = false;
            capture_stop_pending = false;
            capture_reset_metrics_pending = false;
            if (capture_error.empty())
            {
                SP_LOG_INFO(
                    "profiler capture saved to %s",
                    capture_file_path.c_str()
                );
            }
            else
            {
                SP_LOG_ERROR(
                    "%s, partial capture is at %s",
                    capture_error.c_str(),
                    capture_file_path.c_str()
                );
            }
        }

        // Input latency is the age of the sample that produced the frame now scanning out.
        // Input::Tick stamps the sample. The display time is the swapchain's present
        // statistics on D3D12, or the window composition clock on Vulkan.
        struct InputLatency
        {
            static constexpr uint32_t capacity = 64;
            static constexpr uint32_t image_capacity = 8;

            struct IdStamp
            {
                uint64_t id = 0;
                int64_t input_qpc = 0;
            };

            struct ImageStamp
            {
                uint64_t sequence = 0;
                uint32_t image = 0;
                int64_t input_qpc = 0;
                bool live = false;
            };

            int64_t input_qpc = 0;
            bool input_valid = false;
            double qpc_to_ms = 0.0;
            float milliseconds = 0.0f;
            // frame generation presents the interpolated frame first and the rendered one half a rendered frame later,
            // the display clocks only see the present call, so that hold is added, the interpolation gpu time is not
            float hold_ms = 0.0f;
            bool valid = false;
            bool display_clock = false;
            bool logged = false;
            bool dxgi_live = false;

            struct PendingStamp
            {
                int64_t input_qpc = 0;
                int64_t present_qpc = 0;
            };

            IdStamp id_stamps[capacity] = {};
            PendingStamp pending[capacity] = {};
            uint32_t pending_head = 0;
            uint32_t pending_count = 0;
            bool logged_clock = false;
            bool desktop_clock = false;

            ImageStamp images[image_capacity] = {};
            uint64_t image_sequence = 0;

            void ensure_frequency()
            {
#ifdef _WIN32
                if (qpc_to_ms != 0.0)
                {
                    return;
                }
                LARGE_INTEGER frequency;
                QueryPerformanceFrequency(&frequency);
                qpc_to_ms = 1000.0 / static_cast<double>(frequency.QuadPart);
#else
                (void)this;
#endif
            }

            void accept(const int64_t sample_qpc, const uint64_t display_qpc)
            {
                if (sample_qpc <= 0 || display_qpc <= static_cast<uint64_t>(sample_qpc))
                {
                    return;
                }
                const double ms = static_cast<double>(display_qpc - static_cast<uint64_t>(sample_qpc)) * qpc_to_ms + static_cast<double>(hold_ms);
                if (ms < 0.5 || ms > 500.0)
                {
                    return;
                }
                milliseconds = valid ? milliseconds + (static_cast<float>(ms) - milliseconds) * 0.25f : static_cast<float>(ms);
                valid = true;
                display_clock = true;
                if (!logged)
                {
                    SP_LOG_INFO("Input latency %.1f ms", milliseconds);
                    logged = true;
                }
            }

            void push_pending(const int64_t present_qpc)
            {
                if (pending_count == capacity)
                {
                    pending_head = (pending_head + 1) % capacity;
                    pending_count--;
                }
                PendingStamp& stamp = pending[(pending_head + pending_count) % capacity];
                stamp.input_qpc = input_qpc;
                stamp.present_qpc = present_qpc;
                pending_count++;
            }

            void remember_image(uint32_t image)
            {
                ImageStamp& slot = images[image_sequence % image_capacity];
                slot.sequence = image_sequence;
                slot.image = image;
                slot.input_qpc = input_qpc;
                slot.live = true;
                image_sequence++;
            }

            void release_image(uint32_t image)
            {
                if (display_clock)
                {
                    return;
                }
                ImageStamp* released = nullptr;
                for (ImageStamp& stamp : images)
                {
                    if (stamp.live && stamp.image == image && (released == nullptr || stamp.sequence < released->sequence))
                    {
                        released = &stamp;
                    }
                }
                if (released == nullptr)
                {
                    return;
                }
                ImageStamp* successor = nullptr;
                for (ImageStamp& stamp : images)
                {
                    if (stamp.live && stamp.sequence == released->sequence + 1)
                    {
                        successor = &stamp;
                        break;
                    }
                }
                released->live = false;
                if (successor == nullptr)
                {
                    return;
                }
#ifdef _WIN32
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                accept(successor->input_qpc, static_cast<uint64_t>(now.QuadPart));
#else
                (void)successor;
#endif
            }

            void push_id(uint64_t id)
            {
                if (id == 0)
                {
                    return;
                }
                IdStamp& stamp = id_stamps[id % capacity];
                stamp.id = id;
                stamp.input_qpc = input_qpc;
            }

            void report_id(uint64_t id, uint64_t display_qpc)
            {
                if (id == 0)
                {
                    return;
                }
                const IdStamp& stamp = id_stamps[id % capacity];
                if (stamp.id != id)
                {
                    return;
                }
                accept(stamp.input_qpc, display_qpc);
            }

#if defined(API_GRAPHICS_D3D12)
            bool poll_dxgi(void* swapchain_pointer)
            {
                IDXGISwapChain* swapchain = static_cast<IDXGISwapChain*>(swapchain_pointer);
                UINT present_count = 0;
                if (FAILED(swapchain->GetLastPresentCount(&present_count)))
                {
                    return false;
                }
                push_id(present_count);
                DXGI_FRAME_STATISTICS stats = {};
                const HRESULT result = swapchain->GetFrameStatistics(&stats);
                if (result == DXGI_ERROR_FRAME_STATISTICS_DISJOINT)
                {
                    return true;
                }
                if (FAILED(result))
                {
                    return false;
                }
                dxgi_live = true;
                if (stats.PresentCount != 0 && stats.SyncQPCTime.QuadPart > 0)
                {
                    report_id(stats.PresentCount, static_cast<uint64_t>(stats.SyncQPCTime.QuadPart));
                }
                return true;
            }
#endif

            void poll_dwm()
            {
#ifdef _WIN32
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                // Per-window timing returns E_INVALIDARG on this OS, including for ordinary top-level windows.
                // The desktop clock still reports qpcVBlank, which is the scanout start.
                DWM_TIMING_INFO info = {};
                info.cbSize = sizeof(info);
                HWND hwnd = nullptr;
                if (!desktop_clock)
                {
                    hwnd = static_cast<HWND>(Window::GetHandleRaw());
                }
                HRESULT timing = DwmGetCompositionTimingInfo(hwnd, &info);
                if (FAILED(timing) && hwnd != nullptr)
                {
                    desktop_clock = true;
                    info = {};
                    info.cbSize = sizeof(info);
                    timing = DwmGetCompositionTimingInfo(nullptr, &info);
                }
                if (!logged_clock)
                {
                    logged_clock = true;
                    SP_LOG_INFO("Input latency clock: hr 0x%08lx desktop %d qpc_displayed %llu qpc_vblank %llu qpc_now %lld", static_cast<unsigned long>(timing), desktop_clock ? 1 : 0, static_cast<unsigned long long>(info.qpcFrameDisplayed), static_cast<unsigned long long>(info.qpcVBlank), static_cast<long long>(now.QuadPart));
                }
                if (FAILED(timing))
                {
                    return;
                }
                // the frame on screen is the newest present that was queued before this scanout
                push_pending(now.QuadPart);
                const uint64_t display_qpc = info.qpcFrameDisplayed != 0 ? info.qpcFrameDisplayed : info.qpcVBlank;
                if (display_qpc == 0)
                {
                    return;
                }
                int64_t matched_input = 0;
                int64_t matched_present = -1;
                for (uint32_t i = 0; i < pending_count; i++)
                {
                    const PendingStamp& stamp = pending[(pending_head + i) % capacity];
                    if (stamp.present_qpc <= static_cast<int64_t>(display_qpc) && stamp.present_qpc > matched_present)
                    {
                        matched_present = stamp.present_qpc;
                        matched_input = stamp.input_qpc;
                    }
                }
                if (matched_present >= 0)
                {
                    accept(matched_input, display_qpc);
                }
#else
                (void)0;
#endif
            }
        };

        InputLatency input_latency;
        int64_t sampled_input_qpc = 0;

        // Freeze the input that produced this frame before the main thread can sample the next one.
        void prepare_present()
        {
            input_latency.input_qpc = sampled_input_qpc;
            input_latency.input_valid = sampled_input_qpc != 0;
            input_latency.hold_ms = m_fps_generated > 0.0f && m_fps > 0.0f ? 500.0f / m_fps : 0.0f;
        }

        // Only read the presentation clock synchronously or after joining the render thread.
        void publish_latency()
        {
            latency_published_ms      = input_latency.valid ? input_latency.milliseconds : 0.0f;
            latency_hold_published_ms = input_latency.hold_ms;
        }

        void capture_latency(Profiler::FrameMetadata& metadata)
        {
            metadata.latency_valid = latency_published_ms > 0.0f;
            metadata.latency_ms    = latency_published_ms;
            metadata.fg_latency_ms = latency_hold_published_ms;
        }

        float target_refresh_rate()
        {
            const float hz = Timer::GetFpsLimitType() == FpsLimitType::Unlocked ? Display::GetRefreshRate() : Timer::GetFpsLimit();
            return hz > 0.0f ? hz : 60.0f;
        }

        Profiler::FrameMetadata capture_view()
        {
            Profiler::FrameMetadata meta;
            meta.path_tracing       = Renderer::IsPathTracingActive();
            meta.dynamic_resolution = !meta.path_tracing && cvar_dynamic_resolution.GetValueAs<bool>() && !Renderer::IsStereoView();
            meta.restir             = !meta.path_tracing && Renderer::IsRestirActive();
            meta.rt_gi              = !meta.path_tracing && Renderer::IsRayTracedGiActive();
            meta.rt_reflections     = !meta.path_tracing && Renderer::IsRayTracedReflectionsActive();
            meta.rt_shadows         = !meta.path_tracing && Renderer::IsRayTracedShadowsActive();
            const auto& resolution  = meta.path_tracing ? Renderer::GetResolutionOutput() : Renderer::GetResolutionRender();
            const float scale       = meta.path_tracing ? 1.0f : Renderer::GetResolutionScale();
            meta.width              = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution.x), scale);
            meta.height             = Renderer::GetScaledDimension(static_cast<uint32_t>(resolution.y), scale);
            return meta;
        }

        Profiler::FrameMetadata capture_metadata()
        {
            const bool dispatched   = rt_frame_start_cpu == frame_start_cpu;
            auto meta               = dispatched ? dispatched_view : capture_view();
            meta.render_thread      = dispatched;
            meta.target_hz          = target_refresh_rate();
            meta.presents           = Timer::GetPresentsPerFrame();
            meta.budget_ms          = 1000.0f * static_cast<float>(meta.presents) / meta.target_hz;
            meta.unlocked           = Timer::GetFpsLimitType() == FpsLimitType::Unlocked;
            meta.vsync              = cvar_vsync.GetValueAs<bool>();
            meta.fps_rendered       = m_fps;
            meta.fps_generated      = m_fps_generated;
            meta.ram_used_mb        = Allocator::GetMemoryProcessUsedMb();
            meta.vram_used_mb       = static_cast<float>(RHI_Device::MemoryGetAllocatedMb());
            meta.vram_budget_mb     = static_cast<float>(RHI_Device::MemoryGetAvailableMb());
            meta.usage              = hardware_monitor::GetUsage();
            if (!dispatched)
                capture_latency(meta);
            return meta;
        }

    }

    void Profiler::Initialize()
    {
        m_time_blocks_write.reserve(
            initial_timeblock_capacity
        );
        m_time_blocks_read.reserve(
            initial_timeblock_capacity
        );
        profiling_thread_id =
            this_thread::get_id();
        cpu_name = get_cpu_name();
    }

    void Profiler::Shutdown()
    {
        hardware_monitor::Shutdown();
        // Shutdown is allowed to drain GPU work; the render loop never waits for profiling.
        if (!pending_captures.empty())
        {
            RenderThread::WaitForIdle();
            RHI_Device::QueueWaitAll();
            CommitRenderThreadBlocks();
        }
        read_pending_captures();
        pending_timelines.clear();
        ProfilerTrace::Reset();
        if (capture_writer.valid() || capture_stream.is_open())
        {
            close_capture();
        }
    }

    bool Profiler::StartRecording()
    {
        if (
            capture_writer.valid() || capture_stream.is_open() ||
            capture_stop_pending
        )
        {
            return false;
        }

        capture_error.clear();
        capture_file_path.clear();
        capture_buffer.clear();
        capture_buffer.reserve(
            capture_buffer_flush_size *
            2
        );
        capture_writing.reserve(capture_buffer_flush_size * 2);
        capture_frame_count = 0;
        capture_start_time_ms = Timer::GetTimeMs();
        capture_write_time_ms = 0.0f;

        capture_file_path =
            FileSystem::GetExecutableDirectory() +
            "/profiler.csv";
        capture_stream.open(
            capture_file_path,
            ios::binary |
                ios::out |
                ios::trunc
        );
        if (!capture_stream.is_open())
        {
            capture_error =
                "failed to open profiler capture file";
            return false;
        }

        capture_buffer =
            "row_type,capture_frame,engine_frame,elapsed_ms,"
            "block_index,block_id,parent_id,tree_depth,"
            "name,block_type,queue,start_ms,end_ms,"
            "duration_ms,wall_ms,cpu_active_ms,gpu_busy_ms,"
            "pacing_ms,wait_ms,acquire_ms,submit_ms,"
            "present_ms,profiler_readback_ms,"
            "profiler_block_serialize_ms,"
            "profiler_write_ms_previous,frame_avg_ms,"
            "frame_min_ms,frame_max_ms,cpu_avg_ms,"
            "cpu_min_ms,cpu_max_ms,gpu_avg_ms,"
            "gpu_min_ms,gpu_max_ms,fps,fps_limit,"
            "cpu_stutter,gpu_stutter,incomplete_blocks,"
            "rhi_draws,rhi_dispatches,rhi_barriers,"
            "rhi_layout_transitions,rhi_bind_pipeline,rhi_timestamps_dropped,"
            "rhi_pipeline_count,vram_allocated_mb,"
            "vram_available_mb,vram_total_mb,"
            "ram_allocated_mb,ram_peak_mb,"
            "ram_process_mb,ram_available_mb,"
            "ram_total_mb,api,capture_mode,"
            "gpu_timing_enabled,gpu_timing_valid,"
            "cpu_scope,gpu_span_ms,gpu_calibrated,calibration_deviation_ms,invalid_gpu_scopes,"
            "fps_generated,fps_presented,input_latency_ms,frame_generation_latency_ms,"
            "cpu_process_pct,cpu_system_pct,gpu_process_pct,gpu_system_pct\n";
        if (!write_capture_buffer())
        {
            close_capture();
            return false;
        }
        capture_requested = true;
        capture_stop_pending = false;
        capture_reset_metrics_pending = true;
        SP_LOG_INFO(
            "profiler capture recording to %s",
            capture_file_path.c_str()
        );
        return true;
    }

    void Profiler::StopRecording()
    {
        if (!capture_writer.valid() && !capture_stream.is_open())
        {
            return;
        }

        capture_requested = false;
        capture_stop_pending = true;
    }

    bool Profiler::IsRecording()
    {
        return capture_requested;
    }

    bool Profiler::IsRecordingStopping()
    {
        return capture_stop_pending;
    }

    uint64_t Profiler::GetRecordedFrameCount()
    {
        return capture_frame_count;
    }

    const string& Profiler::GetRecordingFilePath()
    {
        return capture_file_path;
    }

    const string& Profiler::GetRecordingError()
    {
        return capture_error;
    }

    void Profiler::MarkInputSample()
    {
#ifdef _WIN32
        input_latency.ensure_frequency();
        LARGE_INTEGER tick;
        QueryPerformanceCounter(&tick);
        sampled_input_qpc = tick.QuadPart;
#endif
    }

    void Profiler::MarkPresented(uint32_t image_index, void* dxgi_swapchain)
    {
        if (this_thread::get_id() == profiling_thread_id)
            prepare_present();
        if (!input_latency.input_valid)
        {
            return;
        }
        input_latency.remember_image(image_index);
#if defined(API_GRAPHICS_D3D12)
        // the ffx proxy swapchain presents from its own thread, its present counts do not match ours
        if (dxgi_swapchain != nullptr && !RHI_FrameGeneration::IsActive() && input_latency.poll_dxgi(dxgi_swapchain))
        {
            return;
        }
#else
        (void)dxgi_swapchain;
#endif
        input_latency.poll_dwm();
    }

    void Profiler::MarkImageReleased(uint32_t image_index)
    {
        input_latency.release_image(image_index);
    }

    float Profiler::GetInputLatencyMs()
    {
        return latency_published_ms;
    }

    bool Profiler::HasInputLatency()
    {
        return latency_published_ms > 0.0f;
    }

    float Profiler::GetFrameGenerationLatencyMs()
    {
        return latency_hold_published_ms;
    }

    void Profiler::FrameStart()
    {
        const double now = RHI_Device::GetCpuTimestampMs();
        if (frame_start_cpu != 0.0)
        {
            const float wall_ms = static_cast<float>(now - frame_start_cpu);
            if (timeline_needs_wall && !pending_timelines.empty()) pending_timelines.back().duration = wall_ms;
            timeline_needs_wall = false;
            if (capture_this_frame && !pending_captures.empty())
                pending_captures.back().frame[CaptureColumn_WallMs] = format_float(wall_ms);
        }
        frame_start_cpu = now;
        if (
            capture_requested &&
            capture_reset_metrics_pending
        )
        {
            ClearMetrics();
            capture_reset_metrics_pending = false;
        }
        capture_this_frame = capture_requested;
        // Consecutive GPU samples are necessary for diagnosing short stalls.
        capture_gpu_sample_this_frame = capture_this_frame && cvar_debug_gpu_timing.GetValue();
        if (capture_this_frame || (continuous && is_visualized) || (ProfilerTrace::RemoteContinuous() && !ProfilerTrace::IsPaused())) poll = true;
        if (poll && cvar_debug_gpu_timing.GetValue())
        {
            for (RHI_Queue_Type queue : {RHI_Queue_Type::Graphics, RHI_Queue_Type::Compute, RHI_Queue_Type::Copy})
                gpu_calibrations[static_cast<size_t>(queue)] = RHI_Device::GetTimestampCalibration(queue);
        }
    }

    float Profiler::GetCpuOffsetMs(double time_ms)
    {
        return static_cast<float>(time_ms - frame_start_cpu);
    }

    double Profiler::GetFrameStartMs()
    {
        return this_thread::get_id() == render_thread_id ? rt_frame_start_cpu : frame_start_cpu;
    }
    const RHI_TimestampCalibration& Profiler::GetGpuCalibration(RHI_Queue_Type queue)
    {
        static const RHI_TimestampCalibration unavailable;
        const size_t index = static_cast<size_t>(queue);
        const auto& calibrations = this_thread::get_id() == render_thread_id ? rt_gpu_calibrations : gpu_calibrations;
        return index < calibrations.size() ? calibrations[index] : unavailable;
    }
    void Profiler::SetContinuous(bool enabled) { continuous = enabled; }
    bool Profiler::IsContinuous() { return continuous; }
    bool Profiler::IsCpuWait(const char* name) { return is_cpu_wait(name); }
    uint64_t Profiler::GetCapturedFrameNumber() { return captured_engine_frame; }
    double Profiler::GetCapturedFrameStartMs() { return captured_frame_start_ms; }
    uint32_t Profiler::GetCapturedIncompleteCount() { return captured_incomplete; }
    const Profiler::RhiMetrics& Profiler::GetCapturedRhiMetrics() { return captured_rhi; }
    const Profiler::FrameMetadata& Profiler::GetCapturedMetadata() { return captured_metadata; }

    bool Profiler::TracksBarriersAndPipelineBinds()
    {
        const RHI_Api_Type api = RHI_Device::GetApiType();
        return api == RHI_Api_Type::Vulkan || api == RHI_Api_Type::D3d12;
    }

    float Profiler::GetFrameDurationMs()
    {
        return frame_duration_ms;
    }

    float Profiler::GetCapturedFrameDurationMs()
    {
        return captured_frame_duration_ms;
    }

    float Profiler::GetCapturedPacingTimeMs()
    {
        return captured_pacing_time_ms;
    }

    void Profiler::PostTick()
    {
        // Count every completed frame, including pacing and stalls. Averaging
        // frame counts over elapsed time avoids bias from averaging reciprocal deltas.
        const double delta_sec = Timer::GetDeltaTimeRealSec();
        if (delta_sec > 0.0)
        {
            fps_elapsed_sec += delta_sec;
            pacing_elapsed_ms += Timer::GetPacingTimeMs();
            fps_frame_count++;
            if (fps_elapsed_sec >= fps_update_interval_sec)
            {
                const uint64_t generated = RHI_FrameGeneration::GetGeneratedFrameCount();
                m_fps                    = static_cast<float>(fps_frame_count / fps_elapsed_sec);
                pacing_avg_ms            = static_cast<float>(pacing_elapsed_ms / fps_frame_count);
                pacing_elapsed_ms        = 0.0;
                m_fps_generated          = static_cast<float>(static_cast<double>(generated - fps_generated_start) / fps_elapsed_sec);
                fps_generated_start      = generated;
                fps_elapsed_sec          = 0.0;
                fps_frame_count          = 0;
            }
        }

        // measure frame duration for timeline
        frame_duration_ms = GetCpuOffsetMs(RHI_Device::GetCpuTimestampMs());

        if (rt_frame_start_cpu != frame_start_cpu)
            publish_latency();
        if (joined_frame_start != frame_start_cpu)
            resolve_pending_samples();
        read_pending_captures();

        // CPU capture is immediate; GPU samples resolve when their submission completes.
        const bool sampled_frame = poll;
        float profiler_readback_ms = 0.0f;
        if (sampled_frame)
        {
            poll = false;
            const auto readback_start =
                chrono::steady_clock::now();
            ReadTimeBlocks();
            if (capture_this_frame)
            {
                profiler_readback_ms =
                    static_cast<float>(
                        chrono::duration<double, milli>(
                            chrono::steady_clock::now() -
                            readback_start
                        ).count()
                    );
            }
        }

        // Consume each sample once. Reusing old blocks every render frame biases
        // averages and can pair a delayed GPU sample with a different CPU frame.
        if (metrics_revision != capture_revision)
        {
            metrics_revision = capture_revision;
            time_cpu_last     = 0.0f;
            float time_rt_root = 0.0f;
            float time_gpu_busy = 0.0f;
            bool gpu_present = false, gpu_calibrated = true;
            vector<pair<float, float>> cpu_wait_intervals;
            vector<pair<float, float>> rt_wait_intervals;
            vector<pair<float, float>> gpu_busy_intervals;
            for (const TimeBlock& time_block : published_time_blocks)
            {
                if (!time_block.IsComplete() || !time_block.IsTimingValid())
                {
                    continue;
                }
                if (
                    time_block.GetType() ==
                        TimeBlockType::Cpu
                )
                {
                    const bool is_rt_block = time_block.IsRenderThread();
                    if (!time_block.HasParent())
                    {
                        if (is_rt_block)
                        {
                            time_rt_root += time_block.GetDuration();
                        }
                        else
                        {
                            time_cpu_last += time_block.GetDuration();
                        }
                    }
                    else if (
                        is_cpu_wait(
                            time_block.GetName()
                        )
                    )
                    {
                        if (is_rt_block)
                        {
                            rt_wait_intervals.emplace_back(
                                time_block.GetStartMs(),
                                time_block.GetEndMs()
                            );
                        }
                        else
                        {
                            cpu_wait_intervals.emplace_back(
                                time_block.GetStartMs(),
                                time_block.GetEndMs()
                            );
                        }
                    }
                }
                // Merge queue intervals below: overlapping graphics and compute
                // occupy the same wall time and must not be counted twice.
                if (
                    time_block.GetType() ==
                        TimeBlockType::Gpu
                )
                {
                    gpu_present = true;
                    gpu_calibrated &= time_block.IsGpuCalibrated();
                    gpu_busy_intervals.emplace_back(time_block.GetStartMs(), time_block.GetEndMs());
                }
            }

            sort(gpu_busy_intervals.begin(), gpu_busy_intervals.end());
            float gpu_end_ms = numeric_limits<float>::lowest();
            for (const auto& [start_ms, end_ms] : gpu_busy_intervals)
            {
                time_gpu_busy += max(0.0f, end_ms - max(start_ms, gpu_end_ms));
                gpu_end_ms = max(gpu_end_ms, end_ms);
            }

            sort(
                cpu_wait_intervals.begin(),
                cpu_wait_intervals.end()
            );
            float wait_end_ms = 0.0f;
            for (
                const auto& [start_ms, end_ms] :
                    cpu_wait_intervals
            )
            {
                if (end_ms <= wait_end_ms)
                {
                    continue;
                }

                time_cpu_last -=
                    end_ms -
                    max(start_ms, wait_end_ms);
                wait_end_ms = end_ms;
            }
            time_cpu_last =
                max(time_cpu_last, 0.0f);

            sort(rt_wait_intervals.begin(), rt_wait_intervals.end());
            float rt_wait_end_ms = numeric_limits<float>::lowest();
            float rt_active_ms   = time_rt_root;
            for (const auto& [start_ms, end_ms] : rt_wait_intervals)
            {
                if (end_ms <= rt_wait_end_ms)
                {
                    continue;
                }
                rt_active_ms -= end_ms - max(start_ms, rt_wait_end_ms);
                rt_wait_end_ms = end_ms;
            }
            time_rt_active_last = max(rt_active_ms, 0.0f);

            const bool has_gpu_sample = gpu_present && gpu_calibrated;
            time_gpu_last = has_gpu_sample ? time_gpu_busy : 0.0f;

            time_frame_last = captured_frame_duration_ms;
            const bool has_history =
                timing_sample_count > 0;
            is_stuttering_cpu =
                has_history &&
                time_cpu_last >
                (
                    time_cpu_avg +
                    stutter_delta_ms
                );
            is_stuttering_gpu =
                has_history &&
                has_gpu_sample &&
                time_gpu_last >
                (
                    time_gpu_avg +
                    stutter_delta_ms
                );

            if (!has_history)
            {
                time_cpu_avg = time_cpu_last;
                time_cpu_min = time_cpu_last;
                time_cpu_max = time_cpu_last;
                if (has_gpu_sample)
                {
                    time_gpu_avg = time_gpu_last;
                    time_gpu_min = time_gpu_last;
                    time_gpu_max = time_gpu_last;
                }
                time_frame_avg = time_frame_last;
                time_frame_min = time_frame_last;
                time_frame_max = time_frame_last;
            }
            else
            {
                time_cpu_avg =
                    time_cpu_avg * weight_history +
                    time_cpu_last * weight_delta;
                time_cpu_min =
                    min(time_cpu_min, time_cpu_last);
                time_cpu_max =
                    max(time_cpu_max, time_cpu_last);
                if (has_gpu_sample)
                {
                    time_gpu_avg = time_gpu_avg > 0.0f ? time_gpu_avg * weight_history + time_gpu_last * weight_delta : time_gpu_last;
                    time_gpu_min =
                        min(time_gpu_min, time_gpu_last);
                    time_gpu_max =
                        max(time_gpu_max, time_gpu_last);
                }
                time_frame_avg =
                    time_frame_avg * weight_history +
                    time_frame_last * weight_delta;
                time_frame_min =
                    min(time_frame_min, time_frame_last);
                time_frame_max =
                    max(time_frame_max, time_frame_last);
            }
            timing_sample_count++;
        }

        if (
            capture_this_frame &&
            sampled_frame
        )
        {
            record_capture_frame(
                profiler_readback_ms
            );
        }

        if (capture_stop_pending && pending_captures.empty())
        {
            close_capture();
        }

        // Arm the worker's CPU sample one frame ahead, so a periodic capture
        // contains the worker that the sampled main frame actually joins.
        poll = poll_next_frame;
        time_since_profiling_sec += static_cast<float>(Timer::GetDeltaTimeRealSec());
        poll_next_frame = time_since_profiling_sec >= profiling_interval_sec;
        if (poll_next_frame)
        {
            time_since_profiling_sec = 0.0f;
        }

        // Keep ordinary headless captures free of UI.
        if (!Engine::IsHeadless())
        {
            DrawCompilationProgress();
        }

        performance_metrics_rect = {};
        const bool overlay = cvar_performance_metrics.GetValueAs<bool>() && (!Engine::IsHeadless() || Engine::HasArgument("--headless-ui"));
        const bool profiling = capture_requested || ((is_visualized || ProfilerTrace::RemoteContinuous()) && !ProfilerTrace::IsPaused());
        hardware_monitor::SetEnabled(cvar_performance_usage.GetValueAs<bool>() && (profiling || (overlay && cvar_performance_metrics.GetValue() < 2.0f)));
        if (overlay)
        {
            DrawPerformanceMetrics();
        }

        m_rhi = {};
    }

    void Profiler::ReadTimeBlocks()
    {
        vector<TimeBlock> blocks;
        blocks.reserve(m_time_blocks_write.size());
        // The frame number is stable after joining the previous render. Early main-thread
        // scopes start before that join, so assign their origin here rather than at Begin.
        const uint64_t frame_number = profiled_frame_number();
        incomplete_blocks_last = joined_frame_start == frame_start_cpu ? joined_incomplete_cpu : 0;
        for (TimeBlock& block : m_time_blocks_write)
        {
            if (!block.GetName()) continue;
            if (!block.IsComplete())
            {
                incomplete_blocks_last++;
                continue;
            }
            if (!block.IsRenderThread())
                block.SetOrigin(frame_number, false);
            blocks.push_back(block);
        }
        m_time_blocks_write.clear();
        open_time_blocks.clear();
        // Keep a separate published snapshot: the UI never sees unresolved GPU
        // placeholders, including while CSV recording is active.
        if (pending_timelines.size() >= 120) pending_timelines.pop_front();
        timeline_needs_wall = true;
        if (rt_frame_start_cpu != frame_start_cpu)
            m_rhi.pipeline_count = RHI_Device::GetPipelineCount();
        pending_timelines.push_back({blocks, frame_duration_ms, static_cast<float>(Timer::GetPacingTimeMs()),
            frame_number, incomplete_blocks_last, m_rhi, frame_start_cpu, capture_metadata()});
        if (capture_this_frame) m_time_blocks_read = move(blocks);
    }

    void Profiler::SetRenderThreadId(thread::id id)
    {
        render_thread_id = id;
    }

    void Profiler::BeginRenderThreadFrame()
    {
        m_rt_time_blocks_write.clear();
        open_rt_time_blocks.clear();
        prepare_present();
        // Resolution limits can query the vendor upscaler. Snapshot before handing it to the worker.
        if (poll)
            dispatched_view = capture_view();
        // snapshot main thread's poll & gpu-sample flags at frame dispatch (happens-before via RenderThread::Submit)
        rt_poll               = poll || poll_next_frame;
        rt_capture_gpu_sample = poll && (!capture_this_frame || capture_gpu_sample_this_frame);
        // FrameStart can refresh both clocks while the worker is still recording.
        rt_frame_start_cpu    = frame_start_cpu;
        rt_frame_number       = profiled_frame_number();
        rt_gpu_calibrations   = gpu_calibrations;
        rt_recording          = capture_this_frame;

        // transfer any open gpu submission blocks (e.g. ComputeA/ComputeB opened in BeginFrame)
        // to the render thread's write buffer so SubmissionEnd closes them on the render thread without racing
        for (auto it = open_time_blocks.begin(); it != open_time_blocks.end(); )
        {
            const int idx = *it;
            TimeBlock& block = m_time_blocks_write[idx];
            if (block.IsSubmission() && !block.IsComplete())
            {
                block.SetOrigin(rt_frame_number, false);
                m_rt_time_blocks_write.push_back(block);
                open_rt_time_blocks.push_back(static_cast<int>(m_rt_time_blocks_write.size()) - 1);
                block = TimeBlock{};
                it = open_time_blocks.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    void Profiler::EndRenderThreadFrame()
    {
        lock_guard<mutex> lock(m_rt_blocks_mutex);
        rt_completed_rhi = m_rhi;
        m_rhi = {};
        m_rt_completed_blocks.clear();
        m_rt_completed_blocks.reserve(m_rt_time_blocks_write.size());
        rt_incomplete_cpu = 0;
        rt_incomplete_gpu = 0;
        for (const TimeBlock& block : m_rt_time_blocks_write)
        {
            if (block.IsComplete())
            {
                m_rt_completed_blocks.push_back(block);
            }
            else if (block.GetType() == TimeBlockType::Cpu)
                ++rt_incomplete_cpu;
            else
                ++rt_incomplete_gpu;
        }
        m_rt_time_blocks_write.clear();
        open_rt_time_blocks.clear();
    }

    void Profiler::CommitRenderThreadBlocks()
    {
        joined_frame_start  = frame_start_cpu;
        joined_frame_number = Renderer::GetFrameNumber();
        lock_guard<mutex> lock(m_rt_blocks_mutex);
        publish_latency();
        // Incomplete scopes follow the same frame as their completed siblings.
        joined_incomplete_cpu = rt_incomplete_cpu;
        rt_incomplete_cpu = 0;
        // The previous frame is still pending at the join. Keep its GPU work
        // together, including submissions opened on main and closed by the worker.
        PendingTimeline* submitted = !pending_timelines.empty() && pending_timelines.back().frame_start == rt_frame_start_cpu
            ? &pending_timelines.back() : nullptr;
        // Main and render threads record concurrently. Merge their counters only after
        // the join, into the same frame as the worker's GPU scopes.
        if (submitted)
        {
            submitted->incomplete += rt_incomplete_gpu;
            capture_latency(submitted->metadata);
            auto& rhi = submitted->rhi;
            rhi.draws              += rt_completed_rhi.draws;
            rhi.dispatches         += rt_completed_rhi.dispatches;
            rhi.barrier_batches    += rt_completed_rhi.barrier_batches;
            rhi.layout_transitions += rt_completed_rhi.layout_transitions;
            rhi.pipeline_binds     += rt_completed_rhi.pipeline_binds;
            rhi.timestamps_dropped += rt_completed_rhi.timestamps_dropped;
            rhi.pipeline_count      = RHI_Device::GetPipelineCount();
            if (rt_recording && !pending_captures.empty())
            {
                auto& capture = pending_captures.back();
                capture.rhi = rhi;
                capture.frame[CaptureColumn_IncompleteBlocks] = to_string(submitted->incomplete);
                capture.frame[CaptureColumn_InputLatencyMs] = format_float(latency_published_ms);
                capture.frame[CaptureColumn_FrameGenerationLatencyMs] = format_float(latency_hold_published_ms);
            }
        }
        for (TimeBlock& block : m_rt_completed_blocks)
        {
            if (block.GetType() == TimeBlockType::Gpu)
            {
                if (rt_recording && !pending_captures.empty())
                    pending_captures.back().blocks.push_back(block);
                if (submitted)
                    submitted->blocks.push_back(move(block));
            }
            else if (poll)
            {
                // Show the worker alongside the main-thread wait that joins it.
                block.RebaseCpu(frame_start_cpu);
                m_time_blocks_write.push_back(move(block));
            }
        }
        m_rt_completed_blocks.clear();
        rt_incomplete_gpu = 0;
        rt_frame_start_cpu = 0.0;
        resolve_pending_samples();
    }

    float Profiler::GetTimeRenderThreadActiveLast()
    {
        return time_rt_active_last;
    }

    namespace
    {
        // CPU scopes form one stack per thread, including CPU functions nested inside a render pass.
        // GPU scopes nest independently on each command list.
        auto find_open_scope(vector<int>& open, const vector<TimeBlock>& blocks, TimeBlockType type, RHI_CommandList* cmd_list)
        {
            return find_if(open.rbegin(), open.rend(), [&](int index)
            {
                const auto& block = blocks[index];
                return block.GetType() == type && (type == TimeBlockType::Cpu || block.GetCmdList() == cmd_list);
            });
        }
    }

    void Profiler::TimeBlockStart(const char* func_name, TimeBlockType type, RHI_CommandList* cmd_list /*= nullptr*/, RHI_Queue_Type queue_type /*= RHI_Queue_Type::Max*/)
    {
        const thread::id current_tid = this_thread::get_id();
        const bool is_main           = current_tid == profiling_thread_id;
        const bool is_render         = !is_main && render_thread_id != thread::id{} && current_tid == render_thread_id;
        if (!is_main && !is_render)
        {
            return;
        }

        if (is_main)
        {
            if (!poll)
            {
                return;
            }
            if (capture_this_frame && !capture_gpu_sample_this_frame && type == TimeBlockType::Gpu)
            {
                return;
            }
        }
        else
        {
            if (!rt_poll)
            {
                return;
            }
            if (!rt_capture_gpu_sample && type == TimeBlockType::Gpu)
            {
                return;
            }
        }

        const bool can_profile_cpu = (type == TimeBlockType::Cpu) && profile_cpu;
        const bool can_profile_gpu = (type == TimeBlockType::Gpu) && profile_gpu && cvar_debug_gpu_timing.GetValue();
        if (!can_profile_cpu && !can_profile_gpu)
        {
            return;
        }

        auto& blocks = is_render ? m_rt_time_blocks_write : m_time_blocks_write;
        auto& open   = is_render ? open_rt_time_blocks : open_time_blocks;
        const auto parent = find_open_scope(open, blocks, type, cmd_list);
        const uint32_t parent_id    = parent != open.rend() ? blocks[*parent].GetId() : 0;
        const uint32_t parent_depth = parent != open.rend() ? blocks[*parent].GetTreeDepth() : 0;

        const int index = static_cast<int>(blocks.size());
        uint32_t id = static_cast<uint32_t>(index + 1);
        if (is_render)
            id |= rt_timeblock_id_bit | (type == TimeBlockType::Gpu ? rt_gpu_id_bit : 0u);

        TimeBlock& block = blocks.emplace_back();
        block.Begin(id, func_name, type, parent_id, parent_depth, cmd_list, queue_type);
        if (is_render)
            block.SetOrigin(rt_frame_number, true);
        open.push_back(index);
    }

    void Profiler::TimeBlockEnd(TimeBlockType type /*= TimeBlockType::Max*/, RHI_CommandList* cmd_list /*= nullptr*/)
    {
        const thread::id current_tid = this_thread::get_id();
        const bool is_main           = current_tid == profiling_thread_id;
        const bool is_render         = !is_main && render_thread_id != thread::id{} && current_tid == render_thread_id;
        if (!is_main && !is_render)
        {
            return;
        }

        if (type == TimeBlockType::Max)
        {
            TimeBlockEnd(TimeBlockType::Gpu, cmd_list);
            TimeBlockEnd(TimeBlockType::Cpu, cmd_list);
            return;
        }

        auto& blocks = is_render ? m_rt_time_blocks_write : m_time_blocks_write;
        auto& open   = is_render ? open_rt_time_blocks : open_time_blocks;
        const auto it = find_open_scope(open, blocks, type, cmd_list);
        if (it != open.rend())
        {
            blocks[*it].End();
            open.erase(next(it).base());
        }
    }

    void Profiler::SubmissionBegin(RHI_CommandList* cmd_list, RHI_Queue_Type queue_type)
    {
        if (queue_type != RHI_Queue_Type::Graphics && queue_type != RHI_Queue_Type::Compute)
        {
            return;
        }

        const thread::id current_tid = this_thread::get_id();
        const bool is_render         = render_thread_id != thread::id{} && current_tid == render_thread_id;
        if (current_tid != profiling_thread_id && !is_render)
            return;
        vector<TimeBlock>& target    = is_render ? m_rt_time_blocks_write : m_time_blocks_write;

        // nests under nothing, so it is the root of every pass recorded into this command list
        const size_t count = target.size();
        TimeBlockStart(queue_type == RHI_Queue_Type::Graphics ? "submission_graphics" : "submission_compute", TimeBlockType::Gpu, cmd_list, queue_type);
        if (target.size() > count)
        {
            target.back().SetSubmission(true);
        }
    }

    void Profiler::SubmissionEnd(RHI_CommandList* cmd_list)
    {
        const thread::id current_tid = this_thread::get_id();
        const bool is_main           = current_tid == profiling_thread_id;
        const bool is_render         = !is_main && render_thread_id != thread::id{} && current_tid == render_thread_id;
        if (!is_main && !is_render)
        {
            return;
        }

        vector<int>& open_list    = is_render ? open_rt_time_blocks : open_time_blocks;
        vector<TimeBlock>& blocks = is_render ? m_rt_time_blocks_write : m_time_blocks_write;
        for (auto it = open_list.rbegin(); it != open_list.rend(); ++it)
        {
            TimeBlock& time_block = blocks[*it];
            if (time_block.IsSubmission() && time_block.GetCmdList() == cmd_list && !time_block.IsComplete())
            {
                time_block.End();
                open_list.erase(next(it).base());
                return;
            }
        }
    }

    void Profiler::ClearMetrics()
    {
        m_rhi = {};

        m_fps           = 0.0f;
        fps_elapsed_sec = 0.0;
        fps_frame_count = 0;

        frame_history_ms.clear();
        history_elapsed_ms = 0.0;
        pacing_elapsed_ms = 0.0;
        pacing_avg_ms = 0.0f;
        m_fps_generated = 0.0f;
        fps_generated_start = RHI_FrameGeneration::GetGeneratedFrameCount();
        time_rt_active_last = 0.0f;

        time_frame_avg  = 0.0f;
        time_frame_min  = numeric_limits<float>::max();
        time_frame_max  = numeric_limits<float>::lowest();
        time_frame_last = 0.0f;
        time_cpu_avg    = 0.0f;
        time_cpu_min    = numeric_limits<float>::max();
        time_cpu_max    = numeric_limits<float>::lowest();
        time_cpu_last   = 0.0f;
        time_gpu_avg    = 0.0f;
        time_gpu_min    = numeric_limits<float>::max();
        time_gpu_max    = numeric_limits<float>::lowest();
        time_gpu_last   = 0.0f;
        // Published snapshot metadata remains paired with its blocks until replaced.
        timing_sample_count = 0;
    }

    uint64_t Profiler::GetCaptureRevision()
    {
        return capture_revision;
    }

    const vector<TimeBlock>& Profiler::GetTimeBlocks()
    {
        return published_time_blocks;
    }

    float Profiler::GetTimeCpuLast()
    {
        return time_cpu_last;
    }

    float Profiler::GetTimeGpuLast()
    {
        return time_gpu_last;
    }

    float Profiler::GetTimeFrameLast()
    {
        return time_frame_last;
    }

    float Profiler::GetFps()
    {
        return m_fps;
    }

    float Profiler::GetFpsGenerated()
    {
        return m_fps_generated;
    }

    float Profiler::GetFpsPresented()
    {
        return m_fps + m_fps_generated;
    }

    bool Profiler::IsFrameGenerating()
    {
        return m_fps_generated > 0.0f;
    }

    float Profiler::GetUpdateInterval()
    {
        return profiling_interval_sec;
    }

    void Profiler::SetUpdateInterval(float interval)
    {
        profiling_interval_sec =
            clamp(
                interval,
                0.05f,
                2.0f
            );
        frames_to_accumulate   =
            max(
                1u,
                static_cast<uint32_t>(
                    4.0f /
                    profiling_interval_sec
                )
            );
        weight_delta           = 1.0f / static_cast<float>(frames_to_accumulate);
        weight_history         = (1.0f - weight_delta);
    }

    bool Profiler::IsCpuStuttering()
    {
        return is_stuttering_cpu;
    }

    bool Profiler::IsGpuStuttering()
    {
        return is_stuttering_gpu;
    }

    void Profiler::SetVisualized(bool value)
    {
        is_visualized = value;
    }

    bool Profiler::IsVisualized()
    {
        return is_visualized;
    }

    bool Profiler::GetPerformanceMetricsRect(float& x0, float& y0, float& x1, float& y1)
    {
        x0 = performance_metrics_rect[0];
        y0 = performance_metrics_rect[1];
        x1 = performance_metrics_rect[2];
        y1 = performance_metrics_rect[3];
        return x1 > x0 && y1 > y0;
    }

    namespace
    {
        // the overlay palette, one hue per meaning so a glance is enough
        namespace overlay_color
        {
            // a quieter take on color_accent_1 and the panel tones of the editor's default theme
            const Color accent  = Color(0.36f, 0.70f, 0.84f, 1.0f);
            const Color panel   = Color(0.071f, 0.075f, 0.086f, 0.6f);
            const Color border  = Color(1.0f, 1.0f, 1.0f, 0.05f);
            const Color divider = Color(1.0f, 1.0f, 1.0f, 0.06f);
            const Color track   = Color(1.0f, 1.0f, 1.0f, 0.06f);
            const Color text    = Color(0.80f, 0.82f, 0.85f, 1.0f);
            const Color muted   = Color(0.65f, 0.69f, 0.74f, 1.0f);
            const Color dim     = Color(0.54f, 0.59f, 0.65f, 1.0f);
            const Color warn    = Color(0.88f, 0.66f, 0.32f, 1.0f);
            const Color bad     = Color(0.90f, 0.42f, 0.42f, 1.0f);
            const Color cpu     = accent;
            const Color render  = Color(0.34f, 0.77f, 0.69f, 1.0f);
            const Color gpu     = Color(0.60f, 0.52f, 0.84f, 1.0f);
            const Color graph   = Color(accent.r, accent.g, accent.b, 0.60f);
            const Color memory  = Color(0.50f, 0.56f, 0.65f, 1.0f);
            const Color peak    = Color(1.0f, 1.0f, 1.0f, 0.45f);
            const Color budget  = Color(1.0f, 1.0f, 1.0f, 0.22f);
        }

        struct OverlayPass
        {
            string name;
            float ms = 0.0f;
        };

        // Numbers refresh a few times a second so they can be read. The graph moves every frame.
        struct OverlaySnapshot
        {
            float fps             = 0.0f;
            float frame_ms        = 0.0f;
            float low_1_fps       = 0.0f;
            float worst_ms        = 0.0f;
            float late_percent    = 0.0f;
            float target_hz       = 0.0f;
            float budget_ms       = 0.0f;
            float graph_max_ms    = 0.0f;
            float cpu_ms          = 0.0f;
            float cpu_peak_ms     = 0.0f;
            float render_ms       = 0.0f;
            float render_peak_ms  = 0.0f;
            float gpu_ms          = 0.0f;
            float gpu_peak_ms     = 0.0f;
            float latency_ms      = 0.0f;
            bool latency_valid    = false;
            float fps_rendered    = 0.0f;
            float fps_generated   = 0.0f;
            float fg_latency_ms   = 0.0f;
            uint32_t presents     = 1;
            bool generating       = false;
            bool render_thread    = false;
            bool gpu_valid        = false;
            bool capped           = false;
            uint64_t revision     = 0;
            float vram_used_mb    = 0.0f;
            float vram_budget_mb  = 0.0f;
            float ram_used_mb     = 0.0f;
            HardwareUsage usage;
            Renderer::GeometryStats geometry;
            array<OverlayPass, 3> passes;
        };

        void format_count(char* out, const size_t size, const uint64_t value)
        {
            char digits[32];
            const int count = snprintf(digits, sizeof(digits), "%llu", static_cast<unsigned long long>(value));
            size_t length   = 0;
            for (int i = 0; i < count && length + 2 < size; i++)
            {
                if (i > 0 && (count - i) % 3 == 0)
                {
                    out[length++] = ',';
                }
                out[length++] = digits[i];
            }
            out[length] = '\0';
        }

        void format_memory(char* out, const size_t size, const float used_mb, const float total_mb)
        {
            if (total_mb >= 1024.0f)
            {
                snprintf(out, size, "%.1f / %.1f GB", used_mb / 1024.0f, total_mb / 1024.0f);
            }
            else
            {
                snprintf(out, size, "%.0f / %.0f MB", used_mb, total_mb);
            }
        }

        Color with_alpha(Color color, const float alpha)
        {
            color.a = alpha;
            return color;
        }

        // Leave a small margin for scheduler jitter at the cap. The graph and summary use the same thresholds.
        bool late_frame(const float ms, const float budget_ms)
        {
            return ms > budget_ms * 1.05f;
        }

        Color health_color(const float ms, const float budget_ms)
        {
            return ms > budget_ms * 1.5f ? overlay_color::bad : overlay_color::warn;
        }

        // brand strings carry trademarks and core counts that only cost width
        string clean_cpu_name(const char* name)
        {
            string cleaned = name;
            for (const char* noise : { "(R)", "(r)", "(TM)", "(tm)", " Processor", " CPU" })
            {
                for (size_t position = cleaned.find(noise); position != string::npos; position = cleaned.find(noise))
                {
                    cleaned.erase(position, strlen(noise));
                }
            }

            const size_t core = cleaned.find("-Core");
            if (core != string::npos)
            {
                size_t start = cleaned.rfind(' ', core);
                start        = start == string::npos ? 0 : start;
                cleaned.erase(start, core + strlen("-Core") - start);
            }

            string collapsed;
            for (const char character : cleaned)
            {
                if (character == ' ' && (collapsed.empty() || collapsed.back() == ' '))
                {
                    continue;
                }
                collapsed += character;
            }
            while (!collapsed.empty() && collapsed.back() == ' ')
            {
                collapsed.pop_back();
            }

            return collapsed;
        }

        const char* upscaler_name()
        {
            using Mode = Renderer_AntiAliasing_Upsampling;
            switch (Renderer::GetActiveUpscaler())
            {
                case Mode::AA_Fxaa_Upscale_Linear: return "FXAA";
                case Mode::AA_Taau_Upscale_Taau:   return "TAAU";
                case Mode::AA_Xess_Upscale_Xess:   return "XeSS";
                case Mode::AA_Dlss_Upscale_Dlss:   return "DLSS";
                case Mode::AA_Fsr_Upscale_Fsr:     return "FSR";
                case Mode::AA_MetalFx_Upscale_MetalFx: return "MetalFX";
                default: return "Linear";
            }
        }

        void top_gpu_passes(array<OverlayPass, 3>& passes)
        {
            // A submission and its nested scopes cover the same time. Rank only individual leaf passes.
            unordered_set<uint32_t> parents;
            for (const TimeBlock& block : published_time_blocks)
            {
                if (block.GetType() == TimeBlockType::Gpu && block.HasParent())
                    parents.insert(block.GetParentId());
            }

            for (const TimeBlock& block : published_time_blocks)
            {
                if (block.GetType() != TimeBlockType::Gpu || block.IsSubmission() || !block.IsComplete() ||
                    !block.IsTimingValid() || !block.GetName() || parents.contains(block.GetId()))
                    continue;

                const float ms = block.GetDuration();
                for (auto it = passes.begin(); it != passes.end(); ++it)
                {
                    if (ms > it->ms)
                    {
                        move_backward(it, passes.end() - 1, passes.end());
                        *it = { block.GetName(), ms };
                        replace(it->name.begin(), it->name.end(), '_', ' ');
                        break;
                    }
                }
            }
        }

        void refresh_snapshot(OverlaySnapshot& snapshot, const bool compact)
        {
            snapshot.generating    = m_fps_generated > 0.0f;
            snapshot.fps_rendered  = m_fps;
            snapshot.fps_generated = m_fps_generated;
            snapshot.fps           = m_fps + m_fps_generated;
            snapshot.frame_ms      = m_fps > 0.0f ? 1000.0f / m_fps : 0.0f;
            snapshot.fg_latency_ms = Profiler::GetFrameGenerationLatencyMs();
            snapshot.latency_ms    = Profiler::GetInputLatencyMs();
            snapshot.latency_valid = Profiler::HasInputLatency();

            static vector<float> sorted;
            sorted.assign(frame_history_ms.begin(), frame_history_ms.end());
            if (!sorted.empty())
            {
                snapshot.worst_ms = *max_element(sorted.begin(), sorted.end());
                const auto late = count_if(sorted.begin(), sorted.end(), [&](float ms) { return late_frame(ms, snapshot.budget_ms); });
                snapshot.late_percent = 100.0f * static_cast<float>(late) / static_cast<float>(sorted.size());

                const size_t index = static_cast<size_t>(0.99 * static_cast<double>(sorted.size() - 1) + 0.5);
                nth_element(sorted.begin(), sorted.begin() + index, sorted.end());
                const float p99 = sorted[index];
                snapshot.low_1_fps = p99 > 0.0f ? 1000.0f / p99 : 0.0f;

                const float target = max({ snapshot.budget_ms * 2.0f, snapshot.frame_ms * 2.0f, p99 * 1.25f });
                snapshot.graph_max_ms = target > snapshot.graph_max_ms ? target : lerp(snapshot.graph_max_ms, target, 0.25f);
            }

            // Use a short common response time for the three overlapping workloads. Keep the profiler's
            // longer averages out of the live verdict and never blend a delayed capture more than once.
            if (snapshot.revision != metrics_revision)
            {
                snapshot.revision = metrics_revision;
                snapshot.render_thread = RenderThread::IsEnabled();
                snapshot.gpu_valid = cvar_debug_gpu_timing.GetValue() && time_gpu_last > 0.0f;
                auto update = [](float sample, float& average, float& peak)
                {
                    average = average > 0.0f && sample > 0.0f ? lerp(average, sample, 0.5f) : sample;
                    peak = sample > 0.0f ? max(sample, peak * 0.85f) : 0.0f;
                };
                update(time_cpu_last, snapshot.cpu_ms, snapshot.cpu_peak_ms);
                update(snapshot.render_thread ? time_rt_active_last : 0.0f, snapshot.render_ms, snapshot.render_peak_ms);
                update(snapshot.gpu_valid ? time_gpu_last : 0.0f, snapshot.gpu_ms, snapshot.gpu_peak_ms);
            }
            snapshot.capped        = Timer::GetFpsLimitType() != FpsLimitType::Unlocked &&
                abs(snapshot.frame_ms - snapshot.budget_ms) <= snapshot.budget_ms * 0.05f &&
                (pacing_avg_ms > 0.1f || cvar_vsync.GetValueAs<bool>());

            snapshot.passes = {};
            if (!compact)
            {
                snapshot.vram_used_mb   = static_cast<float>(RHI_Device::MemoryGetAllocatedMb());
                snapshot.vram_budget_mb = static_cast<float>(RHI_Device::MemoryGetAvailableMb());
                snapshot.ram_used_mb    = Allocator::GetMemoryProcessUsedMb();
                snapshot.usage          = hardware_monitor::GetUsage();
                snapshot.geometry       = Renderer::GetGeometryStats();
                if (snapshot.gpu_valid && cvar_performance_gpu_passes.GetValueAs<bool>())
                    top_gpu_passes(snapshot.passes);
            }
        }
    }

    void Profiler::DrawPerformanceMetrics()
    {
        using math::Vector2;
        namespace col = overlay_color;

        Font* font_shapes = Renderer::GetFont(Renderer_Font::Standard).get();
        Font* font_small  = Renderer::GetFont(Renderer_Font::OverlaySmall).get();
        Font* font_body   = Renderer::GetFont(Renderer_Font::Overlay).get();
        Font* font_large  = Renderer::GetFont(Renderer_Font::OverlayLarge).get();
        if (!font_shapes || !font_small || !font_body || !font_large)
        {
            return;
        }

        static OverlaySnapshot snapshot;
        static double time_since_refresh = 0.0;
        static bool was_compact = false;
        const bool compact = cvar_performance_metrics.GetValueAs<float>() >= 2.0f;
        const uint32_t presents = Timer::GetPresentsPerFrame();
        const float target_hz = target_refresh_rate();

        // Changing the cap or frame generation invalidates comparisons against the old budget.
        if (frame_history_ms.empty() || snapshot.target_hz != target_hz || snapshot.presents != presents)
        {
            frame_history_ms.clear();
            history_elapsed_ms = 0.0;
            snapshot = {};
            snapshot.target_hz = target_hz;
            snapshot.presents = presents;
            snapshot.budget_ms = 1000.0f * static_cast<float>(presents) / target_hz;
            snapshot.graph_max_ms = snapshot.budget_ms * 2.0f;
            time_since_refresh = fps_update_interval_sec;
        }

        const double delta_sec = Timer::GetDeltaTimeRealSec();
        if (delta_sec > 0.0)
        {
            frame_history_ms.push_back(static_cast<float>(delta_sec * 1000.0));
            history_elapsed_ms += frame_history_ms.back();
            while (frame_history_ms.size() > 1 && history_elapsed_ms - frame_history_ms.front() >= history_window_ms)
            {
                history_elapsed_ms -= frame_history_ms.front();
                frame_history_ms.pop_front();
            }
        }

        time_since_refresh += delta_sec;
        if (time_since_refresh >= fps_update_interval_sec || compact != was_compact)
        {
            time_since_refresh = 0.0;
            was_compact = compact;
            refresh_snapshot(snapshot, compact);
        }

        const float dpi = Window::GetDpiScale();
        auto px = [dpi](const float value)
        {
            return floor(value * dpi + 0.5f);
        };

        // shapes are collected and emitted after the panel background, all of them land below the text fonts
        struct OverlayRect
        {
            float x0, y0, x1, y1;
            Color color;
        };
        static vector<OverlayRect> rects;
        rects.clear();
        auto rect = [](const float x0, const float y0, const float x1, const float y1, const Color& color)
        {
            rects.push_back({ x0, y0, x1, y1, color });
        };
        auto text = [](Font* font, const char* value, const float x, const float y, const Color& color)
        {
            font->AddText(value, Vector2(x, y), color);
        };
        auto text_right = [](Font* font, const char* value, const float right, const float y, const Color& color)
        {
            font->AddText(value, Vector2(right - font->GetTextWidth(value), y), color);
        };
        // top of a line whose capitals are centered on mid, the ascent includes accents so caps sit a bit lower
        auto center_top = [](Font* font, const float mid)
        {
            return floor(mid - font->GetAscent() * 0.58f + 0.5f);
        };

        static const string cpu_display_name = clean_cpu_name(cpu_name);
        const RHI_PhysicalDevice* gpu = RHI_Device::GetPrimaryPhysicalDevice();
        const char* gpu_name = gpu ? gpu->GetName() : "Unknown GPU";
        const bool hdr = RHI_Device::GetSwapChain() && RHI_Device::GetSwapChain()->IsHdr();
        char display[48];
        snprintf(display, sizeof(display), "%.0f Hz  |  %s", Display::GetRefreshRate(), hdr ? "HDR" : "SDR");
        const float system_width = compact ? 0.0f : px(16.0f) + max(
            font_small->GetTextWidth(gpu_name) + font_small->GetTextWidth(RHI_Device::GetApiTypeString()),
            font_small->GetTextWidth(cpu_display_name.c_str()) + font_small->GetTextWidth(display));

        // the panel grows to fit the longest device name, so nothing is ever cut off
        const RHI_Viewport& viewport = Renderer::GetViewport();
        const float margin           = px(12.0f);
        const float padding          = px(14.0f);
        const float panel_width      = ceil(max(px(compact ? 320.0f : 336.0f), system_width + padding * 2.0f));
        const float panel_x0         = max(margin, viewport.width - margin - panel_width);
        const float panel_x1         = panel_x0 + panel_width;
        const float panel_y0         = margin;
        const float left             = panel_x0 + padding;
        const float right            = panel_x1 - padding;
        const float inner_width      = right - left;
        const float hairline         = max(1.0f, floor(dpi));
        float y                      = panel_y0 + padding;

        char buffer[128];

        // One line with separate space for the frame rate, frame time and limiting factor.
        const bool healthy = !late_frame(snapshot.frame_ms, snapshot.budget_ms);
        const Color status = health_color(snapshot.frame_ms, snapshot.budget_ms);
        {
            // the number only takes a color when something is wrong
            snprintf(buffer, sizeof(buffer), "%.0f", snapshot.fps);
            text(font_large, buffer, left, y, healthy ? col::text : status);

            const float baseline = y + font_large->GetAscent();
            const float mid      = y + font_large->GetAscent() * 0.58f;
            const float fps_x    = left + font_large->GetTextWidth(buffer) + px(5.0f);
            float rate_end       = fps_x + font_small->GetTextWidth("FPS");
            text(font_small, "FPS", fps_x, baseline - font_small->GetAscent(), col::muted);
            if (snapshot.generating)
            {
                text(font_small, "FG", rate_end + px(5.0f), baseline - font_small->GetAscent(), col::accent);
                rate_end += px(5.0f) + font_small->GetTextWidth("FG");
            }

            // the chip shares its hue with the meter of whatever limits the frame
            const char* verdict = nullptr;
            Color verdict_color = col::muted;
            if (snapshot.capped)
            {
                verdict = cvar_vsync.GetValueAs<bool>() ? "VSYNC" : "FPS CAP";
            }
            else if (snapshot.gpu_valid)
            {
                // Avoid blaming a processor when times are close or waits account for most of the frame.
                const float main_ms = snapshot.cpu_ms;
                const float render_ms = snapshot.render_ms;
                const float gpu_ms = snapshot.gpu_ms;
                const float minimum = snapshot.frame_ms * 0.75f;
                if (gpu_ms > max(minimum, max(main_ms, render_ms) * 1.10f))
                {
                    verdict = "GPU BOUND";
                    verdict_color = col::gpu;
                }
                else if (main_ms > max(minimum, max(render_ms, gpu_ms) * 1.10f))
                {
                    verdict = "MAIN BOUND";
                    verdict_color = col::cpu;
                }
                else if (render_ms > max(minimum, max(main_ms, gpu_ms) * 1.10f))
                {
                    verdict = "RENDER BOUND";
                    verdict_color = col::render;
                }
            }

            const float chip_width = verdict ? font_small->GetTextWidth(verdict) + px(12.0f) : 0.0f;
            if (verdict)
            {
                const float chip_height = font_small->GetLineHeight() + px(4.0f);
                const float chip_y0 = floor(mid - chip_height * 0.5f);
                rect(right - chip_width, chip_y0, right, chip_y0 + chip_height, with_alpha(verdict_color, 0.14f));
                text(font_small, verdict, right - chip_width + px(6.0f), center_top(font_small, mid), verdict_color);
            }

            // Keep the time centered unless a wide number or badge needs more space.
            const float time_left = rate_end + px(8.0f);
            const float time_right = right - chip_width - px(8.0f);
            snprintf(buffer, sizeof(buffer), snapshot.generating ? "%.2f ms/render" : "%.2f ms", snapshot.frame_ms);
            Font* time_font = font_body->GetTextWidth(buffer) <= time_right - time_left ? font_body : font_small;
            if (time_font->GetTextWidth(buffer) > time_right - time_left)
                snprintf(buffer, sizeof(buffer), "%.2f ms", snapshot.frame_ms);
            const float width = time_font->GetTextWidth(buffer);
            y = baseline + px(14.0f);
            if (width <= time_right - time_left)
            {
                const float x = clamp(left + (inner_width - width) * 0.5f, time_left, time_right - width);
                text(time_font, buffer, floor(x), center_top(time_font, mid), col::text);
            }
            else
            {
                text(time_font, buffer, floor(left + (inner_width - width) * 0.5f), y, col::text);
                y += time_font->GetLineHeight() + px(6.0f);
            }
        }

        // stutter summary, three columns anchored to the left edge, the center and the right edge
        {
            auto stat = [&](const char* label, const char* value, float x, const float anchor)
            {
                const float gap   = px(6.0f);
                const float width = font_small->GetTextWidth(label, false) + gap + font_small->GetTextWidth(value);
                x                 = floor(x - width * anchor);
                text(font_small, label, x, y, col::dim);
                text(font_small, value, x + font_small->GetTextWidth(label, false) + gap, y, col::text);
            };

            // frame generation splits the headline into the frames the renderer made and the ones ffx interpolated
            if (snapshot.generating)
            {
                snprintf(buffer, sizeof(buffer), "%.0f", snapshot.fps_rendered);
                stat("RENDERED", buffer, left, 0.0f);
                snprintf(buffer, sizeof(buffer), "%.0f", snapshot.fps_generated);
                stat("GENERATED", buffer, right, 1.0f);
                y += font_small->GetLineHeight() + px(6.0f);
            }

            snprintf(buffer, sizeof(buffer), "%.0f", snapshot.low_1_fps);
            stat("1% LOW", buffer, left, 0.0f);
            snprintf(buffer, sizeof(buffer), "%.1f ms", snapshot.worst_ms);
            stat("WORST", buffer, left + inner_width * 0.5f, 0.5f);
            snprintf(buffer, sizeof(buffer), "%.1f%%", snapshot.late_percent);
            stat("LATE", buffer, right, 1.0f);

            y += font_small->GetLineHeight() + px(12.0f);
        }

        // frame time graph, newest frame on the right, bars are only colored when they miss the budget
        {
            text(font_small, "FRAME TIME   10 s", left, y, col::dim);
            if (snapshot.presents > 1)
            {
                snprintf(buffer, sizeof(buffer), "budget %.1f ms  |  %.0f Hz / %u", snapshot.budget_ms, snapshot.target_hz, snapshot.presents);
            }
            else
            {
                snprintf(buffer, sizeof(buffer), "budget %.1f ms  |  %.0f Hz", snapshot.budget_ms, snapshot.target_hz);
            }
            text_right(font_small, buffer, right, y, col::dim);
            y += font_small->GetLineHeight() + px(5.0f);

            const float graph_height = px(52.0f);
            const float graph_y1     = y + graph_height;
            rect(left, y, right, graph_y1, col::track);

            // Keep the highest frame time per column so even a single hitch remains visible.
            const float pitch = max(2.0f, px(2.0f));
            const double slice_ms = history_window_ms * pitch / inner_width;
            auto frame = frame_history_ms.rbegin();
            double age_ms = 0.0;
            double end_ms = slice_ms;
            for (float x1 = right; x1 - pitch >= left && frame != frame_history_ms.rend(); x1 -= pitch, end_ms += slice_ms)
            {
                float value_ms = 0.0f;
                while (frame != frame_history_ms.rend() && age_ms < end_ms)
                {
                    value_ms = max(value_ms, *frame);
                    age_ms += *frame++;
                }
                if (value_ms == 0.0f)
                    continue;
                const float height = max(hairline, min(value_ms / snapshot.graph_max_ms, 1.0f) * graph_height);
                const Color color = late_frame(value_ms, snapshot.budget_ms) ? health_color(value_ms, snapshot.budget_ms) : col::graph;
                rect(x1 - pitch + 1.0f, graph_y1 - height, x1, graph_y1, color);
            }

            // dashed budget line
            if (snapshot.budget_ms < snapshot.graph_max_ms)
            {
                const float line_y = floor(graph_y1 - snapshot.budget_ms / snapshot.graph_max_ms * graph_height);
                const float dash   = px(4.0f);
                for (float x = left; x < right; x += dash + px(3.0f))
                {
                    rect(x, line_y, min(x + dash, right), line_y + hairline, col::budget);
                }
            }

            y = graph_y1 + px(14.0f);
        }

        {
            const float row_height = max(font_body->GetLineHeight(), px(16.0f));
            const float mid        = y + row_height * 0.5f;
            if (snapshot.latency_valid)
            {
                snprintf(buffer, sizeof(buffer), "%.1f ms", snapshot.latency_ms);
            }
            else
            {
                snprintf(buffer, sizeof(buffer), "--");
            }
            const char* latency_label = "EST. INPUT LATENCY";
            text(font_small, latency_label, left, center_top(font_small, mid), col::muted);
            text_right(font_body, buffer, right, center_top(font_body, mid), snapshot.latency_valid ? col::text : col::dim);

            // the share frame generation adds by holding each rendered frame back, already part of the total
            if (snapshot.generating && snapshot.latency_valid)
            {
                char hold[32];
                snprintf(hold, sizeof(hold), "incl. FG +%.1f ms", snapshot.fg_latency_ms);
                text(font_small, hold, left + font_small->GetTextWidth(latency_label) + px(8.0f), center_top(font_small, mid), col::dim);
            }
            y += row_height + px(6.0f);
        }

        if (!compact)
        {
            const float label_width = px(53.0f);
            const float value_width = px(106.0f);
            const float track_x0    = left + label_width;
            const float track_x1    = right - value_width;
            const float track_h     = px(6.0f);
            const float row_height  = max(font_body->GetLineHeight(), px(16.0f));

            // horizontal meter, full width is the budget or the capacity, the tick marks the peak
            auto meter = [&](const char* label, const float fraction, const float peak_fraction, const Color& fill, const char* value, const Color& value_color)
            {
                const float mid = y + row_height * 0.5f;
                text(font_small, label, left, center_top(font_small, mid), col::muted);

                const float ty0 = floor(mid - track_h * 0.5f);
                const float ty1 = ty0 + track_h;
                rect(track_x0, ty0, track_x1, ty1, col::track);
                if (fraction > 0.0f)
                {
                    rect(track_x0, ty0, track_x0 + (track_x1 - track_x0) * min(fraction, 1.0f), ty1, fill);
                }
                if (peak_fraction > 0.0f)
                {
                    const float peak_x = floor(track_x0 + (track_x1 - track_x0) * min(peak_fraction, 1.0f));
                    rect(peak_x - hairline, ty0 - px(3.0f), peak_x + hairline, ty1 + px(3.0f), col::peak);
                }

                text_right(font_body, value, right, center_top(font_body, mid), value_color);
                y += row_height;
            };

            auto divider = [&]()
            {
                y += px(9.0f);
                rect(left, y, right, y + hairline, col::divider);
                y += hairline + px(9.0f);
            };

            // Active times use the same scale. The render thread may be disabled.
            {
                const float scale = max({ snapshot.frame_ms, snapshot.budget_ms, snapshot.cpu_ms, snapshot.render_ms, snapshot.gpu_ms }) * 1.2f;
                snprintf(buffer, sizeof(buffer), "%.2f ms", snapshot.cpu_ms);
                meter("Main", snapshot.cpu_ms / scale, snapshot.cpu_peak_ms / scale, col::cpu, buffer, col::text);
                y += px(5.0f);

                if (snapshot.render_thread)
                {
                    snprintf(buffer, sizeof(buffer), "%.2f ms", snapshot.render_ms);
                    meter("Render", snapshot.render_ms / scale, snapshot.render_peak_ms / scale, col::render, buffer, col::text);
                    y += px(5.0f);
                }

                if (snapshot.gpu_valid)
                {
                    snprintf(buffer, sizeof(buffer), "%.2f ms", snapshot.gpu_ms);
                    meter("GPU", snapshot.gpu_ms / scale, snapshot.gpu_peak_ms / scale, col::gpu, buffer, col::text);
                }
                else
                {
                    meter("GPU", 0.0f, 0.0f, col::gpu, cvar_debug_gpu_timing.GetValue() ? "--" : "timing off", col::dim);
                }
            }

            divider();

            // The colored part belongs to this process. The lighter extension is
            // other processes using the same CPU capacity or GPU engine.
            const HardwareUsage& usage = snapshot.usage;
            if (cvar_performance_usage.GetValueAs<bool>() &&
                (usage.cpu_process >= 0 || usage.cpu_system >= 0 || usage.gpu_process >= 0 || usage.gpu_system >= 0))
            {
                const float app_right = right - px(74.0f);
                const float bar_width = app_right - px(63.0f) - track_x0;
                text(font_small, "UTILIZATION", left, y, col::dim);
                text_right(font_small, "SPARTAN", app_right, y, col::dim);
                text_right(font_small, "SYSTEM", right, y, col::dim);
                y += font_small->GetLineHeight() + px(3.0f);

                auto utilization = [&](const char* label, float app, float system, const Color& color)
                {
                    if (app < 0 && system < 0)
                        return;
                    const float mid = y + row_height * 0.5f;
                    const float top = floor(mid - track_h * 0.5f);
                    text(font_small, label, left, center_top(font_small, mid), col::muted);
                    rect(track_x0, top, track_x0 + bar_width, top + track_h, col::track);
                    if (system > 0)
                        rect(track_x0, top, track_x0 + bar_width * system * 0.01f, top + track_h, col::peak);
                    if (app > 0)
                        rect(track_x0, top, track_x0 + bar_width * app * 0.01f, top + track_h, color);
                    auto percent = [&](float value, float x)
                    {
                        snprintf(buffer, sizeof(buffer), "%.0f%%", value);
                        text_right(font_body, value >= 0 ? buffer : "--", x, center_top(font_body, mid), col::text);
                    };
                    percent(app, app_right);
                    percent(system, right);
                    y += row_height;
                };
                utilization("CPU", usage.cpu_process, usage.cpu_system, col::cpu);
                utilization("GPU", usage.gpu_process, usage.gpu_system, col::gpu);
                divider();
            }

            // memory, colored as it approaches the budget
            {
                auto memory_color = [](const float fraction)
                {
                    if (fraction > 0.9f)
                    {
                        return col::bad;
                    }

                    return fraction > 0.75f ? col::warn : col::memory;
                };

                const float vram_fraction = snapshot.vram_budget_mb > 0.0f ? snapshot.vram_used_mb / snapshot.vram_budget_mb : 0.0f;
                format_memory(buffer, sizeof(buffer), snapshot.vram_used_mb, snapshot.vram_budget_mb);
                meter("VRAM", vram_fraction, 0.0f, memory_color(vram_fraction), buffer, col::text);
                y += px(5.0f);

                const float mid = y + row_height * 0.5f;
                snprintf(buffer, sizeof(buffer), "%.1f GB", snapshot.ram_used_mb / 1024.0f);
                text(font_small, "App RAM", left, center_top(font_small, mid), col::muted);
                text_right(font_body, buffer, right, center_top(font_body, mid), col::text);
                y += row_height;
            }

            auto line = [&](const char* label, const char* value, const Color& label_color = col::muted)
            {
                text(font_small, label, left, y, label_color);
                text_right(font_small, value, right, y, col::text);
                y += font_small->GetLineHeight() + px(3.0f);
            };

            if (!snapshot.passes.front().name.empty())
            {
                divider();
                text(font_small, "TOP GPU PASSES", left, y, col::dim);
                y += font_small->GetLineHeight() + px(5.0f);
                for (const OverlayPass& pass : snapshot.passes)
                {
                    if (pass.name.empty())
                        break;
                    snprintf(buffer, sizeof(buffer), "%.2f ms", pass.ms);
                    string name = pass.name;
                    const float available = inner_width - font_small->GetTextWidth(buffer) - px(12.0f);
                    if (font_small->GetTextWidth(name.c_str()) > available)
                    {
                        const float limit = available - font_small->GetTextWidth("...");
                        while (!name.empty() && font_small->GetTextWidth(name.c_str()) > limit)
                            name.pop_back();
                        name += "...";
                    }
                    line(name.c_str(), buffer, col::gpu);
                }
            }

            const bool path_tracing = Renderer::IsPathTracingActive();
            const auto& geometry = snapshot.geometry;
            if (geometry.valid && !path_tracing)
            {
                divider();
                format_count(buffer, sizeof(buffer), geometry.instances);
                line("Visible instances", buffer);
                if (geometry.culled_percent >= 0.0f)
                {
                    snprintf(buffer, sizeof(buffer), "%.1f%%", geometry.culled_percent);
                    line("Instances culled", buffer);
                }
                format_count(buffer, sizeof(buffer), geometry.meshlets);
                line("Visible meshlets", buffer);
                format_count(buffer, sizeof(buffer), geometry.triangles);
                line("Triangles", buffer);
            }

            divider();

            const Vector2& render = Renderer::GetResolutionRender();
            const Vector2& output = Renderer::GetResolutionOutput();
            const float scale = Renderer::GetResolutionScale();
            const uint32_t width = Renderer::GetScaledDimension(static_cast<uint32_t>(render.x), scale);
            const uint32_t height = Renderer::GetScaledDimension(static_cast<uint32_t>(render.y), scale);
            const bool dynamic = cvar_dynamic_resolution.GetValueAs<bool>() && !Renderer::IsStereoView();
            const bool ray_tracing = Renderer::IsRayTracedGiActive() || Renderer::IsRayTracedReflectionsActive() || Renderer::IsRayTracedShadowsActive();
            const char* lighting = path_tracing ? "Path tracing" : Renderer::IsRestirActive() ? "ReSTIR PT" : ray_tracing ? "Ray tracing" : "Raster";
            snprintf(buffer, sizeof(buffer), "%u x %u  ->  %u x %u", width, height, static_cast<uint32_t>(output.x), static_cast<uint32_t>(output.y));
            line(buffer, path_tracing ? "Reference" : upscaler_name(), col::text);
            const float output_scale = output.x > 0.0f ? 100.0f * static_cast<float>(width) / output.x : 0.0f;
            snprintf(buffer, sizeof(buffer), "%s%.0f%% of output width", dynamic ? "Dynamic  " : "", output_scale);
            line(buffer, lighting);

            divider();

            line(gpu_name, RHI_Device::GetApiTypeString());
            line(cpu_display_name.c_str(), display);
            y -= px(3.0f);
        }

        // panel, frosted glass over the frame
        const float panel_y1 = y + padding - px(4.0f);
        performance_metrics_rect = { panel_x0, panel_y0, panel_x1, panel_y1 };
        font_shapes->AddBackdropBlur(Vector2(panel_x0, panel_y0), Vector2(panel_x1, panel_y1));
        font_shapes->AddRect(Vector2(panel_x0, panel_y0), Vector2(panel_x1, panel_y1), col::panel);
        font_shapes->AddRect(Vector2(panel_x0, panel_y0), Vector2(panel_x1, panel_y0 + hairline), col::border);
        font_shapes->AddRect(Vector2(panel_x0, panel_y1 - hairline), Vector2(panel_x1, panel_y1), col::border);
        font_shapes->AddRect(Vector2(panel_x0, panel_y0 + hairline), Vector2(panel_x0 + hairline, panel_y1 - hairline), col::border);
        font_shapes->AddRect(Vector2(panel_x1 - hairline, panel_y0 + hairline), Vector2(panel_x1, panel_y1 - hairline), col::border);
        for (const OverlayRect& shape : rects)
        {
            font_shapes->AddRect(Vector2(shape.x0, shape.y0), Vector2(shape.x1, shape.y1), shape.color);
        }
    }

    void Profiler::DrawCompilationProgress()
    {
        // when the editor chrome is visible, the menu bar hosts the compilation status pill in unused titlebar space
        const bool editor_ui_visible = Engine::IsFlagSet(EngineMode::EditorVisible) && (!Engine::IsHeadless() || Engine::HasArgument("--headless-ui"));
        if (editor_ui_visible)
        {
            return;
        }

        using math::Vector2;
        namespace col = overlay_color;

        struct Row
        {
            const char* label;
            RHI_Compiler::Progress progress;
            Color bar_color;
        };
        array<Row, 4> rows;
        uint32_t row_count = 0;
        if (!RHI_Compiler::Shaders().IsPriorityIdle())
        {
            rows[row_count++] = { "PASS 1 - FAST SHADERS", RHI_Compiler::Shaders().GetProgress(), col::warn };
        }
        if (!RHI_Compiler::Shaders().IsBackgroundIdle())
        {
            rows[row_count++] = { "PASS 2 - OPTIMIZING SHADERS", RHI_Compiler::Shaders().GetBackgroundProgress(), col::accent };
        }
        if (!RHI_Compiler::Pipelines().IsPriorityIdle())
        {
            rows[row_count++] = { "PASS 1 - FAST PIPELINES", RHI_Compiler::Pipelines().GetProgress(), col::warn };
        }
        if (!RHI_Compiler::Pipelines().IsBackgroundIdle())
        {
            rows[row_count++] = { "PASS 2 - OPTIMIZING PIPELINES", RHI_Compiler::Pipelines().GetBackgroundProgress(), col::accent };
        }

        // cache hits and single shader reloads finish within a few frames, only sustained work earns a panel
        static double busy_sec = 0.0;
        busy_sec = row_count > 0 ? busy_sec + Timer::GetDeltaTimeRealSec() : 0.0;
        if (busy_sec < 0.25)
        {
            return;
        }

        Font* font_shapes = Renderer::GetFont(Renderer_Font::Standard).get();
        Font* font_small  = Renderer::GetFont(Renderer_Font::OverlaySmall).get();
        Font* font_body   = Renderer::GetFont(Renderer_Font::Overlay).get();
        if (!font_shapes || !font_small || !font_body)
        {
            return;
        }

        const float dpi = Window::GetDpiScale();
        auto px = [dpi](const float value)
        {
            return floor(value * dpi + 0.5f);
        };

        // tucked into the bottom-right corner so compilation never obstructs the center of the viewport
        const RHI_Viewport& viewport = Renderer::GetViewport();
        const float margin           = px(16.0f);
        const float padding          = px(12.0f);
        const float bar_height       = px(3.0f);
        const float row_height       = font_body->GetLineHeight() + px(5.0f) + bar_height;
        const float row_gap          = px(10.0f);
        const float panel_width      = px(310.0f);
        const float panel_height     = padding * 2.0f + row_height * row_count + row_gap * (row_count - 1);
        const float panel_x0         = max(margin, viewport.width - margin - panel_width);
        const float panel_x1         = panel_x0 + panel_width;
        const float panel_y1         = viewport.height - margin;
        const float panel_y0         = panel_y1 - panel_height;
        const float left             = panel_x0 + padding;
        const float right            = panel_x1 - padding;
        const float hairline         = max(1.0f, floor(dpi));

        font_shapes->AddBackdropBlur(Vector2(panel_x0, panel_y0), Vector2(panel_x1, panel_y1));
        font_shapes->AddRect(Vector2(panel_x0, panel_y0), Vector2(panel_x1, panel_y1), col::panel);
        font_shapes->AddRect(Vector2(panel_x0, panel_y0), Vector2(panel_x1, panel_y0 + hairline), col::border);
        font_shapes->AddRect(Vector2(panel_x0, panel_y1 - hairline), Vector2(panel_x1, panel_y1), col::border);

        char buffer[32];
        float y = panel_y0 + padding;
        for (uint32_t i = 0; i < row_count; i++)
        {
            const Row& row = rows[i];
            snprintf(buffer, sizeof(buffer), "%u / %u", row.progress.completed, row.progress.submitted);
            const float text_y = y + (font_body->GetLineHeight() - font_small->GetLineHeight()) * 0.5f;
            font_small->AddText(row.label, Vector2(left, text_y), col::muted);
            font_body->AddText(buffer, Vector2(right - font_body->GetTextWidth(buffer), y), col::text);

            const float bar_y0   = y + font_body->GetLineHeight() + px(5.0f);
            const float fraction = row.progress.submitted > 0 ? static_cast<float>(row.progress.completed) / static_cast<float>(row.progress.submitted) : 0.0f;
            font_shapes->AddRect(Vector2(left, bar_y0), Vector2(right, bar_y0 + bar_height), col::track);
            if (fraction > 0.0f)
            {
                font_shapes->AddRect(Vector2(left, bar_y0), Vector2(left + (right - left) * fraction, bar_y0 + bar_height), row.bar_color);
            }

            y += row_height + row_gap;
        }
    }
}
