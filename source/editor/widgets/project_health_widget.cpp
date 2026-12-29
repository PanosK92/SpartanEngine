/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "project_health_widget.h"
#include "visual_script_editor.h"
#include "../editor.h"
#include "../game_build.h"
#include "../imgui/imgui_properties.h"
#include "commands/command_stack.h"
#include "core/progress_tracker.h"
#include "core/thread_pool.h"
#include "resource/resource_cache.h"
#include "world/world.h"

using namespace std;
namespace health = spartan::project_health;

namespace health_ui
{
    using health::Status;
    namespace style = ImGui::Style;

    const char* label(Status status)
    {
        switch (status)
        {
            case Status::missing:         return "Missing";
            case Status::stale:           return "Stale ownership";
            case Status::unused:          return "Unreferenced";
            case Status::protected_asset: return "Protected";
            case Status::referenced:      return "Referenced";
        }
        return "";
    }

    ImVec4 tint(Status status)
    {
        switch (status)
        {
            case Status::missing:         return style::color_error;
            case Status::stale:           return style::color_warning;
            case Status::unused:          return style::color_accent_hi;
            case Status::protected_asset: return style::color_text_muted;
            case Status::referenced:      return style::color_ok;
        }
        return style::color_text;
    }

    void message(const string& text, const ImVec4& color)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    }

    string path_text(const filesystem::path& path)
    {
        const auto utf8 = path.generic_u8string();
        return string(utf8.begin(), utf8.end());
    }

    void open_folder(const filesystem::path& folder)
    {
        error_code ec;
        if (folder.is_absolute() && filesystem::is_directory(folder, ec))
        {
            const string path = path_text(folder);
            spartan::FileSystem::OpenUrl((path.starts_with('/') ? "file://" : "file:///") + path);
        }
    }
}

ProjectHealthWidget::ProjectHealthWidget(Editor* editor) : Widget(editor)
{
    m_title         = "Project Health";
    m_visible       = false;
    m_toolbar_slot  = { ToolbarGroup::Diagnostics, 4 };
    m_toolbar_icon  = static_cast<int>(spartan::IconType::Folder);
    m_size_initial  = spartan::math::Vector2(840, 540);
    m_size_min      = spartan::math::Vector2(560, 420);
}

void ProjectHealthWidget::WaitForJob()
{
    // Finish any file operations before the editor shuts down engine services.
    if (m_job.valid())
    {
        m_job.wait();
    }
}

void ProjectHealthWidget::OnVisible()
{
    Start(false);
}

void ProjectHealthWidget::Start(bool clean)
{
    if (m_job.valid() || (clean && CleanupBlocker()))
    {
        return;
    }

    m_revision = spartan::CommandStack::Revision();
    m_cleaning = clean;
    // The worker only sees the immutable snapshot that the user inspected.
    // Refresh replaces it in one step so the list remains usable throughout.
    try
    {
        const auto roots = health::GetRoots();
        m_job = spartan::ThreadPool::RunDetached([roots, previous = clean ? m_result.report : nullptr]()
        {
            Result result;
            if (previous)
            {
                result.cleanup = health::Clean(*previous);
            }
            result.report = make_shared<health::Report>(health::Scan(roots));
            return result;
        });
    }
    catch (const exception& error)
    {
        m_result = {};
        m_result.error = error.what();
    }
}

