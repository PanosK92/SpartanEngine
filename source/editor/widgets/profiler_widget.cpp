/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "profiler.h"
#include "profiler_passes.h"
#include "display/display.h"
#include "../imgui/imgui_editor_ui.h"
#include "../imgui/imgui_properties.h"

#include <cmath>

using namespace std;

namespace
{
    using Track = spartan::ProfilerTrace;
    using intervals = Track::Intervals;
    constexpr const char* lane_names[] = { "CPU / Main", "GPU / Graphics", "GPU / Compute", "GPU / Copy", "GPU / Present", "GPU / Other", "CPU / Render" };
    constexpr const char* lane_shorts[] = { "Main", "Graphics", "Compute", "Copy", "Present", "Other", "Render" };

    ImU32 u32(const ImVec4& color)
    {
        return ImGui::EditorUi::color(color);
    }

    // every lane owns a hue, a scope keeps its exact shade across captures so the eye can track it frame to frame
    ImVec4 lane_tint(const int lane)
    {
        const float hues[] = { 0.40f, 0.60f, 0.10f, 0.78f, 0.92f, 0.66f, 0.76f };
        ImVec4 color;
        ImGui::ColorConvertHSVtoRGB(hues[lane], 0.50f, 0.85f, color.x, color.y, color.z);
        color.w = 1.0f;
        return color;
    }

    ImU32 scope_color(const string& name, int lane, bool dimmed = false)
    {
        uint32_t hash = 2166136261u;
        for (unsigned char c : name) hash = (hash ^ c) * 16777619u;
        const float base[] = { 0.37f, 0.57f, 0.07f, 0.75f, 0.89f, 0.63f, 0.73f };
        const float hue    = base[lane] + static_cast<float>(hash % 45) / 360.0f;
        const float value  = 0.62f + static_cast<float>((hash >> 8) % 12) / 100.0f;
        ImVec4 color       = ImColor::HSV(hue, 0.46f, value);
        color.w            = dimmed ? 0.22f : 1.0f;
        return ImGui::ColorConvertFloat4ToU32(color);
    }

    ImVec4 budget_tint(float ms, float budget)
    {
        if (budget <= 0) return ImGui::Style::color_text_muted;
        if (ms <= budget * 1.05f) return ImGui::Style::color_ok;
        if (ms <= budget * 1.5f) return ImGui::Style::color_warning;
        return ImGui::Style::color_error;
    }

    string fps_text(const float ms)
    {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%.0f fps", ms > 0.0f ? 1000.0f / ms : 0.0f);
        return buffer;
    }
}

Profiler::Profiler(Editor* editor) : Widget(editor)
{
    m_title = "Profiler";
    m_visible = false;
    m_toolbar_slot  = { ToolbarGroup::Diagnostics, 1 };
    m_toolbar_icon = static_cast<int>(spartan::IconType::Profiler);
    if (!spartan::Engine::IsStartupSmokeTest())
    {
        const float dpi = spartan::Window::GetDpiScale();
        m_size_initial = spartan::math::Vector2(min(1180 * dpi, spartan::Display::GetWidth() * 0.9f),
                                               min(800 * dpi, spartan::Display::GetHeight() * 0.85f));
    }
    m_size_min = spartan::math::Vector2(600, 500);
    fill(begin(m_collapsed), end(m_collapsed), true);
}

void Profiler::OnTick()
{
    spartan::Profiler::SetVisualized(m_visible && !Trace::IsPaused());
}

void Profiler::SelectCapture(int index)
{
    if (!Trace::Select(index)) return;
    m_selected_capture = index;
    m_selected_scope = -1;
    m_fit = true;
}

void Profiler::Focus(int lane, int scope, float start, float end)
{
    Trace::Select(m_selected_capture);
    m_selected_scope = scope;
    if (Trace::IsCpu(lane)) m_show_cpu = true; else m_show_gpu = true;
    if (scope >= 0) m_collapsed[lane] = false;
    m_reveal_lane = lane;
    m_highlight_start = start;
    m_highlight_end = end;
    m_range_ms = max(0.05f, (end - start) * 1.65f);
    m_offset_ms = max(m_view.earliest, start - m_range_ms * 0.2f);
    m_auto_fit = m_fit = false;
}

void Profiler::BuildView(int index)
{
    m_view.scopes.clear();
    m_view.frame_starts.clear();
    m_view.earliest = 0;
    const auto& selected = m_history[index];
    m_view.latest = selected.wall;
    for (int i = max(0, index - 2); i <= min(static_cast<int>(m_history.size()) - 1, index + 2); ++i)
    {
        const auto& c = m_history[i];
        const int delta = i - index;
        if (static_cast<int64_t>(c.revision) - static_cast<int64_t>(selected.revision) != delta) continue;
        const float offset = static_cast<float>(c.frame_start - selected.frame_start);
        m_view.frame_starts.emplace_back(delta, offset);
        for (size_t j = 0; j < c.scopes.size(); ++j)
        {
            const auto& scope = c.scopes[j];
            if (delta && !Trace::IsCpu(scope.lane) && (!c.Reliable() || !selected.Reliable())) continue;
            m_view.scopes.push_back({ &scope, offset, delta, i, static_cast<int>(j) });
            m_view.earliest = min(m_view.earliest, scope.start + offset);
            m_view.latest = max(m_view.latest, scope.end + offset);
        }
    }
}

void Profiler::DrawHistory()
{
    ImVec2 p0, p1;
    bool hovered = false;
    const float dpi = spartan::Window::GetDpiScale();
    const bool compact = ImGui::GetWindowHeight() < 600 * dpi;
    auto* draw = editor_ui::canvas("##capture_history", (compact ? 30.0f : 48.0f) * dpi, &p0, &p1, &hovered);
    if (m_history.empty()) return;
    const auto& current = m_history[m_selected_capture];
    const float budget = current.meta.budget_ms;
    float maximum = max(1.0f, budget * 1.6f);
    for (const auto& c : m_history) maximum = max(maximum, c.wall * 1.05f);
    const float left = p0.x + 5 * dpi, right = p1.x - 78 * dpi;
    const float base = p1.y - 5 * dpi;
    const float width = max(1.0f, right - left) / max(120.0f, static_cast<float>(m_history.size()));
    auto top = [&](float ms) { return base - max(1.0f, (base - p0.y - 5 * dpi) * ms / maximum); };
    const int n = static_cast<int>(m_history.size());
    const int over = hovered && ImGui::GetIO().MousePos.x < right ? n - 1 - static_cast<int>((right - ImGui::GetIO().MousePos.x) / width) : -1;
    for (int i = 0; i < n; ++i)
    {
        const auto& c = m_history[i];
        const float x = right - width * (n - i);
        const auto color = budget_tint(c.wall, c.meta.budget_ms);
        draw->AddRectFilled({x, top(c.wall)}, {x + max(1.0f, width - 1), base}, u32(ImGui::EditorUi::alpha(color, over == i ? 1.0f : 0.7f)));
        if (i && m_history[i - 1].revision + 1 != c.revision)
            draw->AddLine({x, p0.y + 2*dpi}, {x, p0.y + 5*dpi}, u32(ImGui::Style::color_text_faint));
        if (c.wall > c.meta.budget_ms * 1.5f)
            draw->AddCircleFilled({x + width * 0.5f, top(c.wall)}, 1.8f * dpi, u32(ImGui::Style::color_error));
    }
    const float x = right - width * (n - m_selected_capture - 0.5f);
    draw->AddLine({x, p0.y}, {x, base}, u32(ImGui::Style::color_accent_hi), max(2 * dpi, width - 1));
    draw->AddLine({left, top(budget)}, {right, top(budget)}, u32(ImGui::Style::color_text_muted));
    const float label_y = clamp(top(budget) - ImGui::GetFontSize() * 0.5f, p0.y, base - ImGui::GetFontSize());
    draw->AddText({right + 5 * dpi, label_y}, u32(ImGui::Style::color_text_muted), editor_ui::format::milliseconds(budget).c_str());
    if (over >= 0 && over < n)
    {
        const auto& c = m_history[over];
        ImGui::BeginTooltip();
        ImGui::Text("Frame %llu   %.2f ms   %s", static_cast<unsigned long long>(c.revision), c.wall, fps_text(c.wall).c_str());
        ImGui::Text("Main %.2f ms   Render %.2f ms   GPU %s", c.main_active, c.render_active,
            c.Reliable() ? editor_ui::format::milliseconds(c.gpu_covered).c_str() : "n/a");
        if (over > 0 && m_history[over - 1].revision + 1 != c.revision) ImGui::TextUnformatted("Break in sampling before this frame");
        ImGui::EndTooltip();
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) SelectCapture(over);
    }
}

