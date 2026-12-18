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
#include <thread>
#include <vector>
#include "hardware_monitor.h"
#include "time_block.h"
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
        // Captured alongside the scopes, so delayed GPU readback and paused frames keep their original context.
        struct FrameMetadata
        {
            float target_hz = 0, budget_ms = 0;
            float fps_rendered = 0, fps_generated = 0;
            float latency_ms = 0, fg_latency_ms = 0;
            float ram_used_mb = 0, vram_used_mb = 0, vram_budget_mb = 0;
            HardwareUsage usage;
            uint32_t presents = 1, width = 0, height = 0;
            bool latency_valid = false, vsync = false, unlocked = false;
            bool render_thread = false, dynamic_resolution = false;
            bool path_tracing = false, restir = false;
            bool rt_gi = false, rt_reflections = false, rt_shadows = false;
        };
        static const FrameMetadata& GetCapturedMetadata();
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
        
        // Count issued commands. One indirect batch is one draw, even when it contains many draws.
        struct RhiMetrics
        {
            uint32_t draws              = 0;
            uint32_t dispatches         = 0;
            uint32_t barrier_batches    = 0;
            uint32_t layout_transitions = 0;
            uint32_t pipeline_binds     = 0;
            uint32_t pipeline_count     = 0;
            uint32_t timestamps_dropped = 0;
        };
        static thread_local RhiMetrics m_rhi;
        static const RhiMetrics& GetCapturedRhiMetrics();
        static bool TracksBarriersAndPipelineBinds();

    private:
        static void ReadTimeBlocks();
        static void DrawPerformanceMetrics();
        static void DrawCompilationProgress();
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