void ProjectHealthWidget::OnTick()
{
    if (!m_job.valid() || m_job.wait_for(chrono::seconds(0)) != future_status::ready)
    {
        return;
    }

    const bool first = !m_result.report;
    const string path = !first && m_selected < m_result.report->assets.size()
        ? m_result.report->assets[m_selected].path : "";
    try
    {
        Result next = m_job.get();
        if (!next.cleanup)
            next.cleanup = move(m_result.cleanup);
        m_result = move(next);
    }
    catch (const exception& error)
    {
        m_result = {};
        m_result.error = error.what();
        return;
    }
    m_history.clear();
    m_counts.clear();
    m_missing.clear();
    m_plan.clear();
    size_t relink = 0, restore = 0, stale = 0, retire = 0;
    m_selected = SIZE_MAX;
    m_inspected = SIZE_MAX;

    const auto& assets = m_result.report->assets;
    for (size_t i = 0; i < assets.size(); i++)
    {
        m_counts[assets[i].status]++;
        const auto& asset = assets[i];
        if (asset.cleanable)
        {
            if (asset.relinked) ++relink;
            else if (asset.restore) ++restore;
            else if (asset.exists) ++retire;
            else ++stale;
        }
        else if (asset.status == health::Status::missing)
        {
            for (const auto& link : asset.incoming)
                m_missing[assets[link.asset].path].push_back(i);
        }
        if (assets[i].path == path)
        {
            m_selected = i;
        }
    }
    auto action = [&](size_t count, const char* verb, const char* noun, const char* suffix = "")
    {
        if (count) m_plan += string(verb) + " " + to_string(count) + " " + noun + (count == 1 ? "" : "s") + suffix + ". ";
    };
    action(relink, "Reconnect", "texture");
    action(restore, "Restore", "file", " from recovery");
    action(stale, "Remove", "stale ownership record");
    action(retire, "Move", "unused file", " to recovery");
    if (first)
    {
        for (auto status : { health::Status::missing, health::Status::stale, health::Status::unused })
        {
            if (m_counts[status] > 0)
            {
                m_filter = status;
                break;
            }
        }
    }
    UpdateRows();
}

const char* ProjectHealthWidget::CleanupBlocker() const
{
    if (m_job.valid())
        return m_cleaning ? "Repairing and checking the project..." : "Checking saved files...";
    if (!m_result.report || !m_result.report->errors.empty())
        return "Resolve the scan errors and refresh before cleaning.";
    if (spartan::Engine::IsFlagSet(spartan::EngineMode::Playing))
        return "Stop play mode before cleaning.";
    if (spartan::World::IsSaving() || spartan::World::IsLoadingFromFile() || spartan::World::IsPreparing() ||
        spartan::ProgressTracker::IsLoading() || game_build::is_running())
        return "Wait for loading, saving or building to finish.";
    if (auto* script = m_editor->GetWidget<VisualScriptEditor>(); script && script->IsDirty())
        return "Save the visual script and refresh before cleaning.";
    if (m_revision != spartan::CommandStack::Revision())
        return "The world changed. Save your edits and refresh before cleaning.";
    if (!m_result.report->cleanup_count)
        return m_missing.empty() ? "No automatic fixes needed." : "No more automatic fixes are available.";
    return nullptr;
}

