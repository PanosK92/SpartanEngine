/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==========================
#include "pch.h"
#include "editor.h"
#include "editor_layout.h"
#include "imgui/imgui_style.h"
#include "core/window.h"
#include "imgui/source/imgui.h"
#include "imgui/source/imgui_internal.h"
//=====================================

namespace
{
    constexpr const char* root_window_name = "##main_window";
    bool reset_requested = false;

    ImGuiID dock_id_for(const WidgetDock dock, const ImGuiID center, const ImGuiID right, const ImGuiID right_down, const ImGuiID down, const ImGuiID down_right)
    {
        switch (dock)
        {
        case WidgetDock::Center:    return center;
        case WidgetDock::Right:     return right;
        case WidgetDock::RightDown: return right_down;
        case WidgetDock::Down:      return down;
        case WidgetDock::DownRight: return down_right;
        default:                    return 0;
        }
    }

    void apply_default_layout(Editor* editor, const ImGuiID window_id)
    {
        ImGui::DockBuilderRemoveNode(window_id);
        ImGui::DockBuilderAddNode(window_id, ImGuiDockNodeFlags_None);
        ImGui::DockBuilderSetNodeSize(window_id, ImGui::GetMainViewport()->Size);

        ImGuiID dock_main_id       = window_id;
        // Keep the inspector usable on laptops without consuming the viewport on large displays.
        const float inspector_ratio = ImClamp(360.0f * spartan::Window::GetDpiScale() / ImGui::GetMainViewport()->WorkSize.x, 0.20f, 0.32f);
        ImGuiID dock_right_id      = ImGui::DockBuilderSplitNode(dock_main_id,  ImGuiDir_Right, inspector_ratio, nullptr, &dock_main_id);
        ImGuiID dock_right_down_id = ImGui::DockBuilderSplitNode(dock_right_id, ImGuiDir_Down,  0.6f,  nullptr, &dock_right_id);
        ImGuiID dock_down_id       = ImGui::DockBuilderSplitNode(dock_main_id,  ImGuiDir_Down,  0.22f, nullptr, &dock_main_id);
        ImGuiID dock_down_right_id = ImGui::DockBuilderSplitNode(dock_down_id,  ImGuiDir_Right, 0.3f,  nullptr, &dock_down_id);

        editor->ForEachWidget([&](Widget* widget)
        {
            const ImGuiID dock_id = dock_id_for(
                widget->GetDock(),
                dock_main_id,
                dock_right_id,
                dock_right_down_id,
                dock_down_id,
                dock_down_right_id
            );
            if (dock_id != 0)
            {
                ImGui::DockBuilderDockWindow(widget->GetTitle(), dock_id);
            }
        });

        ImGui::DockBuilderFinish(window_id);
    }
}

void editor_layout::begin_root(Editor* editor)
{
    const auto window_flags =
        ImGuiWindowFlags_NoDocking             |
        ImGuiWindowFlags_NoTitleBar            |
        ImGuiWindowFlags_NoCollapse            |
        ImGuiWindowFlags_NoResize              |
        ImGuiWindowFlags_NoMove                |
        ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoNavFocus;

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    // pinned, otherwise an overlapping floating window (the launcher) makes imgui spawn a separate os window for the whole editor
    ImGui::SetNextWindowViewport(viewport->ID);

    // the root is the black the panels sit in, the margin matches the gutters between them
    const float margin = ImGui::GetStyle().DockingSeparatorSize;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,   0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,    ImVec2(margin, margin));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::Style::color_void);

    bool open = true;
    ImGui::Begin(root_window_name, &open, window_flags);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);

    if (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_DockingEnable)
    {
        const ImGuiID window_id = ImGui::GetID(root_window_name);
        if (reset_requested || !ImGui::DockBuilderGetNode(window_id))
        {
            apply_default_layout(editor, window_id);
            reset_requested = false;
        }

        // a passthru dockspace fills around its central node with the window background, which would hide the gutters
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::DockSpace(
            window_id,
            ImVec2(0.0f, 0.0f),
            ImGuiDockNodeFlags_PassthruCentralNode
        );
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
    }
}

void editor_layout::end_root()
{
    ImGui::End();
}

void editor_layout::reset()
{
    reset_requested = true;
}
