/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "Profiler.h"
#include <array>
#include <deque>
#include <utility>

namespace spartan
{
    // Main-thread service shared by the editor and MCP. No command lists, query objects or GPU
    // resources survive in history. Scope IDs are local to the capture, origin_frame follows the work.
    class ProfilerTrace
    {
    public:
        enum Lane { Main, Graphics, Compute, Copy, Present, Other, Render, LaneCount };
        static bool IsCpu(int lane) { return lane == Main || lane == Render; }
        static const char* LaneName(int lane);
        static constexpr size_t history_limit = 600;
        static constexpr size_t analysis_window = 60;
        using Intervals = std::vector<std::pair<float, float>>;

        struct Scope
        {
            std::string name;
            float start, end, duration, self;
            uint32_t depth, id, parent_id;
            int lane;
            uint64_t origin_frame;
            bool wait, submission;
        };

        struct Submission
        {
            uint32_t id;
            RHI_SubmissionSync sync;
        };

        struct Capture
        {
            uint64_t revision = 0; // engine frame
            uint64_t serial = 0;   // monotonically increasing capture ID
            double frame_start = 0;
            float wall = 0, pacing = 0;
            float main_active = 0, main_wait = 0, render_active = 0, render_wait = 0;
            float gpu = 0, gpu_covered = 0, gpu_first = 0, gpu_last = 0;
            std::array<float, LaneCount> covered = {};
            double calibration_deviation_ms = 0;
            bool calibrated = true, has_gpu = false;
            uint32_t invalid_gpu = 0, incomplete = 0;
            Profiler::RhiMetrics rhi;
            Profiler::FrameMetadata meta;
            std::vector<Scope> scopes;
            std::vector<Submission> submissions;
            bool Reliable() const { return has_gpu && calibrated && !invalid_gpu && !incomplete && !rhi.timestamps_dropped; }
        };

        struct Edge
        {
            uint64_t producer_frame, consumer_frame;
            uint32_t producer_id, consumer_id;
            int producer_lane, consumer_lane;
            float signal_ms, start_ms, submitted_ms; // relative to the selected frame
            bool submit_known;
        };

        struct Finding
        {
            std::string kind, title, detail;
            int lane;
            uint32_t scope_id; // 0 for an interval without a named scope
            float start, end, duration;
            uint32_t occurrences, samples;
        };

        struct Pass
        {
            std::string name;
            int lane;
            uint32_t scope_id, calls, samples;
            float total, self, median, p95, worst, baseline, delta;
            bool has_baseline;
        };

        struct Analysis
        {
            bool has_neighbours = false, overlap_valid = false, comparable = false;
            float queue_overlap = 0, frame_overlap = 0, gap = 0;
            Intervals graphics, compute, gaps;
            std::vector<Edge> edges;
            std::vector<Finding> findings;
            std::vector<Pass> passes;
        };

        static void Publish();
        static void Reset();
        static void Clear();
        static const std::deque<Capture>& History();
        static int Selected();
        static int Find(uint64_t frame);
        static bool Select(int index);
        static bool IsPaused();
        static void SetPaused(bool pause);
        static bool Pin(int index);
        static const Capture* Baseline();
        static void SetSpikeMs(float ms);
        static float SpikeMs();
        static void SetRemoteContinuous(bool enable);
        static bool RemoteContinuous();
        static const Analysis& Analyze(int index);
    };
}
