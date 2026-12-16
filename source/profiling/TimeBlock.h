/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ======================
#include <atomic>
#include <chrono>
#include <memory>
#include "../rhi/RHI_Definitions.h"
//=================================

namespace spartan
{
    struct RHI_TimestampSample;

    enum class TimeBlockType
    {
        Cpu,
        Gpu,
        Max
    };

    class TimeBlock
    {
    public:
        TimeBlock() = default;
        ~TimeBlock();

        void Begin(
            uint32_t id,
            const char* name,
            TimeBlockType type,
            uint32_t parent_id = 0,
            uint32_t parent_tree_depth = 0,
            RHI_CommandList* cmd_list = nullptr,
            RHI_Queue_Type queue_type =
                RHI_Queue_Type::Max
        );
        void End();
        void RebaseCpu(double frame_start_ms);
        void ResolveGpuTimestamps(uint64_t global_reference_tick, float timestamp_period, uint64_t end_tick_override = 0);
        bool TryResolveGpu();
        uint64_t GetTimestampRawTick(uint32_t index) const;
        void ResolveGpuDuration(uint64_t end_tick_override = 0);

        bool IsTimingValid() const { return m_type == TimeBlockType::Cpu || m_gpu_timing_valid; }
        bool IsGpuCalibrated() const { return m_calibration.calibrated; }
        double GetCalibrationDeviationMs() const { return m_calibration.deviation_ms; }

        TimeBlockType GetType()        const { return m_type; }
        const char* GetName()          const { return m_name; }
        bool HasParent()               const { return m_parent_id != 0; }
        uint32_t GetParentId()         const { return m_parent_id; }
        uint32_t GetTreeDepth()        const { return m_tree_depth; }
        uint32_t GetTreeDepthMax()     const { return m_max_tree_depth.load(std::memory_order_relaxed); }
        float GetDuration()            const { return m_duration; }
        bool IsComplete()              const { return m_is_complete; }
        uint32_t GetId()               const { return m_id; }
        float GetStartMs()             const { return m_start_ms; }
        float GetEndMs()               const { return m_end_ms; }
        RHI_Queue_Type GetQueueType()  const { return m_queue_type; }
        RHI_CommandList* GetCmdList()  const { return m_cmd_list; }
        uint32_t GetTimestampIndexStart() const { return m_timestamp_index_start; }
        uint32_t GetTimestampIndexEnd()   const { return m_timestamp_index_end; }
        bool IsSubmission()            const { return m_is_submission; }
        const RHI_SubmissionSync& GetSubmissionSync() const;
        bool IsRenderThread()         const { return m_render_thread; }
        uint64_t GetOriginFrame()     const { return m_origin_frame; }
        void SetOrigin(uint64_t frame, bool render_thread) { m_origin_frame = frame; m_render_thread = render_thread; }
        void SetSubmission(bool value)       { m_is_submission = value; }

    private:    
        static std::atomic<uint32_t> m_max_tree_depth;

        const char* m_name         = nullptr;
        TimeBlockType m_type       = TimeBlockType::Max;
        float m_duration           = 0.0f;
        uint32_t m_parent_id       = 0;
        uint32_t m_tree_depth      = 0;
        bool m_is_complete         = false;
        uint32_t m_id                   = 0;
        uint32_t m_timestamp_index_start = 0;
        uint32_t m_timestamp_index_end   = 0;

        // timeline data (frame-relative offsets in milliseconds)
        float m_start_ms           = 0.0f;
        float m_end_ms             = 0.0f;
        RHI_Queue_Type m_queue_type = RHI_Queue_Type::Max;

        // dependencies
        RHI_CommandList* m_cmd_list = nullptr;
        std::shared_ptr<RHI_TimestampSample> m_timestamp_sample;

        // cpu timing
        double m_start = 0.0;
        double m_end = 0.0;
        double m_frame_start_ms = 0.0;
        RHI_TimestampCalibration m_calibration;
        uint64_t m_origin_frame = 0;
        bool m_render_thread = false;
        bool m_gpu_timing_valid = false;
        bool m_is_submission    = false;
    };
}
