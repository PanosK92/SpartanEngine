/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "ProfilerTrace.h"
#include "../rhi/RHI_Device.h"

namespace spartan
{
    namespace trace
    {
        using namespace std;
        using Trace = ProfilerTrace;
        using Capture = Trace::Capture;
        using Scope = Trace::Scope;
        using Intervals = Trace::Intervals;
        using Analysis = Trace::Analysis;
        using Pass = Trace::Pass;

        // Also cap the number of scopes, since capture size varies drastically with scene complexity.
        constexpr size_t scope_limit = 400000;
        deque<Capture> history;
        size_t scope_count = 0;
        optional<Capture> baseline;
        bool paused = false;
        bool remote_continuous = false;
        int selected = -1;
        float spike_ms = 0;
        double armed_at = 0;
        uint64_t pending_spike = 0;
        Analysis analysis;
        int analyzed = -1;

        void merge(Intervals& intervals)
        {
            sort(intervals.begin(), intervals.end());
            size_t size = 0;
            for (const auto& interval : intervals)
            {
                if (size && interval.first <= intervals[size - 1].second)
                    intervals[size - 1].second = max(intervals[size - 1].second, interval.second);
                else
                    intervals[size++] = interval;
            }
            intervals.resize(size);
        }

        float coverage(Intervals& intervals)
        {
            merge(intervals);
            float ms = 0;
            for (auto [start, end] : intervals) ms += end - start;
            return ms;
        }

        float overlap(const Intervals& a, const Intervals& b, float from, float to)
        {
            size_t i = 0, j = 0;
            float ms = 0;
            while (i < a.size() && j < b.size())
            {
                ms += max(0.0f, min({to, a[i].second, b[j].second}) - max({from, a[i].first, b[j].first}));
                if (a[i].second < b[j].second) ++i; else ++j;
            }
            return ms;
        }

        int lane_for(const TimeBlock& block)
        {
            if (block.GetType() == TimeBlockType::Cpu) return block.IsRenderThread() ? Trace::Render : Trace::Main;
            switch (block.GetQueueType())
            {
                case RHI_Queue_Type::Graphics: return Trace::Graphics;
                case RHI_Queue_Type::Compute: return Trace::Compute;
                case RHI_Queue_Type::Copy: return Trace::Copy;
                case RHI_Queue_Type::Present: return Trace::Present;
                default: return Trace::Other;
            }
        }

