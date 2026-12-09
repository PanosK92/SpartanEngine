/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =========
#include <chrono>
#include <string>
#include <vector>
#include "TimeBlock.h"
#include <algorithm>
//====================

#define SP_PROFILE_CPU_START(name) spartan::Profiler::TimeBlockStart(name, spartan::TimeBlockType::Cpu, nullptr);
#define SP_PROFILE_CPU_END()       spartan::Profiler::TimeBlockEnd(spartan::TimeBlockType::Cpu);

// msvc's __FUNCTION__ already includes the class name (e.g. "World::Tick")
// gcc/clang's __FUNCTION__ doesn't, so we use __PRETTY_FUNCTION__ there instead
#ifdef _MSC_VER
    #define SP_PROFILE_CPU() ScopedTimeBlock time_block = ScopedTimeBlock(__FUNCTION__)
#else
    #define SP_PROFILE_CPU() ScopedTimeBlock time_block = ScopedTimeBlock(__PRETTY_FUNCTION__)
#endif

namespace spartan
{
    class Profiler
    {
    public:
        static void Initialize();
        static void Shutdown();
        static void FrameStart();
        static void PostTick();

        static void TimeBlockStart(const char* func_name, TimeBlockType type, RHI_CommandList* cmd_list = nullptr, RHI_Queue_Type queue_type = RHI_Queue_Type::Max);
        static void TimeBlockEnd(TimeBlockType type = TimeBlockType::Max, RHI_CommandList* cmd_list = nullptr);
        // one gpu scope per command list submission, so untimed work and waits between submissions are visible
        static void SubmissionBegin(RHI_CommandList* cmd_list, RHI_Queue_Type queue_type);
        static void SubmissionEnd(RHI_CommandList* cmd_list);
        static void ClearMetrics();
        
        // properties
        static const std::vector<TimeBlock>& GetTimeBlocks();
        static uint64_t GetCaptureRevision();
        static float GetTimeCpuLast();
        static float GetTimeGpuLast();
        static float GetTimeFrameLast();
        static float GetFrameDurationMs();
        static float GetCapturedFrameDurationMs();
        static float GetCapturedPacingTimeMs();
        static uint64_t GetCapturedFrameNumber();
        // absolute cpu time (ms) the captured frame started at, places consecutive captures on one timeline
        static double GetCapturedFrameStartMs();
        static uint32_t GetCapturedIncompleteCount();
        static uint32_t GetCapturedDroppedTimestamps();
        // rendered frames per second, frame generation adds the generated ones on top of these for the display
        static float GetFps();
        static float GetFpsGenerated();
        static float GetFpsPresented();
        static bool IsFrameGenerating();
        // input to display delay frame generation adds by holding each rendered frame back, included in GetInputLatencyMs
        static float GetFrameGenerationLatencyMs();
        // Age of the input sample in the frame that is scanning out, in milliseconds.
        static void MarkInputSample();
        static void MarkPresented(uint32_t image_index, void* dxgi_swapchain = nullptr);
        static void MarkImageReleased(uint32_t image_index);
        static float GetInputLatencyMs();
        static bool HasInputLatency();
        static float GetUpdateInterval();
        static void SetUpdateInterval(float interval);
        static bool IsCpuStuttering();
        static bool IsGpuStuttering();
        static void SetVisualized(bool value);
        static bool IsVisualized();
        // performance overlay bounds in renderer viewport pixels, false when it was not drawn last frame
        static bool GetPerformanceMetricsRect(float& x0, float& y0, float& x1, float& y1);

        // csv capture
        static bool StartRecording();
        static void StopRecording();
        static bool IsRecording();
        static bool IsRecordingStopping();
        static uint64_t GetRecordedFrameCount();
        static const std::string& GetRecordingFilePath();
        static const std::string& GetRecordingError();

        // timeline helpers
        static float GetCpuOffsetMs(double time_ms);
        static double GetFrameStartMs();
        static const RHI_TimestampCalibration& GetGpuCalibration(RHI_Queue_Type queue);
        static void SetContinuous(bool enabled);
        static bool IsContinuous();
        static bool IsCpuWait(const char* name);