void ProjectHealthWidget::DrawActions()
{
    const auto& report = m_result.report;
    const char* blocker = CleanupBlocker();
    ImGui::BeginDisabled(blocker != nullptr);
    if (editor_ui::primary_button("Fix project"))
    {
        Start(true);
    }
    ImGui::EndDisabled();
    editor_ui::toolbar::tooltip("Recheck and apply all safe fixes. Original files go to recovery. Save your edits first.");
    ImGui::SameLine();
    ImGui::BeginDisabled(m_job.valid());
    if (ImGui::Button("Scan again")) Start(false);
    ImGui::EndDisabled();
    if (report)
    {
        ImGui::SameLine();
        if (ImGui::Button(m_browse ? "Back to fixes" : "Browse references"))
        {
            m_browse = !m_browse;
            UpdateRows();
        }
    }
    if (blocker)
        health_ui::message(blocker, ImGui::Style::color_text_muted);
    else
        health_ui::message(m_plan, ImGui::Style::color_text);

    if (!m_result.error.empty())
    {
        health_ui::message(m_result.error, ImGui::Style::color_error);
    }
    if (m_result.cleanup)
    {
        const auto& cleanup = *m_result.cleanup;
        health_ui::message(cleanup.message, cleanup.success ? ImGui::Style::color_ok : ImGui::Style::color_warning);
        if (!cleanup.recovery.empty())
        {
            const string path = health_ui::path_text(cleanup.recovery);
            if (ImGui::SmallButton("Open recovery folder"))
                health_ui::open_folder(cleanup.recovery);
            ImGui::SameLine();
            if (ImGui::SmallButton("Copy recovery path"))
                ImGui::SetClipboardText(path.c_str());
            editor_ui::toolbar::tooltip(path.c_str());
            ImGui::SameLine();
        }
        if (ImGui::SmallButton("Dismiss"))
            m_result.cleanup.reset();
    }
    if (!report)
    {
        return;
    }
    if (!report->errors.empty())
    {
        const string label = "Incomplete scan (" + to_string(report->errors.size()) + ")###scan_errors";
        if (ImGui::CollapsingHeader(label.c_str(), ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (ImGui::BeginChild("##errors", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 3)))
            {
                for (const string& error : report->errors)
                    health_ui::message(error, ImGui::Style::color_error);
            }
            ImGui::EndChild();
        }
    }

    if (m_browse || m_missing.empty() || m_job.valid()) return;
    ImGui::Spacing();
    ImGui::SeparatorText("Needs original files");
    health_ui::message("Restore these files from a backup or correct the source path. Select a source to see what it needs.",
        ImGui::Style::color_text_muted);
    for (bool worlds : {true, false})
    {
        for (const auto& [source, ids] : m_missing)
        {
            if (source.ends_with(".world") != worlds) continue;
            const auto& target = report->assets[ids.front()];
            string item = ids.size() == 1 ? target.path : to_string(ids.size()) + " missing files";
            if (ImGui::Selectable((source + "    " + item).c_str()))
            {
                m_browse = true;
                m_filter = health::Status::missing;
                m_search.Clear();
                m_history.clear();
                m_eligible_only = false;
                m_selected = ids.front();
                m_rows = ids;
                m_reveal = true;
            }
            editor_ui::toolbar::tooltip(target.path.c_str());
        }
    }
}

void ProjectHealthWidget::UpdateRows()
{
    const auto& assets = m_result.report->assets;
    m_rows.clear();
    for (size_t i = 0; i < assets.size(); i++)
    {
        if ((!m_filter || *m_filter == assets[i].status) && (!m_eligible_only || assets[i].cleanable) &&
            m_search.PassFilter(assets[i].path.c_str()))
        {
            m_rows.push_back(i);
        }
    }
    if (find(m_rows.begin(), m_rows.end(), m_selected) == m_rows.end())
    {
        m_selected = m_rows.empty() ? SIZE_MAX : m_rows.front();
    }
    m_reveal = true;
}

void ProjectHealthWidget::DrawFilters()
{
    namespace toolbar = editor_ui::toolbar;
    using health::Status;
    const float gap = ImGui::EditorUi::scaled(5.0f);
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    auto total = [&](optional<Status> status, bool eligible)
    {
        if (eligible)
            return m_result.report->cleanup_count;
        return status ? m_counts[*status] : m_result.report->assets.size();
    };
    auto filter = [&](optional<Status> status, const char* hint, bool eligible = false)
    {
        const char* title = eligible ? "Eligible" : status ? health_ui::label(*status) : "All";
        const string label = string(title) + " " + to_string(total(status, eligible));
        if ((status || eligible) && ImGui::GetItemRectMax().x + gap + toolbar::pill_width(label.c_str(), true) <= right)
            ImGui::SameLine(0, gap);
        const ImVec4 tint = status ? health_ui::tint(*status) : ImGui::Style::color_accent_hi;
        const bool active = m_filter == status && m_eligible_only == eligible;
        if (toolbar::pill(label.c_str(), active, tint, hint, true))
        {
            m_filter = active ? nullopt : status;
            m_eligible_only = eligible && !active;
            UpdateRows();
        }
    };
    filter(nullopt, "Search every indexed path and inspect its dependencies.");
    filter(Status::missing, "A saved file references a path that cannot be found.");
    filter(Status::stale, "A world lists a missing asset in its ownership records.");
    filter(Status::unused, "No retained assets lead to these files. Select an item to check its cleanup eligibility.");
    filter(Status::protected_asset, "These assets are protected or their usage is uncertain.");
    filter(Status::referenced, "Inspect files with known references.");
    filter(nullopt, "Show the files and ownership records eligible for cleanup.", true);

    const string count = to_string(m_rows.size()) + " of " + to_string(total(m_filter, m_eligible_only));
    if (toolbar::search("##filter_paths", "Search paths in this view", m_search,
                        ImGui::GetContentRegionAvail().x, count.c_str(), m_rows.empty()))
        UpdateRows();
}