        Capture capture_frame()
        {
            Capture c;
            c.serial = Profiler::GetCaptureRevision();
            c.revision = Profiler::GetCapturedFrameNumber();
            c.frame_start = Profiler::GetCapturedFrameStartMs();
            c.wall = Profiler::GetCapturedFrameDurationMs();
            c.pacing = Profiler::GetCapturedPacingTimeMs();
            c.incomplete = Profiler::GetCapturedIncompleteCount();
            c.rhi = Profiler::GetCapturedRhiMetrics();
            c.meta = Profiler::GetCapturedMetadata();
            const auto& blocks = Profiler::GetTimeBlocks();
            c.scopes.reserve(blocks.size());
            array<Intervals, Trace::LaneCount> lanes;
            Intervals main_wait, render_wait, gpu;
            unordered_map<uint32_t, size_t> indices;
            indices.reserve(blocks.size());
            for (const auto& block : blocks)
            {
                const bool cpu = block.GetType() == TimeBlockType::Cpu;
                const float start = block.GetStartMs(), end = block.GetEndMs();
                if (!block.IsComplete() || !block.GetName() || !block.IsTimingValid() || !isfinite(block.GetDuration()) ||
                    !isfinite(start) || !isfinite(end) || end < start)
                {
                    if (cpu) ++c.incomplete; else ++c.invalid_gpu;
                    continue;
                }
                const int lane = lane_for(block);
                const bool wait = cpu && Profiler::IsCpuWait(block.GetName());
                if (wait) (lane == Trace::Main ? main_wait : render_wait).emplace_back(start, end);
                if (!cpu)
                {
                    c.has_gpu = true;
                    c.calibrated &= block.IsGpuCalibrated();
                    c.calibration_deviation_ms = max(c.calibration_deviation_ms, block.GetCalibrationDeviationMs());
                    gpu.emplace_back(start, end);
                }
                lanes[lane].emplace_back(start, end);
                indices.emplace(block.GetId(), c.scopes.size());
                c.scopes.push_back({block.GetName(), start, end, block.GetDuration(), block.GetDuration(),
                    block.GetTreeDepth(), block.GetId(), block.GetParentId(), lane, block.GetOriginFrame(), wait, block.IsSubmission()});
                if (block.IsSubmission()) c.submissions.push_back({block.GetId(), block.GetSubmissionSync()});
            }

            // Nested GPU scopes can overlap. Subtract the union of the direct children on this lane.
            unordered_map<size_t, Intervals> children;
            for (const Scope& s : c.scopes)
            {
                if (!s.parent_id) continue;
                const auto it = indices.find(s.parent_id);
                if (it == indices.end()) continue;
                const auto& parent = c.scopes[it->second];
                if (parent.lane != s.lane) continue;
                const float a = max(parent.start, s.start), b = min(parent.end, s.end);
                if (b > a) children[it->second].emplace_back(a, b);
            }
            for (auto& [index, spans] : children)
                c.scopes[index].self = max(0.0f, c.scopes[index].duration - coverage(spans));
            for (int i = 0; i < Trace::LaneCount; ++i) c.covered[i] = coverage(lanes[i]);
            c.main_wait = coverage(main_wait);
            c.render_wait = coverage(render_wait);
            c.main_active = max(0.0f, c.covered[Trace::Main] - c.main_wait);
            c.render_active = max(0.0f, c.covered[Trace::Render] - c.render_wait);
            if (c.has_gpu && c.calibrated)
            {
                c.gpu_covered = coverage(gpu);
                c.gpu_first = gpu.front().first;
                c.gpu_last = gpu.back().second;
                c.gpu = c.gpu_last - c.gpu_first;
            }
            return c;
        }

        bool consecutive(int left)
        {
            return left >= 0 && left + 1 < static_cast<int>(history.size()) &&
                history[left].revision + 1 == history[left + 1].revision &&
                history[left].frame_start < history[left + 1].frame_start;
        }

        int live_index()
        {
            int last = static_cast<int>(history.size()) - 1;
            return consecutive(last - 1) ? last - 1 : last;
        }

        bool comparable(const Capture& a, const Capture& b)
        {
            const auto& x = a.meta;
            const auto& y = b.meta;
            return x.width == y.width && x.height == y.height && x.render_thread == y.render_thread &&
                x.path_tracing == y.path_tracing && x.restir == y.restir && x.rt_gi == y.rt_gi &&
                x.rt_reflections == y.rt_reflections && x.rt_shadows == y.rt_shadows && x.presents == y.presents &&
                x.dynamic_resolution == y.dynamic_resolution && x.vsync == y.vsync && abs(x.budget_ms - y.budget_ms) < 0.01f;
        }