        // dedicated render thread profiling
        static void SetRenderThreadId(std::thread::id id);
        static void BeginRenderThreadFrame();
        static void EndRenderThreadFrame();
        static void CommitRenderThreadBlocks();
        static float GetTimeRenderThreadActiveLast();
        
        // metrics - rhi
        static uint32_t m_rhi_draw;
        static uint32_t m_rhi_instance_count;
        static uint32_t m_rhi_timeblock_count;
        static uint32_t m_rhi_pipeline_barriers;
        static uint32_t m_rhi_layout_barriers;
        // last completed frame snapshot (retained across ClearRhiMetrics for diagnostics/MCP queries)
        static uint32_t m_rhi_draw_last;
        static uint32_t m_rhi_instance_count_last;
        static uint32_t m_rhi_timeblock_count_last;
        static uint32_t m_rhi_pipeline_barriers_last;
        static uint32_t m_rhi_layout_barriers_last;
        static uint32_t m_rhi_bindings_pipeline_last;
        static uint32_t m_rhi_descriptor_set_count_last;
        static uint32_t m_rhi_bindings_buffer_index;
        static uint32_t m_rhi_bindings_buffer_vertex;
        static uint32_t m_rhi_bindings_buffer_constant;
        static uint32_t m_rhi_bindings_buffer_structured;
        static uint32_t m_rhi_bindings_sampler;
        static uint32_t m_rhi_bindings_texture_sampled;
        static uint32_t m_rhi_bindings_shader_vertex;
        static uint32_t m_rhi_bindings_shader_pixel;
        static uint32_t m_rhi_bindings_shader_compute;
        static uint32_t m_rhi_bindings_render_target;
        static uint32_t m_rhi_bindings_texture_storage;
        static uint32_t m_rhi_bindings_pipeline;
        static uint32_t m_rhi_descriptor_set_count;
        static uint32_t m_rhi_timestamps_dropped;

    private:
        static void ReadTimeBlocks();

        static void ClearRhiMetrics()
        {
            m_rhi_draw                       = 0;
            m_rhi_instance_count             = 0;
            m_rhi_timeblock_count            = 0;
            m_rhi_pipeline_barriers          = 0;
            m_rhi_layout_barriers            = 0;
            m_rhi_bindings_buffer_index      = 0;
            m_rhi_bindings_buffer_vertex     = 0;
            m_rhi_bindings_buffer_constant   = 0;
            m_rhi_bindings_buffer_structured = 0;
            m_rhi_bindings_sampler           = 0;
            m_rhi_bindings_texture_sampled   = 0;
            m_rhi_bindings_shader_vertex     = 0;
            m_rhi_bindings_shader_pixel      = 0;
            m_rhi_bindings_shader_compute    = 0;
            m_rhi_bindings_render_target     = 0;
            m_rhi_bindings_texture_storage   = 0;
            m_rhi_bindings_pipeline          = 0;
            m_rhi_descriptor_set_count       = 0;
            m_rhi_timestamps_dropped         = 0;
        }

        static void DrawPerformanceMetrics();
        static void DrawCompilationProgress();
        static TimeBlock* GetLastIncompleteTimeBlock(
            TimeBlockType type,
            RHI_CommandList* cmd_list = nullptr,
            bool allow_cpu_root = false
        );
        static TimeBlock* GetLastIncompleteRenderThreadTimeBlock(
            TimeBlockType type,
            RHI_CommandList* cmd_list = nullptr,
            bool allow_cpu_root = false
        );
    };

    class ScopedTimeBlock
    {
    public:
        ScopedTimeBlock(const char* name = nullptr)
        {
            Profiler::TimeBlockStart(name, spartan::TimeBlockType::Cpu);
        }

        ~ScopedTimeBlock()
        {
            Profiler::TimeBlockEnd(spartan::TimeBlockType::Cpu);
        }
    };
}
