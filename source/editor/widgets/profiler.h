/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "widget.h"
#include "profiling/profiler_trace.h"

class Profiler : public Widget
{
public:
    Profiler(Editor* editor);
    void OnTick() override;
    void OnTickVisible() override;

private:
    using Trace = spartan::ProfilerTrace;
    using Capture = Trace::Capture;
    using Scope = Trace::Scope;

    struct ViewScope
    {
        const Scope* scope;
        float offset;
        int frame_delta;
        int capture_index;
        int scope_index;
    };

    struct View
    {
        std::vector<ViewScope> scopes;
        std::vector<std::pair<int, float>> frame_starts;
        float earliest = 0, latest = 0;
    };

    void BuildView(int index);
    void DrawHistory();
    void DrawTimeline(const Capture& capture, float height);
    void DrawDetails(const Capture& capture, float height);
    void DrawFindings(const Capture& capture, float height);
    void DrawToolbar();
    void DrawFooter(const Capture& capture);
    void SelectCapture(int index);
    void Focus(int lane, int scope, float start, float end);

    const std::deque<Capture>& m_history = Trace::History();
    View m_view;
    int m_selected_capture = -1;
    uint64_t m_serial = 0;
    int m_selected_scope = -1;
    enum class Panel { Findings, Passes, Scopes, Counters };
    Panel m_panel = Panel::Findings;
    bool m_show_cpu = true;
    bool m_show_gpu = true;
    bool m_inspect_narrow = false;
    bool m_collapsed[Trace::LaneCount] = {};
    bool m_fit = true;
    bool m_auto_fit = true;
    int m_reveal_lane = -1;
    float m_highlight_start = 0, m_highlight_end = 0;
    float m_offset_ms = 0.0f;
    float m_range_ms = 16.667f;
    float m_details_fraction = 0.4f;
    ImGuiTextFilter m_filter;
};