        void analyze_queues(int index, Analysis& result)
        {
            const Capture& c = history[index];
            if (!c.Reliable()) return;
            const bool previous = consecutive(index - 1) && history[index - 1].Reliable();
            const bool next = consecutive(index) && history[index + 1].Reliable();
            result.has_neighbours = previous && next;
            Intervals own, other;
            struct Endpoint { const Scope* scope; int index; float offset; };
            map<pair<uint64_t, uint64_t>, Endpoint> signals;
            for (int i = index - int(previous); i <= index + int(next); ++i)
            {
                const Capture& f = history[i];
                const float offset = static_cast<float>(f.frame_start - c.frame_start);
                unordered_map<uint32_t, const Scope*> submissions;
                for (const Scope& s : f.scopes)
                {
                    if (Trace::IsCpu(s.lane)) continue;
                    if (s.submission) submissions.emplace(s.id, &s);
                    const auto span = make_pair(s.start + offset, s.end + offset);
                    if (s.lane == Trace::Graphics) result.graphics.push_back(span);
                    if (s.lane == Trace::Compute) result.compute.push_back(span);
                    (i == index ? own : other).push_back(span);
                }
                for (const auto& sub : f.submissions)
                {
                    for (const auto& signal : sub.sync.signals)
                        if (signal.id) signals[{signal.id, signal.value}] = {submissions.at(sub.id), i, offset};
                }
            }

            // Follow explicit fence/semaphore values only. Never infer a dependency from touching bars.
            for (const auto& sub : c.submissions)
            {
                const auto target = find_if(c.scopes.begin(), c.scopes.end(), [&](const Scope& s) { return s.id == sub.id; });
                if (target == c.scopes.end()) continue;
                for (const auto& wait : sub.sync.waits)
                {
                    if (!wait.id) continue;
                    const auto it = signals.find({wait.id, wait.value});
                    if (it == signals.end()) continue;
                    const auto& src = it->second;
                    if (src.scope->lane == target->lane || src.index > index) continue;
                    const bool known = sub.sync.submitted_ms > 0;
                    result.edges.push_back({history[src.index].revision, c.revision, src.scope->id, sub.id, src.scope->lane,
                        target->lane, src.scope->end + src.offset, target->start,
                        known ? static_cast<float>(sub.sync.submitted_ms - c.frame_start) : 0.0f, known});
                }
            }

            merge(result.graphics);
            merge(result.compute);
            if (!result.has_neighbours) return;
            result.overlap_valid = true;
            merge(own);
            merge(other);
            result.queue_overlap = overlap(result.graphics, result.compute, c.gpu_first, c.gpu_last);
            result.frame_overlap = overlap(own, other, c.gpu_first, c.gpu_last);

            // Only internal holes bracketed by measured graphics/compute work. Never call these GPU idle.
            Intervals combined = result.graphics;
            combined.insert(combined.end(), result.compute.begin(), result.compute.end());
            merge(combined);
            for (size_t i = 1; i < combined.size(); ++i)
            {
                const float a = max(c.gpu_first, combined[i - 1].second), b = min(c.gpu_last, combined[i].first);
                if (b <= a) continue;
                result.gaps.emplace_back(a, b);
                result.gap += b - a;
            }
        }

        bool is_pass(const Scope& s)
        {
            return !s.submission && !s.wait && s.name != "frame_active" && s.name != "render_thread_frame";
        }