void Profiler::DrawTimeline(const Capture& capture, float height)
{
    const float dpi = spartan::Window::GetDpiScale();
    const float row = max(22.0f * dpi, ImGui::GetTextLineHeight() + 6.0f * dpi);
    const float header = clamp((height - 20.0f * dpi) / 6.0f, ImGui::GetTextLineHeight() + 2.0f * dpi, row + 4.0f * dpi);

    const ImU32 col_canvas = u32(ImGui::Style::color_canvas_deep);
    const ImU32 col_panel  = u32(ImGui::Style::lerp(ImGui::Style::color_canvas_deep, ImGui::Style::color_panel, 0.65f));
    const ImU32 col_grid   = u32(ImGui::Style::color_border);
    const ImU32 col_muted  = u32(ImGui::Style::color_text_muted);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::Style::color_canvas_deep);
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::Style::color_border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, ImGui::EditorUi::scaled(6.0f));
    ImGui::BeginChild("##timeline", ImVec2(0, height), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollWithMouse);
    const float width = max(1.0f, ImGui::GetContentRegionAvail().x);
    const float labels = min(170.0f * dpi, width * 0.28f);
    const float track_width = max(1.0f, width - labels);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    auto* draw = ImGui::GetWindowDrawList();
    const auto& analysis = Trace::Analyze(m_selected_capture);
    const float budget = capture.meta.budget_ms;
    const bool show_occupancy = m_show_gpu && height >= header * 6 + 17 * dpi && analysis.overlap_valid &&
        (!analysis.graphics.empty() || !analysis.compute.empty());
    constexpr int lanes[] = {Trace::Main, Trace::Render, Trace::Graphics, Trace::Compute, Trace::Copy, Trace::Present, Trace::Other};
    uint32_t depths[Trace::LaneCount] = {}, min_depths[Trace::LaneCount];
    fill(begin(min_depths), end(min_depths), UINT32_MAX);
    float extent = max(capture.wall, 0.1f), first = 0.0f;
    for (const auto& item : m_view.scopes)
    {
        const Scope& s = *item.scope;
        depths[s.lane] = max(depths[s.lane], s.depth);
        min_depths[s.lane] = min(min_depths[s.lane], s.depth);
        if (!item.frame_delta)
        {
            extent = max(extent, s.end);
            first = min(first, s.start);
        }
    }
    const float earliest = m_view.earliest;
    float total_height = header + (show_occupancy ? header : 0.0f);
    float lane_y[Trace::LaneCount] = {};
    for (int lane : lanes)
    {
        if ((Trace::IsCpu(lane) ? !m_show_cpu : !m_show_gpu) || min_depths[lane] == UINT32_MAX) continue;
        lane_y[lane] = total_height;
        total_height += header + (m_collapsed[lane] ? 0 : row * (depths[lane] - min_depths[lane] + 1)) + 3.0f * dpi;
    }
    total_height = max(total_height, ImGui::GetContentRegionAvail().y);
    if (m_fit || m_auto_fit)
    {
        // the fit spans the selected frame from its cpu start to its last gpu pass, neighbours are reached by panning
        m_offset_ms = first;
        m_range_ms = (extent - first) * 1.04f;
        m_fit = false;
    }
    ImGui::InvisibleButton("##timeline_input", ImVec2(width, total_height),
        ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
    const bool hovered = ImGui::IsItemHovered();
    const auto& io = ImGui::GetIO();
    if (hovered) ImGui::SetKeyOwner(ImGuiKey_MouseWheelY, ImGui::GetItemID());
    const bool over_tracks = io.MousePos.x >= origin.x + labels;
    if (hovered && over_tracks && io.MouseWheel != 0.0f)
    {
        const float fraction = ImClamp((io.MousePos.x - origin.x - labels) / track_width, 0.0f, 1.0f);
        const float anchor = m_offset_ms + fraction * m_range_ms;
        m_range_ms = ImClamp(m_range_ms * powf(0.8f, io.MouseWheel), 0.01f, max(1000.0f, extent * 2.0f));
        m_offset_ms = max(earliest, anchor - fraction * m_range_ms);
        m_auto_fit = false;
    }
    if (ImGui::IsItemActive() && (ImGui::IsMouseDragging(ImGuiMouseButton_Right) || ImGui::IsMouseDragging(ImGuiMouseButton_Middle)))
    {
        m_offset_ms = max(earliest, m_offset_ms - io.MouseDelta.x * m_range_ms / track_width);
        m_auto_fit = false;
    }
    // Wheel over the track names scrolls vertically; wheel over events zooms around the cursor.
    if (hovered && !over_tracks && io.MouseWheel != 0.0f)
        ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseWheel * row * 3.0f);
    m_offset_ms = clamp(m_offset_ms, earliest, max(earliest, m_view.latest - 0.1f * m_range_ms));
    if (m_reveal_lane >= 0)
    {
        ImGui::SetScrollY(max(0.0f, lane_y[m_reveal_lane] - header));
        m_reveal_lane = -1;
    }
    draw->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + total_height), col_canvas);
    const float x_begin = origin.x + labels;
    const float x_end = origin.x + width;
    auto to_x = [&](float ms) { return x_begin + (ms - m_offset_ms) / m_range_ms * track_width; };

    int hovered_scope = -1;
    float hovered_width = FLT_MAX;
    int toggle_lane = -1;
    const ImVec2 clip_min(x_begin, origin.y + header), clip_max(x_end, origin.y + total_height);
    for (int lane : lanes)
    {
        if (!lane_y[lane]) continue;
        const float y = origin.y + lane_y[lane];
        const bool compact = m_collapsed[lane];
        const float lane_height = header + (compact ? 0 : row * (depths[lane] - min_depths[lane] + 1));
        const bool header_hovered = hovered && io.MousePos.y >= origin.y + ImGui::GetScrollY() + header &&
            ImGui::IsMouseHoveringRect({origin.x, y}, {x_begin, y + header});
        draw->AddRectFilled(ImVec2(origin.x, y), ImVec2(x_end, y + header), col_panel);
        draw->AddRectFilled(ImVec2(origin.x, y + header), ImVec2(x_begin, y + lane_height), col_panel);

        // a lit edge in the lane's hue ties the label column to the blocks drawn in that hue
        draw->AddRectFilled(ImVec2(origin.x, y), ImVec2(origin.x + 2.0f * dpi, y + lane_height), u32(lane_tint(lane)));

        const float chevron = ImGui::GetFontSize() * 0.42f;
        const ImVec4 label_tint = header_hovered ? ImGui::Style::color_text : ImGui::Style::lerp(ImGui::Style::color_text_muted, ImGui::Style::color_text, 0.6f);
        ImGui::EditorUi::draw_chevron(draw, ImVec2(origin.x + 10.0f * dpi + chevron * 0.5f, y + header * 0.5f), chevron, m_collapsed[lane] ? 0.0f : 1.0f, label_tint);
        draw->PushClipRect(ImVec2(origin.x, y), ImVec2(x_begin - 2.0f * dpi, y + lane_height), true);
        draw->AddText(ImVec2(origin.x + 16.0f * dpi + chevron, y + (header - ImGui::GetFontSize()) * 0.5f), u32(label_tint), labels < 137 * dpi ? lane_shorts[lane] : lane_names[lane]);

        draw->PopClipRect();
        if (header_hovered)
        {
            ImGui::SetTooltip("%s   %.2f ms covered\nClick to %s", lane_names[lane], capture.covered[lane], compact ? "expand" : "collapse");
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) toggle_lane = lane;
        }
        draw->PushClipRect({x_begin, y}, {x_end, y + lane_height}, true);
        for (int i = 0; i < static_cast<int>(m_view.scopes.size()); ++i)
        {
            const ViewScope& item = m_view.scopes[i];
            const Scope& scope = *item.scope;
            const float start = scope.start + item.offset, end = scope.end + item.offset;
            if (scope.lane != lane || end < m_offset_ms || start > m_offset_ms + m_range_ms) continue;
            const float x0 = max(x_begin, to_x(start)), x1 = min(x_end, max(x0 + 1.0f, to_x(end)));
            const bool own = item.frame_delta == 0;
            const bool matches = m_filter.PassFilter(scope.name.c_str());
            const bool selected = own && item.scope_index == m_selected_scope;
            const bool active = matches && own;
            const float top = y + 3 * dpi;
            const float bottom = y + header - 3 * dpi;
            const ImU32 tint = scope.wait ? u32(ImGui::EditorUi::alpha(ImGui::Style::color_warning, active ? 1.0f : 0.32f))
                : scope_color(scope.name, lane, !active);
            // The compact strip composites nested events, with the deepest scope on top.
            draw->AddRectFilled({x0, top}, {x1, bottom}, tint);
            if (scope.wait)
            {
                draw->PushClipRect({x0, top}, {x1, bottom}, true);
                for (float px = x0; px < x1 + header; px += 7 * dpi)
                    draw->AddLine({px, top}, {px - header, bottom}, IM_COL32(0, 0, 0, 62), 2 * dpi);
                draw->PopClipRect();
            }
            // Skip wrappers so their labels don't show through between child blocks.
            if (active && !scope.submission && (scope.wait || scope.self == scope.duration) && x1 - x0 > 32 * dpi)
            {
                const char* label = scope.wait ? "Wait" : scope.name.c_str();
                if (ImGui::CalcTextSize(label).x + 8 * dpi <= x1 - x0)
                    draw->AddText({x0 + 4*dpi, y + (header - ImGui::GetFontSize()) * 0.5f}, IM_COL32(14, 16, 20, 240), label);
            }
            const float y0 = y + header + (scope.depth - min_depths[lane]) * row + dpi;
            const ImVec2 p0(x0, y0), p1(x1, y0 + row - 2 * dpi);
            if (!compact)
            {
                draw->AddRectFilled(p0, p1, tint, 2.0f * dpi);
                if (selected) draw->AddRect(p0, p1, u32(ImGui::Style::color_accent_hi), 2.0f * dpi, 2.0f * dpi);
                if (x1 - x0 > 20 * dpi)
                {
                    draw->PushClipRect(p0, p1, true);
                    draw->AddText({x0 + 4*dpi, y0 + (row - 2*dpi - ImGui::GetFontSize()) * 0.5f},
                        active ? IM_COL32(14, 16, 20, 240) : col_muted, scope.name.c_str());
                    draw->PopClipRect();
                }
            }
            const bool strip = ImGui::IsMouseHoveringRect({x0, top}, {x1, bottom});
            if (hovered && matches && (strip || (!compact && ImGui::IsMouseHoveringRect(p0, p1))) && x1 - x0 <= hovered_width)
            {
                hovered_scope = i;
                hovered_width = x1 - x0;
            }
        }
        draw->PopClipRect();
    }
    if (toggle_lane != -1) m_collapsed[toggle_lane] = !m_collapsed[toggle_lane];

    int hovered_segment_state = -1;
    float hovered_segment_ms = 0;
    if (show_occupancy)
    {
        const float y = origin.y + header;
        draw->PushClipRect({origin.x, y}, {x_begin, y + header}, true);
        draw->AddText({origin.x + 8 * dpi, y + (header - ImGui::GetFontSize()) * 0.5f}, col_muted, "Gfx + compute");
        draw->PopClipRect();
        // sweep the breakpoints of both queues, every span between two of them has one state
        vector<float> cuts;
        for (const auto& interval : analysis.graphics)
        {
            cuts.push_back(interval.first);
            cuts.push_back(interval.second);
        }
        for (const auto& interval : analysis.compute)
        {
            cuts.push_back(interval.first);
            cuts.push_back(interval.second);
        }
        sort(cuts.begin(), cuts.end());
        cuts.erase(unique(cuts.begin(), cuts.end()), cuts.end());
        auto busy_at = [](const intervals& list, const float time)
        {
            auto it = upper_bound(list.begin(), list.end(), make_pair(time, FLT_MAX));
            return it != list.begin() && prev(it)->second > time;
        };
        const ImVec4 state_colors[4] = { ImGui::Style::color_text_muted, lane_tint(1), lane_tint(2), ImGui::Style::color_ok };
        const float y0 = y + 5.0f * dpi;
        const float y1 = y + header - 5.0f * dpi;
        draw->PushClipRect(ImVec2(x_begin, y), ImVec2(x_end, y + header), true);
        for (size_t i = 0; i + 1 < cuts.size(); ++i)
        {
            const float start = max(cuts[i], capture.gpu_first);
            const float end   = min(cuts[i + 1], capture.gpu_last);
            if (end <= start) continue;
            if (end < m_offset_ms || start > m_offset_ms + m_range_ms) continue;
            const float middle = (start + end) * 0.5f;
            const int state = (busy_at(analysis.graphics, middle) ? 1 : 0) | (busy_at(analysis.compute, middle) ? 2 : 0);
            const float x0 = max(x_begin, to_x(start));
            const float x1 = min(x_end, max(x0 + 1.0f, to_x(end)));
            draw->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), u32(ImGui::EditorUi::alpha(state_colors[state], state == 0 ? 0.55f : 0.85f)));
            if (hovered && ImGui::IsMouseHoveringRect(ImVec2(x0, y0), ImVec2(x1, y1)))
            {
                hovered_segment_state = state;
                hovered_segment_ms = end - start;
            }
        }
        draw->PopClipRect();
    }

    draw->PushClipRect(clip_min, clip_max, true);
    if (m_highlight_end > m_highlight_start)
    {
        float a = to_x(m_highlight_start), b = to_x(m_highlight_end);
        draw->AddRectFilled({a, clip_min.y}, {b, clip_max.y}, u32(ImGui::EditorUi::alpha(ImGui::Style::color_warning, 0.12f)));
        for (float x : {a,b}) draw->AddLine({x,clip_min.y}, {x,clip_max.y}, u32(ImGui::Style::color_warning));
    }
    for (const auto& edge : analysis.edges)
    {
        if (!lane_y[edge.producer_lane] || !lane_y[edge.consumer_lane]) continue;
        const bool focused = m_selected_scope >= 0 && (capture.scopes[m_selected_scope].id == edge.consumer_id ||
            (edge.producer_frame == capture.revision && capture.scopes[m_selected_scope].id == edge.producer_id));
        const float a = to_x(edge.signal_ms), b = to_x(edge.start_ms);
        if (max(a,b) < x_begin || min(a,b) > x_end) continue;
        const float dir = lane_y[edge.producer_lane] < lane_y[edge.consumer_lane] ? 1.0f : -1.0f;
        const float y0 = origin.y + lane_y[edge.producer_lane] + header * (0.5f + dir * 0.36f);
        const float y1 = origin.y + lane_y[edge.consumer_lane] + header * (0.5f - dir * 0.36f);
        const ImU32 color = u32(ImGui::EditorUi::alpha(focused ? ImGui::Style::color_warning : ImGui::Style::color_text, focused ? 1.0f : 0.65f));
        draw->AddLine({a, y0}, {b, y1 - dir * 4*dpi}, color, (focused ? 2.5f : 1.25f) * dpi);
        draw->AddTriangleFilled({b,y1}, {b-3*dpi, y1-dir*5*dpi}, {b+3*dpi, y1-dir*5*dpi}, color);
    }
    draw->PopClipRect();
    // Grid is drawn after lane backgrounds, so it remains visible between nested events.
    const float target = m_range_ms / max(1.0f, track_width / (95.0f * dpi));
    const float magnitude = powf(10.0f, floorf(log10f(max(target, 0.0001f))));
    const float normalized = target / magnitude;
    const float step = (normalized <= 1.0f ? 1.0f : normalized <= 2.0f ? 2.0f : normalized <= 5.0f ? 5.0f : 10.0f) * magnitude;
    draw->PushClipRect(ImVec2(x_begin, origin.y), ImVec2(x_end, origin.y + total_height), true);
    // Bound the iteration count even at the smallest zoom step and very large offsets.
    const float tick0 = ceilf(m_offset_ms / step) * step;
    const int ticks = min(1000, static_cast<int>(ceilf(m_range_ms / step)) + 1);
    for (int k = 0; k < ticks; ++k)
    {
        const float tick = tick0 + k * step;
        const float x = to_x(tick);
        draw->AddLine(ImVec2(x, origin.y + header), ImVec2(x, origin.y + total_height), u32(ImGui::EditorUi::alpha(ImGui::Style::color_text, 0.05f)));
    }

    const float budget_x = to_x(budget);
    const string budget_label = editor_ui::format::milliseconds(budget);
    if (budget_x > x_begin && budget_x < x_end)
    {
        draw->AddLine(ImVec2(budget_x, origin.y + header), ImVec2(budget_x, origin.y + total_height), u32(ImGui::EditorUi::alpha(ImGui::Style::color_warning, 0.35f)), 1.0f);
    }

    // each frame starts where its cpu work starts, the gpu work of earlier frames is still running past these lines
    for (const auto& [delta, offset] : m_view.frame_starts)
    {
        const float x = to_x(offset);
        const ImVec4 tint = delta == 0 ? ImGui::Style::color_accent_hi : ImGui::Style::color_text_muted;
        draw->AddLine(ImVec2(x, origin.y + header), ImVec2(x, origin.y + total_height), u32(ImGui::EditorUi::alpha(tint, delta == 0 ? 0.55f : 0.30f)), 1.5f * dpi);
    }

    // Sticky ruler stays visible when scrolling tall CPU stacks.
    const float ruler_y = origin.y + ImGui::GetScrollY();
    draw->AddRectFilled(ImVec2(x_begin, ruler_y), ImVec2(x_end, ruler_y + header), col_panel);
    const float frame_x = to_x(0);
    const float frame_end = frame_x + ImGui::CalcTextSize(("frame " + to_string(capture.revision)).c_str()).x + 12 * dpi;
    const float budget_label_end = budget_x + 4.0f * dpi + ImGui::CalcTextSize(budget_label.c_str()).x;
    const bool budget_visible = budget_x > x_begin && budget_label_end < x_end && budget_x > frame_end;
    // Reserve each label before drawing it. A nearby frame marker must never erase half a tick.
    intervals occupied;
    if (budget_visible) occupied.emplace_back(budget_x, budget_label_end);
    if (frame_x >= x_begin) occupied.emplace_back(frame_x, frame_end);
    auto reserve_label = [&](float x, float end)
    {
        if (x < x_begin || end > x_end) return false;
        for (auto [left, right] : occupied)
            if (end + 4*dpi > left && x < right + 4*dpi) return false;
        occupied.emplace_back(x, end);
        return true;
    };
    for (int k = 0; k < ticks; ++k)
    {
        const float tick = tick0 + k * step;
        // every tick shares the precision of the step so the ruler reads 0, 5, 10 and not 0, 5.00, 10.0
        char label[32];
        snprintf(label, sizeof(label), step >= 1.0f ? "%.0f ms" : (step >= 0.1f ? "%.1f ms" : (step >= 0.01f ? "%.2f ms" : "%.3f ms")), tick);
        const float x       = to_x(tick);
        const float label_w = ImGui::CalcTextSize(label).x + 4.0f * dpi;
        draw->AddLine(ImVec2(x, ruler_y + header - 5.0f * dpi), ImVec2(x, ruler_y + header), col_grid);

        if (!reserve_label(x, x + label_w)) continue;
        draw->AddText(ImVec2(x + 4.0f * dpi, ruler_y + (header - ImGui::GetFontSize()) * 0.5f), col_muted, label);
    }
    if (budget_visible)
    {
        draw->AddText(ImVec2(budget_x + 4.0f * dpi, ruler_y + (header - ImGui::GetFontSize()) * 0.5f), u32(ImGui::Style::color_warning), budget_label.c_str());
    }
    for (const auto& [delta, offset] : m_view.frame_starts)
    {
        char label[32];
        if (delta == 0) snprintf(label, sizeof(label), "frame %llu", static_cast<unsigned long long>(capture.revision));
        else snprintf(label, sizeof(label), "%+d", delta);
        const float x = to_x(offset);
        const ImVec2 size = ImGui::CalcTextSize(label);
        const float end = x + size.x + 8.0f * dpi;
        if (x < x_begin || end > x_end || (delta && !reserve_label(x, end))) continue;
        const ImVec4 tint = delta == 0 ? ImGui::Style::color_accent_hi : ImGui::Style::color_text;
        draw->AddRectFilled(ImVec2(x, ruler_y + 2.0f * dpi), ImVec2(x + size.x + 8.0f * dpi, ruler_y + header - 2.0f * dpi), u32(ImGui::EditorUi::alpha(ImGui::Style::color_canvas_deep, 0.9f)), 3.0f * dpi);
        draw->AddText(ImVec2(x + 4.0f * dpi, ruler_y + (header - size.y) * 0.5f), u32(tint), label);
    }
    draw->PopClipRect();
    draw->AddRectFilled(ImVec2(origin.x, ruler_y), ImVec2(x_begin, ruler_y + header), col_panel);
    ImGui::EditorUi::draw_micro_label(draw, ImVec2(origin.x + 10.0f * dpi, ruler_y), header, "Tracks", ImGui::Style::color_text_faint);
    draw->AddLine(ImVec2(origin.x, ruler_y + header), ImVec2(x_end, ruler_y + header), col_grid);
    if (hovered_scope >= 0 && io.MousePos.y >= ruler_y + header)
    {
        const ViewScope item = m_view.scopes[hovered_scope];
        const Scope& scope = *item.scope;
        ImGui::BeginTooltip();
        ImGui::TextUnformatted(scope.name.c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::Style::color_text_muted);
        if (item.frame_delta == 0) ImGui::Text("%s", lane_names[scope.lane]);
        else ImGui::Text("%s, frame %+d", lane_names[scope.lane], item.frame_delta);
        ImGui::PopStyleColor();
        ImGui::Text("Submitted frame %llu%s", static_cast<unsigned long long>(scope.origin_frame), scope.wait ? "   Wait" : "");
        ImGui::Text("%s, self %s", editor_ui::format::milliseconds(scope.duration).c_str(), editor_ui::format::milliseconds(scope.self).c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::Style::color_text_faint);
        ImGui::TextUnformatted(item.frame_delta == 0 ? "Click to select, double click to zoom to it" : "Click to switch to that frame");
        ImGui::PopStyleColor();
        ImGui::EndTooltip();
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            // the view keeps its place on screen, only the clock it is measured against moves to the other frame
            if (item.frame_delta != 0)
            {
                SelectCapture(item.capture_index);
                m_serial = m_history[item.capture_index].serial;
                m_offset_ms -= item.offset;
                m_auto_fit = m_fit = false;
                m_highlight_start = m_highlight_end = 0;
            }
            Trace::SetPaused(true);
            m_selected_scope = item.scope_index;
            m_inspect_narrow = true;
            m_panel = Panel::Scopes;
        }
        if (!item.frame_delta && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
            Focus(scope.lane, item.scope_index, scope.start, scope.end);
    }
    else if (hovered_segment_state >= 0 && io.MousePos.y >= ruler_y + header)
    {
        const char* states[4] = { "No recorded graphics or compute work", "Graphics coverage", "Compute coverage", "Graphics and compute overlap" };
        ImGui::BeginTooltip();
        ImGui::TextUnformatted(states[hovered_segment_state]);
        ImGui::TextColored(ImGui::Style::color_text_muted, "%s", editor_ui::format::milliseconds(hovered_segment_ms).c_str());
        ImGui::EndTooltip();
    }
    if (!m_show_cpu && !m_show_gpu)
        draw->AddText(ImVec2(x_begin + 8.0f * dpi, ruler_y + header + 8.0f * dpi), col_muted, "CPU and GPU are both hidden, turn one on in the toolbar.");
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

