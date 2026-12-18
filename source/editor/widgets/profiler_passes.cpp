/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "profiler_passes.h"
#include "../imgui/imgui_editor_ui.h"
#include "../imgui/imgui_properties.h"

namespace profiler_pass_ui
{
    using Trace = spartan::ProfilerTrace;
    using Pass = Trace::Pass;
    using editor_ui::format::milliseconds;

    enum Column { Name, Track, Calls, Total, Self, Pinned, Change, Median, P95, Worst, Samples, Count };

    static std::string signed_time(float delta)
    {
        const char* sign = std::abs(delta) < 0.0005f ? "" : delta > 0 ? "+" : "-";
        return sign + milliseconds(std::abs(delta));
    }

    static ImVec4 change_color(float delta)
    {
        if (std::abs(delta) < 0.001f) return ImGui::Style::color_text_muted;
        return delta > 0 ? ImGui::Style::color_warning : ImGui::Style::color_ok;
    }

    static void comparison(const Trace::Capture& current, const Trace::Capture& pinned, bool comparable)
    {
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        ImGui::TextColored(comparable ? ImGui::Style::color_accent_hi : ImGui::Style::color_warning,
            "Pinned #%llu%s", static_cast<unsigned long long>(pinned.revision), comparable ? "" : "   Settings differ");
        ImGui::SetItemTooltip("Changes are relative to the pinned frame. A positive change takes longer.");
        const auto metric = [&](const char* label, float value, float baseline, bool valid)
        {
            const std::string text = std::string(label) + " " + (valid ? signed_time(value - baseline) : "--");
            const float gap = ImGui::EditorUi::scaled(16.0f);
            if (ImGui::GetItemRectMax().x + gap + ImGui::CalcTextSize(text.c_str()).x <= right)
                ImGui::SameLine(0, gap);
            ImGui::TextColored(valid && comparable ? change_color(value - baseline) : ImGui::Style::color_text_muted, "%s", text.c_str());
            if (valid && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s   Pinned %s   Selected %s", label, milliseconds(baseline).c_str(), milliseconds(value).c_str());
        };
        const bool complete = !current.incomplete && !pinned.incomplete;
        metric("Frame", current.wall, pinned.wall, true);
        metric("Main", current.main_active, pinned.main_active, complete && current.covered[Trace::Main] > 0 && pinned.covered[Trace::Main] > 0);
        if (current.covered[Trace::Render] > 0 || pinned.covered[Trace::Render] > 0)
            metric("Render", current.render_active, pinned.render_active, complete && current.covered[Trace::Render] > 0 && pinned.covered[Trace::Render] > 0);
        metric("GPU covered", current.gpu_covered, pinned.gpu_covered, current.Reliable() && pinned.Reliable());
    }

    static float value(const Pass& pass, int column)
    {
        switch (column)
        {
            case Calls:   return static_cast<float>(pass.calls);
            case Self:    return pass.self;
            case Pinned:  return pass.baseline;
            case Change:  return pass.delta;
            case Median:  return pass.median;
            case P95:     return pass.p95;
            case Worst:   return pass.worst;
            case Samples: return static_cast<float>(pass.samples);
            default:      return pass.total;
        }
    }
}

int profiler_passes(const spartan::ProfilerTrace::Capture& capture, const spartan::ProfilerTrace::Analysis& analysis,
    const ImGuiTextFilter& filter, bool show_cpu, bool show_gpu, float height)
{
    using namespace profiler_pass_ui;
    using ImGui::EditorUi::scaled;
    const float top = ImGui::GetCursorPosY();
    const auto* pinned = Trace::Baseline();
    if (pinned)
        comparison(capture, *pinned, analysis.comparable);

    std::vector<const Pass*> rows;
    rows.reserve(analysis.passes.size());
    float longest = 0;
    for (const auto& pass : analysis.passes)
    {
        if (!(Trace::IsCpu(pass.lane) ? show_cpu : show_gpu) || !filter.PassFilter(pass.name.c_str())) continue;
        rows.push_back(&pass);
        longest = std::max(longest, pass.total);
    }

    const float available = std::max(1.0f, height - (ImGui::GetCursorPosY() - top));
    if (rows.empty())
    {
        if (ImGui::BeginChild("##empty_passes", ImVec2(0, available)))
            editor_ui::empty_state("No matching passes", "Check the CPU and GPU tracks or clear the scope filter.");
        ImGui::EndChild();
        return -1;
    }

    // Keep the pass name in view while scrolling through statistics on narrow layouts.
    const float width = ImGui::GetContentRegionAvail().x;
    const float inner = std::max(width - ImGui::GetStyle().ScrollbarSize, scaled(pinned ? 1130.0f : 940.0f));
    const ImGuiTableFlags flags = ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_BordersOuterH;
    int selected = -1;
    ImGui::EditorUi::push_table_style();
    if (ImGui::BeginTable("##pass_timings", Count, flags, ImVec2(width, available), inner))
    {
        constexpr ImGuiTableColumnFlags numeric = ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending;
        const ImGuiTableColumnFlags comparison_column = numeric | (pinned ? 0 : ImGuiTableColumnFlags_Disabled);
        ImGui::TableSetupColumn("Pass", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Track", ImGuiTableColumnFlags_WidthFixed, scaled(76));
        ImGui::TableSetupColumn("Calls", numeric, scaled(50));
        ImGui::TableSetupColumn("Total", numeric | ImGuiTableColumnFlags_DefaultSort, scaled(98));
        ImGui::TableSetupColumn("Self", numeric, scaled(72));
        ImGui::TableSetupColumn("Pinned", comparison_column, scaled(76));
        ImGui::TableSetupColumn("Change", comparison_column, scaled(84));
        ImGui::TableSetupColumn("Median", numeric, scaled(76));
        ImGui::TableSetupColumn("P95", numeric, scaled(72));
        ImGui::TableSetupColumn("Worst", numeric, scaled(72));
        ImGui::TableSetupColumn("Samples", numeric, scaled(72));
        ImGui::TableSetupScrollFreeze(1, 1);
        ImGui::TableHeadersRow();

        const auto has_reference = [&](const Pass& pass)
        {
            return pinned && pass.has_baseline && !capture.incomplete && !pinned->incomplete &&
                (Trace::IsCpu(pass.lane) || (capture.Reliable() && pinned->Reliable()));
        };
        if (auto* sort = ImGui::TableGetSortSpecs(); sort && sort->SpecsCount)
        {
            const int column = sort->Specs[0].ColumnIndex;
            const bool ascending = sort->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
            std::stable_sort(rows.begin(), rows.end(), [&](const Pass* a, const Pass* b)
            {
                // Missing measurements always go last, even when sorting ascending.
                if ((column == Pinned || column == Change) && has_reference(*a) != has_reference(*b)) return has_reference(*a);
                if (column >= Median && column <= Worst && bool(a->samples) != bool(b->samples)) return a->samples > 0;
                if (!ascending) std::swap(a, b);
                if (column == Name) return a->name < b->name;
                if (column == Track) return std::strcmp(Trace::LaneName(a->lane), Trace::LaneName(b->lane)) < 0;
                return value(*a, column) < value(*b, column);
            });
            sort->SpecsDirty = false;
        }

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(rows.size()));
        while (clipper.Step())
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
        {
            const auto& pass = *rows[i];
            const bool reference = has_reference(pass);
            const ImVec4 muted = ImGui::Style::color_text_muted;
            const ImVec4 tint = Trace::IsCpu(pass.lane) ? ImGui::Style::color_ok : ImGui::Style::color_info;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(Name);
            ImGui::PushID(pass.lane);
            if (ImGui::Selectable(pass.name.c_str(), false, ImGuiSelectableFlags_SpanAllColumns))
            {
                const auto it = std::find_if(capture.scopes.begin(), capture.scopes.end(), [&](const auto& scope) { return scope.id == pass.scope_id; });
                if (it != capture.scopes.end()) selected = static_cast<int>(it - capture.scopes.begin());
            }
            ImGui::PopID();
            ImGui::SetItemTooltip("%s\nClick to inspect the longest call. Self excludes timed children.\n"
                "History uses per-frame totals from %u matching samples in the last %u captures.",
                pass.name.c_str(), pass.samples, static_cast<unsigned>(Trace::analysis_window));
            if (ImGui::TableSetColumnIndex(Track)) ImGui::TextColored(tint, "%s", Trace::LaneName(pass.lane));
            if (ImGui::TableSetColumnIndex(Calls)) editor_ui::text_right(std::to_string(pass.calls).c_str(), muted);
            if (ImGui::TableSetColumnIndex(Total)) editor_ui::cell_bar(milliseconds(pass.total).c_str(), longest > 0 ? pass.total / longest : 0, tint);
            if (ImGui::TableSetColumnIndex(Self)) editor_ui::text_right(milliseconds(pass.self).c_str(), ImGui::Style::color_text);
            if (ImGui::TableSetColumnIndex(Pinned)) editor_ui::text_right(reference ? milliseconds(pass.baseline).c_str() : "--", muted);
            if (ImGui::TableSetColumnIndex(Change))
                editor_ui::text_right(reference ? signed_time(pass.delta).c_str() : "--", reference && analysis.comparable ? change_color(pass.delta) : muted);
            for (int column = Median; column <= Worst; ++column)
                if (ImGui::TableSetColumnIndex(column)) editor_ui::text_right(pass.samples ? milliseconds(value(pass, column)).c_str() : "--", muted);
            if (ImGui::TableSetColumnIndex(Samples)) editor_ui::text_right(std::to_string(pass.samples).c_str(), muted);
        }
        ImGui::EndTable();
    }
    ImGui::EditorUi::pop_table_style();
    return selected;
}