        void diagnose(int index, Analysis& result)
        {
            const Capture& c = history[index];
            result.comparable = baseline && comparable(c, *baseline);
            const float budget = c.meta.budget_ms > 0 ? c.meta.budget_ms : 16.667f;
            const float threshold = max(0.25f, budget * 0.03f);
            auto add = [&](const char* kind, string title, string detail, int lane, uint32_t id, float a, float b,
                           uint32_t occurrences = 1, uint32_t samples = 1)
            {
                result.findings.push_back({kind, move(title), move(detail), lane, id, a, b, b - a, occurrences, samples});
            };

            // One value per frame, lane and name. Never treat N invocations in a single frame as N frames.
            array<unordered_map<string_view, size_t>, Trace::LaneCount> lookup;
            vector<const Scope*> largest;
            unordered_set<uint32_t> parents;
            const Scope* wait = nullptr;
            for (const auto& s : c.scopes)
            {
                if (s.parent_id) parents.insert(s.parent_id);
                if (s.wait && (!wait || s.duration > wait->duration)) wait = &s;
                if (!is_pass(s)) continue;
                auto [it, inserted] = lookup[s.lane].emplace(s.name, result.passes.size());
                if (inserted)
                {
                    Pass pass = {};
                    pass.name = s.name;
                    pass.lane = s.lane;
                    result.passes.push_back(move(pass));
                    largest.push_back(&s);
                }
                const size_t k = it->second;
                auto& p = result.passes[k];
                if (s.duration > largest[k]->duration) largest[k] = &s;
                p.scope_id = largest[k]->id;
                p.total += s.duration;
                p.self += s.self;
                ++p.calls;
            }

            struct Series
            {
                array<float, Trace::analysis_window> ms = {};
                uint32_t count = 0;
                int last = -1;
            };
            vector<Series> series(result.passes.size());
            uint32_t waited = 0, sampled = 0;
            const int first = max(0, index + 1 - static_cast<int>(Trace::analysis_window));
            for (int i = first; i <= index; ++i)
            {
                const auto& f = history[i];
                if (!comparable(c, f) || f.incomplete) continue;
                bool hit = false;
                ++sampled;
                for (const Scope& s : f.scopes)
                {
                    if (s.wait && wait && s.lane == wait->lane && s.name == wait->name && s.duration >= threshold) hit = true;
                    if (!Trace::IsCpu(s.lane) && !f.Reliable()) continue;
                    const auto& lane = lookup[s.lane];
                    auto it = lane.find(s.name);
                    if (it == lane.end()) continue;
                    auto& values = series[it->second];
                    if (values.last != i) { ++values.count; values.last = i; }
                    values.ms[values.count - 1] += s.duration;
                }
                if (hit) ++waited;
            }
            if (baseline)
            {
                for (const auto& s : baseline->scopes)
                {
                    const auto& lane = lookup[s.lane];
                    auto it = lane.find(s.name);
                    if (it == lane.end()) continue;
                    Pass& p = result.passes[it->second];
                    p.has_baseline = true;
                    p.baseline += s.duration;
                    p.delta = p.total - p.baseline;
                }
            }
            const Scope* costly = nullptr;
            const Pass* regression = nullptr;
            float increase = threshold;
            for (size_t i = 0; i < result.passes.size(); ++i)
            {
                auto& p = result.passes[i];
                auto& values = series[i];
                if (const auto n = p.samples = values.count)
                {
                    sort(values.ms.begin(), values.ms.begin() + n);
                    p.median = 0.5f * (values.ms[(n - 1) / 2] + values.ms[n / 2]);
                    p.p95 = values.ms[(95 * n - 1) / 100];
                    p.worst = values.ms[n - 1];
                }
                const auto& s = *largest[i];
                if (parents.count(s.id) || c.incomplete || (!Trace::IsCpu(s.lane) && !c.Reliable())) continue;
                if (!Trace::IsCpu(s.lane) && (!costly || s.duration > costly->duration)) costly = &s;
                const bool pinned = result.comparable && p.has_baseline && !baseline->incomplete &&
                    (Trace::IsCpu(s.lane) || baseline->Reliable());
                if (!pinned && p.samples < 8) continue;
                const float reference = pinned ? p.baseline : p.median;
                if (p.total - reference > increase && p.total > 1.25f * reference)
                {
                    increase = p.total - reference;
                    regression = &p;
                }
            }
            if (wait && !c.incomplete && wait->duration >= threshold)
            {
                string detail = "Check what releases this wait before optimizing the surrounding CPU work.";
                if (wait->name == "render_thread_wait")
                {
                    detail = "Follow the previous frame on Render to see what kept Main waiting.";
                    const Scope* blocking = nullptr;
                    float overlap_ms = threshold;
                    for (const Scope& s : c.scopes)
                    {
                        if (s.lane != Trace::Render || (!s.wait && parents.count(s.id)) || s.name == "render_thread_frame") continue;
                        const float ms = min(s.end, wait->end) - max(s.start, wait->start);
                        if (ms > overlap_ms) { blocking = &s; overlap_ms = ms; }
                    }
                    if (blocking)
                    {
                        char reason[256];
                        snprintf(reason, sizeof(reason), "Render spent %.2f ms of this wait in %s on frame %llu. %s", overlap_ms,
                            blocking->name.c_str(), static_cast<unsigned long long>(blocking->origin_frame),
                            blocking->wait ? "Inspect the underlying wait first." : "Inspect that scope on Render.");
                        detail = reason;
                    }
                }
                else if (wait->name.find("present") != string::npos || wait->name.find("acquire") != string::npos)
                    detail = "Check presentation pacing and VSync before attributing this time to CPU work.";
                else if (wait->name == "frame_slot_wait") detail = "Check the earlier frame still using this frame slot.";
                add("cpu_wait", wait->name, detail, wait->lane, wait->id, wait->start, wait->end, waited, sampled);
            }
            if (regression)
            {
                const auto& p = *regression;
                const auto* s = largest[lookup[p.lane].at(p.name)];
                const bool pinned = result.comparable && p.has_baseline && !baseline->incomplete &&
                    (Trace::IsCpu(p.lane) || baseline->Reliable());
                char message[200];
                snprintf(message, sizeof(message), "%.2f ms across %u calls, up %.2f ms against %s. Inspect the longest call.",
                    p.total, p.calls, increase, pinned ? "the pinned frame" : "the recent median");
                add("pass_regression", p.name, message, s->lane, s->id, s->start, s->end);
            }
            if (result.overlap_valid)
            {
                const double uncertainty = max({c.calibration_deviation_ms, history[index - 1].calibration_deviation_ms,
                    history[index + 1].calibration_deviation_ms});
                const float floor_ms = max(threshold, static_cast<float>(uncertainty * 2));
                // Only the part after both CPU enqueue and the consumer queue's previous work is exposed.
                // Other dependencies may also be pending, so this is a candidate rather than a savings estimate.
                float exposed = floor_ms, start = 0;
                const Trace::Edge* edge = nullptr;
                for (const auto& e : result.edges)
                {
                    if (!e.submit_known || (e.consumer_lane != Trace::Graphics && e.consumer_lane != Trace::Compute)) continue;
                    if ((e.producer_lane != Trace::Graphics && e.producer_lane != Trace::Compute) || e.signal_ms > e.start_ms + uncertainty) continue;
                    const auto& spans = e.consumer_lane == Trace::Graphics ? result.graphics : result.compute;
                    float ready = max(0.0f, e.submitted_ms);
                    for (auto [a, b] : spans)
                    {
                        if (a < e.start_ms) ready = max(ready, min(b, e.start_ms));
                    }
                    if (e.signal_ms - ready > exposed)
                    {
                        edge = &e;
                        start = ready;
                        exposed = e.signal_ms - ready;
                    }
                }
                if (edge)
                {
                    add("queue_dependency", string(Trace::LaneName(edge->consumer_lane)) + " depends on " + Trace::LaneName(edge->producer_lane),
                        "Possible wait after submission. Check which independent work can run before the signal. The interval is an upper bound.",
                        edge->consumer_lane, edge->consumer_id, start, edge->signal_ms);
                }
                pair<float, float> longest = {};
                for (auto span : result.gaps)
                    if (span.second - span.first > longest.second - longest.first) longest = span;
                if (longest.second - longest.first >= floor_ms)
                    add("queue_gap", "Graphics / compute gap", "Check CPU submission timing, copy work and missing markers in this interval.",
                        Trace::Graphics, 0, longest.first, longest.second);
            }
            if (costly && costly->duration > budget * 0.15f && (!regression || regression->scope_id != costly->id))
                add("gpu_pass", costly->name, "Large GPU pass relative to the frame budget. Check its history and overlap before tuning it.",
                    costly->lane, costly->id, costly->start, costly->end);

            // This is context for the capture. The OS sample spans many frames and
            // cannot identify a specific stall or predict how much time it cost.
            const auto& usage = c.meta.usage;
            if (usage.gpu_process > 0 && usage.gpu_system >= 90 && usage.gpu_system - usage.gpu_process >= 15)
            {
                char message[192];
                snprintf(message, sizeof(message), "Spartan used %.0f%% of its busiest GPU engine, %.0f%% total across all processes. Check other GPU workloads before comparing frame times.",
                    usage.gpu_process, usage.gpu_system);
                add("gpu_contention", "Possible GPU contention", message, Trace::Other, 0, 0, 0);
            }
            stable_sort(result.findings.begin(), result.findings.end(), [](const auto& a, const auto& b) { return a.duration > b.duration; });
            stable_sort(result.passes.begin(), result.passes.end(), [](const Pass& a, const Pass& b) { return a.total > b.total; });
        }
    }