void Profiler::DrawDetails(const Capture& capture, float height)
{
    const float dpi = spartan::Window::GetDpiScale();
    ImGui::BeginChild("##scope_details", ImVec2(0, height));
    const bool wide = ImGui::GetContentRegionAvail().x >= 760.0f * dpi;
    const float table_width = wide ? ImGui::GetContentRegionAvail().x * 0.66f : 0.0f;
    if (!wide)
    {
        if (editor_ui::toolbar::pill("Scopes", !m_inspect_narrow)) m_inspect_narrow = false;
        ImGui::SameLine(0, ImGui::EditorUi::scaled(4.0f));
        if (editor_ui::toolbar::pill("Selection", m_inspect_narrow)) m_inspect_narrow = true;
    }
    const bool show_list = wide || !m_inspect_narrow;
    const bool show_inspector = wide || m_inspect_narrow;
    if (show_list)
    {
        ImGui::BeginChild("##scope_list", ImVec2(table_width, 0.0f));
        vector<int> order;
        for (int i = 0; i < static_cast<int>(capture.scopes.size()); ++i)
        {
            const auto& scope = capture.scopes[i];
            if ((Trace::IsCpu(scope.lane) ? m_show_cpu : m_show_gpu) && m_filter.PassFilter(scope.name.c_str())) order.push_back(i);
        }

        // the widest scope scales every bar, so the top of a duration sort is always a full bar
        float longest = 0.0f;
        for (const int index : order)
        {
            longest = max(longest, capture.scopes[index].duration);
        }

        ImGui::EditorUi::push_table_style();
        if (ImGui::BeginTable("##scope_table", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_BordersOuterH, ImVec2(0, 0)))
        {
            ImGui::TableSetupColumn("Scope", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Track", ImGuiTableColumnFlags_WidthFixed, 95.0f * dpi);
            ImGui::TableSetupColumn("Duration", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_PreferSortDescending, 130.0f * dpi);
            ImGui::TableSetupColumn("Start", ImGuiTableColumnFlags_WidthFixed, 80.0f * dpi);
            ImGui::TableSetupColumn("Self", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, 80.0f * dpi);
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            const auto* specs = ImGui::TableGetSortSpecs();
            const int column = specs && specs->SpecsCount ? specs->Specs[0].ColumnIndex : 2;
            const bool ascending = specs && specs->SpecsCount && specs->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
            stable_sort(order.begin(), order.end(), [&](int a, int b)
            {
                const auto& left = capture.scopes[ascending ? a : b];
                const auto& right = capture.scopes[ascending ? b : a];
                if (column == 0) return left.name < right.name;
                if (column == 1) return left.lane < right.lane;
                if (column == 4) return left.self < right.self;
                return column == 3 ? left.start < right.start : left.duration < right.duration;
            });
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(order.size()));
            while (clipper.Step())
            for (int row_index = clipper.DisplayStart; row_index < clipper.DisplayEnd; ++row_index)
            {
                const int index = order[row_index];
                const auto& scope = capture.scopes[index];
                ImGui::PushID(index);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                if (ImGui::Selectable(scope.name.c_str(), m_selected_scope == index, ImGuiSelectableFlags_SpanAllColumns))
                {
                    m_selected_scope = index;
                    m_inspect_narrow = true;
                    Trace::SetPaused(true);
                    m_highlight_start = scope.start;
                    m_highlight_end = scope.end;
                }
                ImGui::TableSetColumnIndex(1);
                {
                    const ImVec2 pos = ImGui::GetCursorScreenPos();
                    const float radius = 3.0f * dpi;
                    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(pos.x + radius + 1.0f, pos.y + ImGui::GetTextLineHeight() * 0.5f), radius, u32(lane_tint(scope.lane)));
                    ImGui::SetCursorScreenPos(ImVec2(pos.x + radius * 2.0f + 6.0f * dpi, pos.y));
                    ImGui::TextColored(ImGui::Style::color_text_muted, "%s", lane_shorts[scope.lane]);
                }
                ImGui::TableSetColumnIndex(2);
                editor_ui::cell_bar(editor_ui::format::milliseconds(scope.duration).c_str(), longest > 0.0f ? scope.duration / longest : 0.0f, lane_tint(scope.lane));
                ImGui::TableSetColumnIndex(3);
                editor_ui::text_right(editor_ui::format::milliseconds(scope.start).c_str(), ImGui::Style::color_text_muted);
                ImGui::TableSetColumnIndex(4);
                editor_ui::text_right(editor_ui::format::milliseconds(scope.self).c_str(), ImGui::Style::color_text_muted);
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::EditorUi::pop_table_style();
        ImGui::EndChild();
    }
    if (wide) ImGui::SameLine(0, ImGui::EditorUi::scaled(12.0f));
    if (show_inspector)
    {
        ImGui::BeginChild("##scope_inspector", ImVec2(0, 0));
        ImGui::EditorUi::section_rule("Selection");
        if (m_selected_scope >= 0 && m_selected_scope < static_cast<int>(capture.scopes.size()))
        {
            const auto& scope = capture.scopes[m_selected_scope];
            ImGui::PushFont(Editor::font_bold, 0.0f);
            ImGui::TextWrapped("%s", scope.name.c_str());
            ImGui::PopFont();
            ImGui::TextColored(lane_tint(scope.lane), "%s   #%llu", lane_names[scope.lane], static_cast<unsigned long long>(scope.origin_frame));
            ImGui::Dummy(ImVec2(0, ImGui::EditorUi::scaled(4.0f)));

            // share of the frame is the number that decides whether a scope is worth optimizing, so it leads
            const float share = capture.wall > 0.0f ? scope.duration / capture.wall : 0.0f;
            char share_text[48];
            snprintf(share_text, sizeof(share_text), "%.1f%% of the frame", share * 100.0f);
            editor_ui::stat_strip("##scope_stats", {
                { editor_ui::format::milliseconds(scope.duration), "Duration", lane_tint(scope.lane) },
                { editor_ui::format::milliseconds(scope.self), "Self" },
                { editor_ui::format::milliseconds(scope.start), "Starts at" }
            });
            ImGui::SetItemTooltip("Self is the time not covered by measured child scopes, it includes uninstrumented work and waits.");
            editor_ui::property_meter("Frame share", share, share_text);

            ImGui::Dummy(ImVec2(0, ImGui::EditorUi::scaled(2.0f)));
            if (editor_ui::primary_button("Zoom to scope"))
            {
                Focus(scope.lane, m_selected_scope, scope.start, scope.end);
            }
            ImGui::SameLine(0, ImGui::EditorUi::scaled(4.0f));
            if (editor_ui::toolbar::ghost_button("Copy name")) ImGui::SetClipboardText(scope.name.c_str());
        }
        else
        {
            editor_ui::layout::caption("Click a block in the timeline or a row in the table to see how long it took and how it overlaps other work.");
            ImGui::Dummy(ImVec2(0, ImGui::EditorUi::scaled(6.0f)));
            const char* hints[][2] =
            {
                { "Wheel",                 "zoom at the cursor" },
                { "Right or middle drag",  "pan" },
                { "Wheel over track names", "scroll" },
                { "Double click a block",  "zoom to it" }
            };
            for (const auto& hint : hints)
            {
                ImGui::TextColored(ImGui::Style::color_text, "%s", hint[0]);
                ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.5f);
                ImGui::TextColored(ImGui::Style::color_text_muted, "%s", hint[1]);
            }
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();
}

void Profiler::DrawFindings(const Capture& capture, float height)
{
    const auto& analysis = Trace::Analyze(m_selected_capture);
    ImGui::BeginChild("##findings", ImVec2(0, height));
    if (analysis.findings.empty())
        editor_ui::layout::caption("No large waits, gaps or unusual pass costs found in the available timings.");
    for (size_t i = 0; i < analysis.findings.size(); ++i)
    {
        const auto& f = analysis.findings[i];
        if (f.kind == "gpu_contention")
        {
            ImGui::TextColored(ImGui::Style::color_warning, "%s", f.title.c_str());
            ImGui::TextWrapped("%s", f.detail.c_str());
            if (i + 1 < analysis.findings.size()) ImGui::Separator();
            continue;
        }
        ImGui::PushID(static_cast<int>(i));
        const bool active = m_highlight_end > m_highlight_start && m_highlight_start == f.start && m_highlight_end == f.end;
        char text[512];
        const char* category = f.kind == "pass_regression" ? "Regression" : f.kind == "gpu_pass" ? "GPU cost" :
            f.kind == "queue_dependency" ? "Possible wait" : lane_shorts[f.lane];
        snprintf(text, sizeof(text), "%s    %.2f ms    %s", category, f.duration, f.title.c_str());
        if (ImGui::Selectable(text, active))
        {
            int scope_index = -1;
            for (size_t j = 0; j < capture.scopes.size(); ++j)
                if (capture.scopes[j].id == f.scope_id) scope_index = static_cast<int>(j);
            Focus(f.lane, scope_index, f.start, f.end);
        }
        ImGui::SetItemTooltip("%s   %.3f to %.3f ms. Click to inspect this interval.", lane_names[f.lane], f.start, f.end);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::Style::color_text_muted);
        if (f.samples > 1)
            ImGui::TextWrapped("%u of %u comparable captures. %s", f.occurrences, f.samples, f.detail.c_str());
        else
            ImGui::TextWrapped("%s", f.detail.c_str());
        ImGui::PopStyleColor();
        if (i + 1 < analysis.findings.size()) ImGui::Separator();
        ImGui::PopID();
    }
    if (!analysis.edges.empty() && ImGui::CollapsingHeader("Queue dependencies"))
    {
        for (size_t i = 0; i < analysis.edges.size(); ++i)
        {
            const auto& edge = analysis.edges[i];
            char label[256];
            snprintf(label, sizeof(label), "%s #%llu  %.3f ms   ->   %s #%llu  %.3f ms###edge%zu", lane_shorts[edge.producer_lane],
                static_cast<unsigned long long>(edge.producer_frame), edge.signal_ms, lane_shorts[edge.consumer_lane],
                static_cast<unsigned long long>(edge.consumer_frame), edge.start_ms, i);
            if (ImGui::Selectable(label))
            {
                m_show_gpu = true;
                Focus(edge.producer_lane, -1, min(edge.signal_ms, edge.start_ms) - 0.1f, max(edge.signal_ms, edge.start_ms) + 0.1f);
            }
            ImGui::SetItemTooltip("End of producer and start of consumer, relative to the selected frame. The arrow marks an explicit synchronization dependency.");
        }
    }
    ImGui::EndChild();
}

void Profiler::DrawToolbar()
{
    using namespace editor_ui;
    const float gap = ImGui::EditorUi::scaled(4.0f);
    const bool live = !Trace::IsPaused();
    if (toolbar::pill(live ? "Live" : "Paused", live, live ? ImGui::Style::color_ok : ImGui::Style::color_warning,
        "Pause or resume the shared editor and MCP history", true, live))
    {
        Trace::SetPaused(live);
        m_selected_capture = Trace::Selected();
        m_selected_scope = -1;
        m_highlight_start = m_highlight_end = 0;
        m_fit = true;
    }
    const bool keys = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput &&
        !ImGui::IsAnyItemActive() && Trace::IsPaused();
    auto step = [&](int delta, const char* label, const char* tip, ImGuiKey key)
    {
        const int target = m_selected_capture + delta;
        const bool valid = target >= 0 && target < static_cast<int>(m_history.size());
        ImGui::SameLine(0, gap);
        ImGui::BeginDisabled(!valid);
        if (toolbar::ghost_button(label, tip) || (valid && keys && ImGui::IsKeyPressed(key))) SelectCapture(target);
        ImGui::EndDisabled();
    };
    step(-1, "<", "Previous capture (left arrow)", ImGuiKey_LeftArrow);
    step(1, ">", "Next capture (right arrow)", ImGuiKey_RightArrow);
    ImGui::SameLine(0, gap);
    const bool pinned = Trace::Baseline() != nullptr;
    ImGui::BeginDisabled(m_selected_capture < 0);
    if (toolbar::pill(pinned ? "Unpin" : "Pin", pinned, ImGui::Style::color_accent_1, "Compare all passes against this frame"))
    {
        Trace::Pin(pinned ? -1 : m_selected_capture);
        if (!pinned) m_panel = Panel::Passes;
    }
    ImGui::EndDisabled();
    toolbar::divider();
    if (toolbar::pill("CPU", m_show_cpu, lane_tint(Trace::Main), "Main and render threads")) m_show_cpu = !m_show_cpu;
    ImGui::SameLine(0, gap);
    if (toolbar::pill("GPU", m_show_gpu, lane_tint(Trace::Graphics), "GPU queue tracks")) m_show_gpu = !m_show_gpu;
    ImGui::SameLine(0, gap);
    if (toolbar::ghost_button("Fit", "Fit the selected frame"))
    {
        m_auto_fit = m_fit = true;
        m_highlight_start = m_highlight_end = 0;
    }
    ImGui::SameLine(0, gap);
    const bool recording = spartan::Profiler::IsRecording();
    const bool stopping = spartan::Profiler::IsRecordingStopping();
    const bool spike = Trace::SpikeMs() > 0;
    if (toolbar::pill(recording ? "Recording" : spike ? "Trigger on" : "Capture", recording || spike,
        recording ? ImGui::Style::color_error : ImGui::Style::color_warning, "Sampling, hitch trigger and CSV recording"))
        ImGui::OpenPopup("capture_options");
    if (ImGui::BeginPopup("capture_options"))
    {
        bool continuous = spartan::Profiler::IsContinuous();
        if (ImGui::Checkbox("Every frame", &continuous)) spartan::Profiler::SetContinuous(continuous);
        if (Trace::RemoteContinuous()) ImGui::TextUnformatted("MCP sampling is active");
        if (!continuous && !Trace::RemoteContinuous())
        {
            float interval = spartan::Profiler::GetUpdateInterval();
            if (ImGui::SliderFloat("Interval", &interval, 0.05f, 2.0f, "%.2f s")) spartan::Profiler::SetUpdateInterval(interval);
        }
        bool enabled = spike;
        if (ImGui::Checkbox("Pause on spike", &enabled))
            Trace::SetSpikeMs(enabled ? 33.33f : 0.0f);
        if (enabled)
        {
            float value = Trace::SpikeMs();
            if (ImGui::DragFloat("Threshold", &value, 0.1f, 0.1f, 5000.0f, "%.2f ms", ImGuiSliderFlags_AlwaysClamp))
                Trace::SetSpikeMs(value);
            ImGui::TextDisabled("Stops after the following sample. Use Every frame for hitches.");
        }
        ImGui::Separator();
        char record_label[64];
        if (stopping)
        {
            snprintf(record_label, sizeof(record_label), "Saving CSV###record");
        }
        else if (recording)
        {
            snprintf(record_label, sizeof(record_label), "Recording %llu###record", static_cast<unsigned long long>(spartan::Profiler::GetRecordedFrameCount()));
        }
        else
        {
            snprintf(record_label, sizeof(record_label), "Record CSV###record");
        }
        ImGui::BeginDisabled(stopping);
        if (toolbar::pill(record_label, recording, ImGui::Style::color_error, "Writes every frame to a CSV, independent of pausing the view", true, recording))
        {
            if (recording) spartan::Profiler::StopRecording();
            else spartan::Profiler::StartRecording();
        }
        ImGui::EndDisabled();

        if (toolbar::ghost_button("Clear history", "Forget the current samples and pinned comparison", ImGui::Style::color_error))
        {
            Trace::Clear();
            m_selected_capture = m_selected_scope = -1;
            m_fit = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine(0, gap);
    const float width = ImGui::GetContentRegionAvail().x;
    if (width < 115.0f * spartan::Window::GetDpiScale()) ImGui::NewLine();
    if (toolbar::search("##scope_filter", "Find scopes", m_filter, max(80.0f, ImGui::GetContentRegionAvail().x)) &&
        m_filter.IsActive() && m_panel != Panel::Passes) m_panel = Panel::Scopes;
}

void Profiler::OnTickVisible()
{
    const float dpi = spartan::Window::GetDpiScale();
    m_selected_capture = Trace::Selected();
    DrawToolbar();

    const auto& error = spartan::Profiler::GetRecordingError();
    const auto& path = spartan::Profiler::GetRecordingFilePath();
    if (!error.empty())
    {
        editor_ui::layout::note(("CSV could not be written: " + error).c_str(), ImGui::Style::color_error);
    }
    else if (!path.empty() && !spartan::Profiler::IsRecording() && !spartan::Profiler::IsRecordingStopping())
    {
        editor_ui::layout::note(("CSV saved to " + path).c_str(), ImGui::Style::color_ok);
        ImGui::SameLine();
        if (editor_ui::toolbar::ghost_button("Copy path")) ImGui::SetClipboardText(path.c_str());
    }
    ImGui::Dummy(ImVec2(0, ImGui::EditorUi::scaled(2.0f)));

    if (m_selected_capture < 0 || m_history.empty())
    {
        DrawHistory();
        editor_ui::empty_state(Trace::IsPaused() ? "History is empty" : "Waiting for the first sample", Trace::IsPaused() ? "Resume live sampling to capture frame timings." : "A frame is timed as soon as the renderer finishes one.");
        return;
    }

    DrawHistory();
    const auto& capture = m_history[m_selected_capture];
    if (capture.serial != m_serial)
    {
        m_serial = capture.serial;
        m_selected_scope = -1;
        m_highlight_start = m_highlight_end = 0;
        m_reveal_lane = -1;
        if (Trace::IsPaused()) m_fit = true;
    }
    BuildView(m_selected_capture);
    const auto& meta = capture.meta;
    auto ms = [](float value) { return editor_ui::format::milliseconds(value); };
    char frame[48];
    snprintf(frame, sizeof(frame), "Frame %llu", static_cast<unsigned long long>(capture.revision));
    vector<editor_ui::Stat> stats = {
        {ms(capture.wall), frame, budget_tint(capture.wall, meta.budget_ms)},
        {ms(capture.main_active), "Main", lane_tint(Trace::Main)},
        {capture.covered[Trace::Render] > 0 ? ms(capture.render_active) : "n/a", "Render", lane_tint(Trace::Render)},
        {capture.Reliable() ? ms(capture.gpu_covered) : "n/a", "GPU covered", lane_tint(Trace::Graphics)}
    };
    if (ImGui::GetContentRegionAvail().x > 705 * dpi)
    {
        stats.push_back({ms(capture.main_wait), "Main wait"});
        stats.push_back({ms(capture.render_wait), "Render wait"});
        stats.push_back({ms(capture.pacing), "Pacing"});
    }
    editor_ui::stat_strip("##frame_stats", stats);
    ImGui::SetItemTooltip("Main and Render exclude measured waits. GPU covered is the union of timed GPU scopes, including submissions.\n"
        "Time runs from the start of Main. Render can still be working on the previous frame. Stripes mark waits.");
    const float line = ImGui::GetFrameHeightWithSpacing();
    const float footer = ImGui::GetTextLineHeightWithSpacing() + 5*dpi;
    const float available = max(185*dpi, ImGui::GetContentRegionAvail().y - footer - line - 12*dpi - 3*ImGui::GetStyle().ItemSpacing.y);
    const float details = clamp(available * m_details_fraction, 75*dpi, available - 110*dpi);
    DrawTimeline(capture, available - details);
    ImGui::InvisibleButton("##splitter", {ImGui::GetContentRegionAvail().x, 6*dpi});
    if (ImGui::IsItemHovered() || ImGui::IsItemActive()) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    if (ImGui::IsItemActive()) m_details_fraction = clamp(m_details_fraction - ImGui::GetIO().MouseDelta.y / available, 0.12f, 0.85f);
    const auto pos = ImGui::GetItemRectMin();
    ImGui::GetWindowDrawList()->AddLine({pos.x,pos.y+3*dpi}, {ImGui::GetItemRectMax().x,pos.y+3*dpi},
        u32(ImGui::IsItemHovered() ? ImGui::Style::color_accent_1 : ImGui::Style::color_border));
    // Clicking a neighbouring scope changes both indices. Read the new capture before using its scope ID.
    const Capture& current = m_history[m_selected_capture];
    const auto& info = Trace::Analyze(m_selected_capture);
    auto tab = [&](const char* name, Panel panel)
    {
        if (editor_ui::toolbar::pill(name, m_panel == panel)) m_panel = panel;
    };
    char label[40];
    snprintf(label, sizeof(label), "Findings (%zu)###findings", info.findings.size());
    tab(label, Panel::Findings);
    ImGui::SameLine();
    tab("Passes", Panel::Passes);
    ImGui::SameLine();
    tab("Scopes", Panel::Scopes);
    ImGui::SameLine();
    tab("Counters", Panel::Counters);
    if (m_panel == Panel::Findings) DrawFindings(current, details);
    if (m_panel == Panel::Scopes) DrawDetails(current, details);
    if (m_panel == Panel::Passes)
    {
        const int i = profiler_passes(current, info, m_filter, m_show_cpu, m_show_gpu, details);
        if (i >= 0)
        {
            const auto& s = current.scopes[i];
            Focus(s.lane, i, s.start, s.end);
        }
    }
    if (m_panel == Panel::Counters)
    {
        ImGui::BeginChild("##counters", {0, details});
        const auto& rhi = current.rhi;
        vector<editor_ui::Stat> rhi_stats = {
            { editor_ui::format::grouped(rhi.draws), "Draw calls" },
            { editor_ui::format::grouped(rhi.dispatches), "Dispatches" },
            { editor_ui::format::grouped(rhi.pipeline_count), "Cached pipelines" }
        };
        if (spartan::Profiler::TracksBarriersAndPipelineBinds())
        {
            rhi_stats.push_back({ editor_ui::format::grouped(rhi.pipeline_binds), "Pipeline binds" });
            rhi_stats.push_back({ editor_ui::format::grouped(rhi.barrier_batches), "Barrier batches" });
            rhi_stats.push_back({ editor_ui::format::grouped(rhi.layout_transitions), "Layout changes" });
        }
        if (ImGui::GetContentRegionAvail().x < 780 * dpi && rhi_stats.size() > 3)
        {
            editor_ui::stat_strip("##rhi_extra", vector<editor_ui::Stat>(rhi_stats.begin() + 3, rhi_stats.end()));
            rhi_stats.erase(rhi_stats.begin() + 3, rhi_stats.end());
        }
        editor_ui::stat_strip("##rhi_stats", rhi_stats);
        ImGui::SetItemTooltip("Draw calls include mesh draws and count each indirect batch once. Dispatches count direct and indirect compute commands. "
            "Cached pipelines is the size of the pipeline cache. A barrier batch can contain multiple texture layout changes.");
            const auto& context = current.meta;
        ImGui::TextWrapped("Graphics %s    Compute %s    GPU span %s    Pacing %s",
            ms(current.covered[Trace::Graphics]).c_str(), ms(current.covered[Trace::Compute]).c_str(),
            current.Reliable() ? ms(current.gpu).c_str() : "n/a", ms(current.pacing).c_str());
        ImGui::TextWrapped("Queue overlap %s    Frame overlap %s    Graphics / compute gaps %s",
            info.overlap_valid ? ms(info.queue_overlap).c_str() : "n/a", info.overlap_valid ? ms(info.frame_overlap).c_str() : "n/a",
            info.overlap_valid ? ms(info.gap).c_str() : "n/a");
        ImGui::TextWrapped("Main wait %s    Render wait %s    %u x %u    %.0f rendered FPS    %.0f generated FPS",
            ms(current.main_wait).c_str(), ms(current.render_wait).c_str(), context.width, context.height, context.fps_rendered, context.fps_generated);
        ImGui::TextWrapped("Process RAM %.0f MB    VRAM %.0f / %.0f MB    Input latency %s    Frame generation %s",
            context.ram_used_mb, context.vram_used_mb, context.vram_budget_mb,
            context.latency_valid ? ms(context.latency_ms).c_str() : "n/a", ms(context.fg_latency_ms).c_str());
        ImGui::EndChild();
    }
    DrawFooter(current);
}

void Profiler::DrawFooter(const Capture& capture)
{
    const auto& analysis = Trace::Analyze(m_selected_capture);
    char status[256];
    if (capture.incomplete || capture.invalid_gpu || capture.rhi.timestamps_dropped)
        snprintf(status, sizeof(status), "Partial capture   %u incomplete   %u invalid GPU scopes   %u timestamps dropped",
            capture.incomplete, capture.invalid_gpu, capture.rhi.timestamps_dropped);
    else if (!capture.has_gpu)
        snprintf(status, sizeof(status), "No GPU timings available");
    else if (!capture.calibrated)
        snprintf(status, sizeof(status), "GPU clocks unaligned   Queue positions are local only");
    else if (!analysis.overlap_valid)
        snprintf(status, sizeof(status), "Overlap needs valid adjacent captures   Enable Every frame");
    else
        snprintf(status, sizeof(status), "Gfx + compute %.2f ms   Frame overlap %.2f ms   Uncovered %.2f ms",
            analysis.queue_overlap, analysis.frame_overlap, analysis.gap);
    ImGui::TextColored(analysis.overlap_valid ? ImGui::Style::color_text_muted : ImGui::Style::color_warning, "%s", status);
    if (ImGui::IsItemHovered())
    {
        ImGui::BeginTooltip();
        ImGui::Text("%zu captures retained. Calibration diagnostic %.3f ms.", m_history.size(), capture.calibration_deviation_ms);
        ImGui::TextUnformatted("Uncovered intervals have no graphics or compute markers. Copy or unmeasured work may still run.");
        ImGui::TextUnformatted("Arrows show dependencies. Click a track label to expand it. Scroll to zoom and drag with the right button to pan.");
        ImGui::EndTooltip();
    }
}