void ProjectHealthWidget::DrawFiles()
{
    if (m_rows.empty())
    {
        if (editor_ui::empty_state("No matching paths", "Try another search or view all paths.", "Show all"))
        {
            m_filter.reset();
            m_eligible_only = false;
            m_search.Clear();
            UpdateRows();
        }
        return;
    }

    const auto& assets = m_result.report->assets;
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV;
    ImGui::EditorUi::push_table_style();
    if (ImGui::BeginTable("##files", 3, flags, ImVec2(-1, -1)))
    {
        ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Stale ownership  ").x);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("999.9 MB  ").x);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(m_rows.size()));
        if (m_reveal)
        {
            const auto row = find(m_rows.begin(), m_rows.end(), m_selected);
            clipper.IncludeItemByIndex(static_cast<int>(row - m_rows.begin()));
        }
        while (clipper.Step())
        {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++)
            {
                const size_t index = m_rows[i];
                const auto& asset = assets[index];
                ImGui::PushID(i);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                const size_t base = asset.path.find_last_of('/') + 1;
                const char* name = asset.path.c_str() + base;
                if (ImGui::Selectable(name, m_selected == index, ImGuiSelectableFlags_SpanAllColumns))
                {
                    m_selected = index;
                    m_history.clear();
                }
                if (m_reveal && index == m_selected)
                {
                    ImGui::SetScrollHereY(0.5f);
                    m_reveal = false;
                }
                editor_ui::toolbar::tooltip(asset.path.c_str());
                if (base)
                {
                    ImGui::SameLine();
                    ImGui::TextDisabled("%.*s", static_cast<int>(base - 1), asset.path.c_str());
                }
                ImGui::TableSetColumnIndex(1);
                ImGui::TextColored(health_ui::tint(asset.status), "%s", health_ui::label(asset.status));
                ImGui::TableSetColumnIndex(2);
                const string size = asset.exists ? editor_ui::format::bytes(static_cast<double>(asset.bytes)) : "-";
                editor_ui::text_right(size.c_str(), ImGui::Style::color_text_muted);
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    ImGui::EditorUi::pop_table_style();
}

void ProjectHealthWidget::Follow(size_t index)
{
    m_selected = index;
    m_filter.reset();
    m_eligible_only = false;
    m_search.Clear();
    UpdateRows();
}

void ProjectHealthWidget::DrawDetails()
{
    const auto& assets = m_result.report->assets;
    if (m_selected >= assets.size())
        return;

    if (!m_history.empty())
    {
        if (ImGui::SmallButton("Back"))
        {
            Follow(m_history.back());
            m_history.pop_back();
        }
        ImGui::SameLine();
    }

    const auto& asset = assets[m_selected];
    if (ImGui::SmallButton("Copy path"))
        ImGui::SetClipboardText(asset.path.c_str());
    if (asset.exists && !asset.absolute_path.empty())
    {
        ImGui::SameLine();
        if (ImGui::SmallButton("Open folder"))
            health_ui::open_folder(asset.absolute_path.parent_path());
    }
    ImGui::TextWrapped("%s", asset.path.c_str());
    ImGui::TextColored(health_ui::tint(asset.status), "%s", health_ui::label(asset.status));
    if (asset.cleanable)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("Included in Fix project");
    }
    if (!asset.reason.empty())
        health_ui::message(asset.reason, ImGui::Style::color_text_muted);

    // A missing target can still be traced back to its exact source location.
    auto link = [&](size_t target, const string& detail, bool wrap)
    {
        if (target >= assets.size())
            return;
        const auto& path = assets[target].path;
        const string location = path + "\n" + detail;
        if (ImGui::SmallButton("Copy"))
            ImGui::SetClipboardText(location.c_str());
        editor_ui::toolbar::tooltip("Copy the path and location");
        ImGui::SameLine();
        const size_t base = path.find_last_of('/') + 1;
        if (ImGui::Selectable(path.c_str() + base))
        {
            m_history.push_back(m_selected);
            Follow(target);
        }
        editor_ui::toolbar::tooltip(location.c_str());
        if (wrap)
        {
            if (base)
                health_ui::message(path.substr(0, base), ImGui::Style::color_text_faint);
            health_ui::message(detail, ImGui::Style::color_text_muted);
            ImGui::Separator();
        }
        else
        {
            ImGui::TextDisabled("%s", detail.c_str());
            editor_ui::toolbar::tooltip(location.c_str());
        }
    };

    const bool changed = m_inspected != m_selected;
    m_inspected = m_selected;
    if (ImGui::BeginTabBar("##links"))
    {
        bool choose = changed;
        auto tab = [&](const char* title, size_t count, auto draw)
        {
            const string label = string(title) + " " + to_string(count) + "###" + title;
            const bool select = choose && count > 0;
            if (select)
                choose = false;
            if (ImGui::BeginTabItem(label.c_str(), nullptr, select ? ImGuiTabItemFlags_SetSelected : 0))
            {
                if (!count)
                    ImGui::TextDisabled("No entries");
                auto row = [&](int i, bool wrap)
                {
                    ImGui::PushID(i);
                    draw(i, wrap);
                    ImGui::PopID();
                };
                // Most files have a handful of links. Large worlds can have thousands.
                if (count <= 24)
                {
                    for (int i = 0; i < static_cast<int>(count); i++)
                        row(i, true);
                }
                else
                {
                    ImGuiListClipper clipper;
                    clipper.Begin(static_cast<int>(count));
                    while (clipper.Step())
                    {
                        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++)
                            row(i, false);
                    }
                }
                ImGui::EndTabItem();
            }
        };
        tab("Used by", asset.incoming.size(), [&](size_t i, bool wrap)
        {
            link(asset.incoming[i].asset, asset.incoming[i].detail, wrap);
        });
        tab("Dependencies", asset.outgoing.size(), [&](size_t i, bool wrap)
        {
            link(asset.outgoing[i].asset, asset.outgoing[i].detail, wrap);
        });
        if (!asset.owned_files.empty())
        {
            tab("Owned files", asset.owned_files.size(), [&](size_t i, bool wrap)
            {
                const auto index = asset.owned_files[i];
                link(index, health_ui::label(assets[index].status), wrap);
            });
        }
        else
        {
            tab("Owners", asset.owners.size(), [&](size_t i, bool wrap)
            {
                link(asset.owners[i].world, asset.owners[i].name, wrap);
            });
        }
        ImGui::EndTabBar();
    }
}

void ProjectHealthWidget::OnTickVisible()
{
    DrawActions();
    if (!m_result.report)
        return;

    if (!m_browse) return;
    DrawFilters();
    const ImVec2 available = ImGui::GetContentRegionAvail();
    const bool wide = available.x >= ImGui::EditorUi::scaled(800.0f);
    const float min_height = ImGui::GetTextLineHeightWithSpacing() * 6;
    const float height = max(available.y, wide ? min_height : min_height * 2);
    const float list_height = wide ? height : height * 0.5f;
    if (ImGui::BeginChild("##paths", ImVec2(wide ? available.x * 0.58f : 0, list_height)))
        DrawFiles();
    ImGui::EndChild();
    if (wide)
        ImGui::SameLine();
    if (m_inspected != m_selected)
        ImGui::SetNextWindowScroll(ImVec2(0, 0));
    const float details = wide ? height : height - list_height - ImGui::GetStyle().ItemSpacing.y;
    if (ImGui::BeginChild("##inspector", ImVec2(0, details), ImGuiChildFlags_Borders))
        DrawDetails();
    ImGui::EndChild();
}