    const char* ProfilerTrace::LaneName(int lane)
    {
        static constexpr const char* names[] = {"main", "graphics", "compute", "copy", "present", "other", "render"};
        return lane >= 0 && lane < LaneCount ? names[lane] : "unknown";
    }

    void ProfilerTrace::Publish()
    {
        using namespace trace;
        if (paused || Profiler::GetTimeBlocks().empty()) return;
        auto c = capture_frame();
        if (c.scopes.empty()) return;
        // A minimized or invalid viewport can tick repeatedly without advancing the renderer.
        // Keep one entry for that frame number, replacing it once rendering resumes.
        if (!history.empty() && history.back().revision == c.revision)
        {
            if (!c.has_gpu && history.back().has_gpu) return;
            scope_count -= history.back().scopes.size();
            history.pop_back();
            pending_spike = 0;
        }
        scope_count += c.scopes.size();
        history.push_back(std::move(c));
        while (history.size() > history_limit || (scope_count > scope_limit && history.size() > 1))
        {
            scope_count -= history.front().scopes.size();
            history.pop_front();
        }
        analyzed = -1;
        selected = live_index();
        // Wait for one successor so a triggered capture can include work from both sides.
        if (pending_spike && history.size() >= 2 && history[history.size() - 2].serial == pending_spike)
        {
            Select(static_cast<int>(history.size()) - 2);
            return;
        }
        pending_spike = spike_ms > 0 && history.back().frame_start >= armed_at && history.back().wall >= spike_ms ? history.back().serial : 0;
    }

    void ProfilerTrace::Clear()
    {
        using namespace trace;
        history.clear();
        scope_count = pending_spike = 0;
        baseline.reset();
        analysis = {};
        selected = analyzed = -1;
    }

    void ProfilerTrace::Reset()
    {
        Clear();
        trace::remote_continuous = trace::paused = false;
        trace::spike_ms = 0;
    }

    const std::deque<ProfilerTrace::Capture>& ProfilerTrace::History() { return trace::history; }
    int ProfilerTrace::Selected() { return trace::selected; }
    int ProfilerTrace::Find(uint64_t frame)
    {
        for (int i = static_cast<int>(trace::history.size()) - 1; i >= 0; --i)
            if (trace::history[i].revision == frame) return i;
        return -1;
    }
    bool ProfilerTrace::Select(int index)
    {
        if (index < 0 || index >= static_cast<int>(trace::history.size())) return false;
        trace::selected = index;
        SetPaused(true);
        return true;
    }
    bool ProfilerTrace::IsPaused() { return trace::paused; }
    void ProfilerTrace::SetPaused(bool pause)
    {
        trace::pending_spike = 0;
        trace::paused = pause;
        if (!pause)
        {
            trace::selected = trace::live_index();
            SetSpikeMs(trace::spike_ms);
        }
    }
    bool ProfilerTrace::Pin(int index)
    {
        if (index < -1 || index >= static_cast<int>(trace::history.size())) return false;
        if (index < 0) trace::baseline.reset();
        else trace::baseline = trace::history[index];
        trace::analyzed = -1;
        return true;
    }
    const ProfilerTrace::Capture* ProfilerTrace::Baseline() { return trace::baseline ? &*trace::baseline : nullptr; }
    void ProfilerTrace::SetSpikeMs(float ms)
    {
        trace::spike_ms = std::isfinite(ms) ? std::max(0.0f, ms) : 0;
        // GPU readback can still deliver captures from before the user armed the trigger.
        trace::armed_at = trace::spike_ms > 0 ? RHI_Device::GetCpuTimestampMs() : 0;
        trace::pending_spike = 0;
    }
    float ProfilerTrace::SpikeMs() { return trace::spike_ms; }
    void ProfilerTrace::SetRemoteContinuous(bool enable) { trace::remote_continuous = enable; }
    bool ProfilerTrace::RemoteContinuous() { return trace::remote_continuous; }

    const ProfilerTrace::Analysis& ProfilerTrace::Analyze(int index)
    {
        using namespace trace;
        if (index < 0 || index >= static_cast<int>(history.size()))
        {
            static const Analysis empty;
            return empty;
        }
        if (analyzed != index)
        {
            analysis = {};
            analyze_queues(index, analysis);
            diagnose(index, analysis);
            analyzed = index;
        }
        return analysis;
    }
}
