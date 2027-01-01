/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================
#include "pch.h"
#include "resource/project_paths.h"
#include <algorithm>
#include "menu_bar.h"
#include "file_dialog.h"
#include "game_builder.h"
#include "documentation.h"
#include "viewport.h"
#include "video_recorder.h"
#include "style.h"
#include "../editor.h"
#include "../editor_layout.h"
#include "engine.h"
#include "resource/resource_cache.h"
#include "world/world.h"
#include "rendering/renderer.h"
#include "profiling/renderdoc.h"
#include "settings.h"
#include "core/definitions.h"
#include "core/thread_pool.h"
#include "core/progress_tracker.h"
#include "commands/command_stack.h"
#include "mcp/mcp_server.h"
#include "../world_previews.h"
#include "../general_windows.h"
#include "../windows/project_dialog.h"
#include "../imgui/imgui_editor_ui.h"
#include "../imgui/imgui_style.h"
#include "../imgui/imgui_transform_gizmo.h"
//===============================

//= NAMESPACES =====
using namespace std;
//==================

namespace
{
    bool show_file_dialog          = false;
    bool show_imgui_metrics_window = false;
    bool show_imgui_style_window   = false;
    bool show_imgui_demo_window    = false;
    Editor* editor                 = nullptr;
    string file_dialog_selection_path;
    unique_ptr<FileDialog> file_dialog;
    vector<pair<float, float>> titlebar_interactive_spans; // window x ranges covered by titlebar widgets

    void menu_entry(Widget* widget)
    {
        if (ImGui::MenuItem(widget->GetTitle(), nullptr, widget->GetVisible()))
        {
            widget->SetVisible(!widget->GetVisible());
        }
    }

    namespace windows
    {
        void ShowWorldSaveDialog()
        {
            file_dialog->SetOperation(FileDialog_Op_Save);

            // navigate to the directory of the currently loaded world
            const std::string& world_file_path = spartan::World::GetFilePath();
            if (!world_file_path.empty())
            {
                file_dialog->SetCurrentPath(world_file_path);
            }

            show_file_dialog = true;
        }

        // save the current world to its existing path, falls back to the save-as dialog
        // when there is no loaded world yet so the user can pick a destination
        void SaveWorld()
        {
            const std::string& world_file_path = spartan::World::GetFilePath();
            if (world_file_path.empty())
            {
                ShowWorldSaveDialog();
                return;
            }

            spartan::World::SaveToFileAsync(world_file_path);
        }

        void ShowWorldLoadDialog()
        {
            file_dialog->SetOperation(FileDialog_Op_Load);
            show_file_dialog = true;
        }

        void ExportWorld()
        {
            const std::string& world_file_path = spartan::World::GetFilePath();
            if (world_file_path.empty())
            {
                SP_LOG_WARNING("No world is currently loaded. Save the world first before exporting.");
                return;
            }

            spartan::ThreadPool::AddTask([world_file_path]()
            {
                // get the world name and construct paths
                std::string world_name     = spartan::FileSystem::GetFileNameWithoutExtensionFromFilePath(world_file_path);
                std::string world_dir      = spartan::FileSystem::GetDirectoryFromFilePath(world_file_path);
                std::string resources_dir  = spartan::World::GetResourceDirectory(world_file_path);
                std::string archive_path   = world_dir + world_name + ".7z";

                // collect paths to include in the archive
                std::vector<std::string> paths_to_include;
                paths_to_include.push_back(world_file_path);

                if (resources_dir == "./")
                {
                    for (const char* folder : spartan::project_paths::content_folders)
                        if (spartan::FileSystem::IsDirectory(folder))
                            paths_to_include.emplace_back(folder);
                }
                else
                {
                    if (spartan::FileSystem::IsDirectory(resources_dir))
                        paths_to_include.push_back(resources_dir);
                    const auto timeline = spartan::project_paths::timeline(world_name);
                    if (spartan::FileSystem::Exists(timeline))
                        paths_to_include.push_back(timeline);
                }

                // create the archive
                if (spartan::FileSystem::CreateArchive(archive_path, paths_to_include))
                {
                    SP_LOG_INFO("World exported to: %s", archive_path.c_str());
                }
            });
        }

        void ShowGameBuilder()
        {
            if (GameBuilder* builder = editor->GetWidget<GameBuilder>())
            {
                builder->SetVisible(true);
                ImGui::SetWindowFocus(builder->GetTitle());
            }
        }

        void DrawFileDialog()
        {
            // focus only on the frame the dialog opens, otherwise focus is stolen from the overwrite popup every frame
            static bool show_file_dialog_prev = false;
            if (show_file_dialog && !show_file_dialog_prev)
            {
                ImGui::SetNextWindowFocus();
            }
            show_file_dialog_prev = show_file_dialog;

            if (file_dialog->Show(&show_file_dialog, editor, nullptr, &file_dialog_selection_path))
            {
                // load world
                if (file_dialog->GetOperation() == FileDialog_Op_Open || file_dialog->GetOperation() == FileDialog_Op_Load)
                {
                    if (spartan::FileSystem::IsEngineSceneFile(file_dialog_selection_path))
                    {
                        WorldPreviews::RequestGeneration(file_dialog_selection_path);
                        spartan::World::LoadFromFile(file_dialog_selection_path);
                        show_file_dialog = false;
                    }
                }

                // save world
                else if (file_dialog->GetOperation() == FileDialog_Op_Save)
                {
                    if (file_dialog->GetFilter() == FileDialog_Filter_World)
                    {
                        spartan::World::SaveToFileAsync(
                            file_dialog_selection_path
                        );
                        show_file_dialog = false;
                    }
                }
            }
        }
    }

    // title bar labels sit a step below full text so the bar reads as part of the chrome
    ImVec4 title_text_color()
    {
        return ImGui::Style::lerp(ImGui::Style::color_text, ImGui::Style::color_text_muted, 0.45f);
    }

    namespace buttons_toolbar { const char* group_label(ToolbarGroup group); }

    bool palette_requested = false;

    bool scene_tools_available()
    {
        return !spartan::World::IsLoadingFromFile() && spartan::World::GetCamera() &&
            !spartan::Engine::IsFlagSet(spartan::EngineMode::Playing);
    }

    void command_palette()
    {
        namespace ui = ImGui::EditorUi;
        namespace style = ImGui::Style;
        constexpr const char* id = "##find_editor_tool";
        static char query[128] = {};
        static int selected = 0;
        if (palette_requested)
        {
            palette_requested = false;
            query[0] = 0;
            selected = 0;
            ImGui::OpenPopup(id);
        }
        if (!ImGui::IsPopupOpen(id))
            return;

        const auto* view = ImGui::GetMainViewport();
        const float width = min(ui::scaled(544), view->WorkSize.x - ui::scaled(30));
        ImGui::SetNextWindowPos(ImVec2(view->GetWorkCenter().x,view->WorkPos.y+view->WorkSize.y*0.17f),ImGuiCond_Always,ImVec2(0.5f,0));
        ImGui::SetNextWindowSize(ImVec2(width,0));
        ImGui::SetNextWindowSizeConstraints(ImVec2(width,0),ImVec2(width,view->WorkSize.y*0.8f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(ui::scaled(14),ui::scaled(14)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,ui::scaled(10));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,ImVec2(ui::scaled(8),ui::scaled(5)));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,ImVec2(ui::scaled(11),ui::scaled(9)));
        if (ImGui::BeginPopupModal(id,nullptr,ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove))
        {
            if (ImGui::IsWindowAppearing())
                ImGui::SetKeyboardFocusHere();
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::InputTextWithHint("##query","Find a tool or command...",query,sizeof(query)))
                selected = 0;

            struct Result
            {
                const char* title;
                const char* group;
                function<void()> run;
                int score;
            };
            vector<Result> results;
            auto lower = [](string value)
            {
                transform(value.begin(),value.end(),value.begin(),[](unsigned char c){ return static_cast<char>(tolower(c)); });
                return value;
            };
            const string term = lower(query);
            auto add = [&](const char* title, const char* group, function<void()> run, const char* aliases = "")
            {
                const string name = lower(title);
                const int score = name.starts_with(term) ? 0 : name.find(term) != string::npos ? 1 : 2;
                if (score < 2 || lower(string(group)+" "+aliases).find(term) != string::npos)
                    results.push_back({title,group,move(run),score});
            };
            if (scene_tools_available())
            {
                add(Viewport::IsComparing() ? "Close comparison" : "Compare with frozen frame","Viewport",Viewport::ToggleComparison,"compare before after lighting split");
                add("Presentation mode","Viewport   F11",Viewport::TogglePresentation,"cinematic fullscreen");
                add("Take screenshot","Capture",[]{ spartan::Renderer::Screenshot(); });
            }
            add("Performance overlay","Viewport   F7",Viewport::TogglePerformanceOverlay,"fps gpu profiler metrics");
            add("Browse worlds","World",[]{ GeneralWindows::SetVisibilityWorlds(true); });
#if !defined(__EMSCRIPTEN__)
            add("New project","Project",[]{ ProjectDialog::Show(); },"create");
            add("Open project","Project",[]{ ProjectDialog::Show(true); });
#endif
            editor->ForEachWidget([&](Widget* widget)
            {
                if (!widget->ShowInViewMenu() && widget->GetToolbarSlot().group == ToolbarGroup::None)
                    return;
                const auto group = widget->GetToolbarSlot().group;
                add(widget->GetTitle(),group == ToolbarGroup::None ? "Workspace" : buttons_toolbar::group_label(group),[widget]
                {
                    widget->SetVisible(true);
                    ImGui::SetWindowFocus(widget->GetTitle());
                });
            });
            stable_sort(results.begin(),results.end(),[](const Result& a,const Result& b){return a.score < b.score;});
            const int count = static_cast<int>(results.size());
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
                ++selected;
            if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
                --selected;
            if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f)
                selected += ImGui::GetIO().MouseWheel > 0.0f ? -1 : 1;
            selected = clamp(selected,0,max(0,count-1));
            const int rows = clamp(static_cast<int>((view->WorkSize.y*0.8f-ui::scaled(125))/ui::scaled(41)),1,8);
            const int first = max(0,selected-rows+1);
            int activate = -1;
            ImGui::Spacing();
            if (!count)
                ImGui::TextDisabled("No matches. Try a tool name or category.");
            for (int i=first; i<min(first+rows,count); ++i)
            {
                const auto& result = results[i];
                ImGui::PushID(i);
                const ImVec2 a = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton("##result",ImVec2(ImGui::GetContentRegionAvail().x,ui::scaled(36))))
                    activate = i;
                const ImVec2 b = ImGui::GetItemRectMax();
                auto* draw = ImGui::GetWindowDrawList();
                const bool hover = ImGui::IsItemHovered();
                if (hover)
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (selected == i || hover)
                    draw->AddRectFilled(a,b,ui::color(selected == i ? ui::alpha(style::color_accent_1,0.16f) : style::color_surface_hover),ui::scaled(5));
                const float y = IM_ROUND((a.y+b.y-ImGui::GetFontSize())*0.5f);
                const float inset = ui::scaled(12);
                const float right = b.x-inset-ImGui::CalcTextSize(result.group).x;
                draw->AddText(ImVec2(a.x+inset,y),ui::color(selected == i ? style::color_accent_1 : style::color_text),result.title);
                if (right > a.x+2*inset+ImGui::CalcTextSize(result.title).x)
                    draw->AddText(ImVec2(right,y),ui::color(style::color_text_muted),result.group);
                ImGui::PopID();
            }
            ImGui::Separator();
            ImGui::TextDisabled("%d %s    /    Up, Down to select    /    Enter to open    /    Esc to close", count, count == 1 ? "match" : "matches");
            if (count && (ImGui::IsKeyPressed(ImGuiKey_Enter,false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter,false)))
                activate = selected;
            if (ImGui::IsKeyPressed(ImGuiKey_Escape,false) || activate >= 0)
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            if (activate >= 0)
                results[activate].run();
        }
        ImGui::PopStyleVar(4);
    }

    namespace buttons_menu
    {
        // the soft color is popped before the menu's items are drawn, so only the label is affected
        bool begin_menu(const char* label)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, title_text_color());
            const bool open = ImGui::BeginMenu(label);
            ImGui::PopStyleColor();
            return open;
        }

        void file()
        {
            bool open_new_world_confirmation = false;
            const bool world_saving = spartan::World::IsSaving();
            if (begin_menu("File"))
            {
#if !defined(__EMSCRIPTEN__)
                if (ImGui::MenuItem("New Project..."))
                    ProjectDialog::Show();
                if (ImGui::MenuItem("Open Project..."))
                    ProjectDialog::Show(true);
                ImGui::Separator();
#endif
                if (
                    ImGui::MenuItem(
                        "New World",
                        nullptr,
                        false,
                        !world_saving
                    )
                )
                {
                    if (spartan::World::GetEntities().empty())
                    {
                        spartan::World::New();
                    }
                    else
                    {
                        open_new_world_confirmation = true;
                    }
                }

                ImGui::Separator();

                if (
                    ImGui::MenuItem(
                        "Open World...",
                        "Ctrl+O",
                        false,
                        !world_saving
                    )
                )
                {
                    windows::ShowWorldLoadDialog();
                }

                ImGui::Separator();

                if (
                    ImGui::MenuItem(
                        "Save",
                        "Ctrl+S",
                        false,
                        !world_saving
                    )
                )
                {
                    windows::SaveWorld();
                }

                if (
                    ImGui::MenuItem(
                        "Save As...",
                        "Ctrl+Shift+S",
                        false,
                        !world_saving
                    )
                )
                {
                    windows::ShowWorldSaveDialog();
                }

                ImGui::Separator();

                if (
                    ImGui::MenuItem(
                        "Export Package...",
                        nullptr,
                        false,
                        !world_saving
                    )
                )
                {
                    windows::ExportWorld();
                }

                if (ImGui::MenuItem("Build Game...", "Ctrl+Shift+B"))
                {
                    windows::ShowGameBuilder();
                }

                ImGui::EndMenu();
            }

            if (open_new_world_confirmation)
            {
                ImGui::OpenPopup("##new_world_confirmation");
            }
            ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            if (ImGui::BeginPopupModal("##new_world_confirmation", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
            {
                ImGui::TextUnformatted("Create a new world?");
                ImGui::TextDisabled("The current world will be cleared. Save it first if you need to keep your changes.");
                ImGui::Separator();

                if (ImGuiSp::button("Cancel", ImVec2(100.0f * spartan::Window::GetDpiScale(), 0.0f)))
                {
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGuiSp::button("Create New", ImVec2(100.0f * spartan::Window::GetDpiScale(), 0.0f)))
                {
                    spartan::World::New();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

        void edit()
        {
            if (begin_menu("Edit"))
            {
                if (ImGui::MenuItem("Undo", "Ctrl+Z"))
                {
                    spartan::CommandStack::Undo();
                }

                if (ImGui::MenuItem("Redo", "Ctrl+Y / Ctrl+Shift+Z"))
                {
                    spartan::CommandStack::Redo();
                }

                ImGui::EndMenu();
            }
        }

        void view()
        {
            if (begin_menu("View"))
            {
                if (ImGui::MenuItem("Find tool or command...", "Ctrl+K"))
                    palette_requested = true;
                if (ImGui::MenuItem("Compare with frozen frame", "Ctrl+Shift+C", Viewport::IsComparing(), scene_tools_available()))
                    Viewport::ToggleComparison();
                if (ImGui::MenuItem("Presentation mode", "F11", false, scene_tools_available()))
                    Viewport::TogglePresentation();
                ImGui::Separator();
                if (ImGui::MenuItem("Reset workspace layout"))
                {
                    editor_layout::reset();
                }
                ImGui::Separator();
                bool* controls_visible = GeneralWindows::GetVisibilityWindowControls();
                if (ImGui::MenuItem("Controls", "Ctrl+P", *controls_visible))
                {
                    *controls_visible = !*controls_visible;
                }

                if (ImGui::BeginMenu("Widgets"))
                {
                    editor->ForEachWidget([](Widget* widget)
                    {
                        if (widget->ShowInViewMenu())
                        {
                            menu_entry(widget);
                        }
                    });

                    ImGui::EndMenu();
                }

                if (ImGui::BeginMenu("Developer"))
                {
                    ImGui::MenuItem("Metrics", nullptr, &show_imgui_metrics_window);
                    ImGui::MenuItem("Style", nullptr, &show_imgui_style_window);
#if defined(DEBUG) || defined(DEVELOPMENT)
                    ImGui::MenuItem("Demo", nullptr, &show_imgui_demo_window);
#endif

                    ImGui::EndMenu();
                }

                ImGui::EndMenu();
            }
        }

        void help()
        {
            if (begin_menu("Help"))
            {
                if (Documentation* documentation = editor->GetWidget<Documentation>())
                {
                    bool& documentation_visible = documentation->GetVisible();
                    if (ImGui::MenuItem("Documentation", "F1", documentation_visible))
                    {
                        documentation_visible = !documentation_visible;
                    }
                    ImGui::Separator();
                }

                bool* about_visible = GeneralWindows::GetVisibilityWindowAbout();
                if (ImGui::MenuItem("About", nullptr, *about_visible))
                {
                    *about_visible = !*about_visible;
                }

                if (ImGui::MenuItem("Sponsor", nullptr, nullptr))
                {
                    spartan::FileSystem::OpenUrl("https://github.com/sponsors/PanosK92");
                }

                if (ImGui::MenuItem("Contributing", nullptr, nullptr))
                {
                    spartan::FileSystem::OpenUrl("https://github.com/PanosK92/SpartanEngine/wiki/Contributing");
                }

                if (ImGui::MenuItem("Perks of a contributor", nullptr, nullptr))
                {
                    spartan::FileSystem::OpenUrl("https://github.com/PanosK92/SpartanEngine/wiki/Perks-of-a-contributor");
                }

                if (ImGui::MenuItem("Report a bug", nullptr, nullptr))
                {
                    spartan::FileSystem::OpenUrl("https://github.com/PanosK92/SpartanEngine/issues/new/choose");
                }

                if (ImGui::MenuItem("Join the Discord server", nullptr, nullptr))
                {
                    spartan::FileSystem::OpenUrl("https://discord.gg/TG5r2BS");
                }

                ImGui::EndMenu();
            }
        }
    }

    // forward declaration for buttons_titlebar
    namespace buttons_titlebar { float get_total_width(); }

    // a short divider centered on the title bar, x is relative to the window
    void draw_title_separator(const float x, const float menubar_height)
    {
        const float dpi      = spartan::Window::GetDpiScale();
        const float height   = 20.0f * dpi;
        const float width    = max(1.0f, IM_ROUND(dpi));
        const ImVec2 window  = ImGui::GetWindowPos();
        const float line_x   = IM_ROUND(window.x + x);
        const float center_y = window.y + menubar_height * 0.5f;
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(line_x, IM_ROUND(center_y - height * 0.5f)), ImVec2(line_x + width, IM_ROUND(center_y + height * 0.5f)), ImGui::EditorUi::color(ImGui::EditorUi::alpha(ImGui::Style::color_text, 0.22f)));
    }

    namespace buttons_toolbar
    {
        float button_size = 18.0f;
        vector<Widget*> widgets;

        float dpi()
        {
            return spartan::Window::GetDpiScale();
        }

        ImVec4 with_alpha(const ImVec4& color, float alpha)
        {
            return ImVec4(color.x, color.y, color.z, alpha);
        }

        float group_padding_x()
        {
            return 0.0f;
        }

        float group_gap()
        {
            return 18.0f * dpi();
        }

        float button_gap()
        {
            return 3.0f * dpi();
        }

        float group_rounding()
        {
            return 4.0f * dpi();
        }

        float tool_icon_size()
        {
            return button_size * dpi();
        }

        ImVec2 tool_padding()
        {
            return ImVec2(6.0f * dpi(), 6.0f * dpi());
        }

        float tool_button_width()
        {
            return tool_icon_size() + tool_padding().x * 2.0f;
        }

        float tool_button_height()
        {
            return tool_icon_size() + tool_padding().y * 2.0f;
        }

        float tool_row_y(float menubar_height)
        {
            return IM_ROUND(menubar_height - tool_button_height() - dpi());
        }

        const char* group_label(ToolbarGroup group)
        {
            switch (group)
            {
                case ToolbarGroup::World:       return "WORLD";
                case ToolbarGroup::Rendering:   return "RENDERING";
                case ToolbarGroup::Authoring:   return "AUTHORING";
                case ToolbarGroup::Diagnostics: return "DIAGNOSTICS";
                case ToolbarGroup::Project:     return "PROJECT";
                default:                        return "";
            }
        }

        void draw_group_label(const char* label, float x, float width, float menubar_height)
        {
            const float size     = 10.0f * dpi();
            const float tracking = size * 0.10f;
            const float text_w   = ImGui::EditorUi::calc_text_tracked(label, tracking, Editor::font_bold, size);
            const ImVec2 origin  = ImGui::GetWindowPos();
            const ImVec2 pos(IM_ROUND(origin.x + x + (width - text_w) * 0.5f),
                             IM_ROUND(origin.y + (tool_row_y(menubar_height) - size) * 0.5f));
            const ImVec4 tint = ImGui::Style::lerp(ImGui::Style::color_text_faint, ImGui::Style::color_text_muted, 0.55f);
            ImGui::EditorUi::draw_text_tracked(ImGui::GetWindowDrawList(), pos, ImGui::EditorUi::color(tint), label, tracking, Editor::font_bold, size);
        }

        ImVec2 transport_padding()
        {
            return ImVec2(11.0f * dpi(), 5.0f * dpi());
        }

        float transport_icon_size()
        {
            return 20.0f * dpi();
        }

        float transport_button_width()
        {
            return transport_icon_size() + transport_padding().x * 2.0f;
        }

        float transport_button_height()
        {
            return transport_icon_size() + transport_padding().y * 2.0f;
        }

        float transport_inset()
        {
            return 3.0f * dpi();
        }

        float get_transport_width()
        {
            return transport_inset() * 2.0f + transport_button_width() * 2.0f + button_gap();
        }

        float icon_group_width(const float button_count)
        {
            if (button_count <= 0.0f)
            {
                return 0.0f;
            }

            return group_padding_x() * 2.0f + button_count * tool_button_width() + (button_count - 1.0f) * button_gap();
        }

        float snap_group_width()
        {
            // w/e/r/t + local/world + snap = 6 buttons
            return icon_group_width(6.0f);
        }

        // Worlds is the fixed first button, followed by the registered panels.
        bool starts_group(size_t index)
        {
            const ToolbarGroup previous = index == 0 ? ToolbarGroup::World : widgets[index - 1]->GetToolbarSlot().group;
            return widgets[index]->GetToolbarSlot().group != previous;
        }

        float panel_group_width(size_t visible_widget_count = widgets.size(), bool show_overflow = false)
        {
            float width = icon_group_width(1.0f + static_cast<float>(visible_widget_count));
            // the last slot is the overflow menu, or the mcp switch when every panel fits
            width += (show_overflow ? group_gap() : button_gap()) + tool_button_width();
            for (size_t i = 0; i < visible_widget_count; ++i)
            {
                if (starts_group(i))
                    width += group_gap() - button_gap();
            }
            return width;
        }

        float capture_group_width()
        {
#if defined(_WIN32)
            return icon_group_width(3);
#else
            return icon_group_width(2);
#endif
        }

        float get_right_toolbar_width(size_t visible_widget_count = widgets.size(), bool show_overflow = false)
        {
            return snap_group_width() + capture_group_width() + panel_group_width(visible_widget_count, show_overflow) + group_gap() * 2.0f;
        }

        float get_right_toolbar_start(float menubar_width, size_t visible_widget_count = widgets.size(), bool show_overflow = false)
        {
            return max(0.0f, menubar_width - get_right_toolbar_width(visible_widget_count, show_overflow) - buttons_titlebar::get_total_width());
        }

        float centered_y(float menubar_height, float height)
        {
            return max(0.0f, (menubar_height - height) * 0.5f);
        }

        // the accent is pulled toward the muted text so active tools read as lit, not neon
        ImVec4 active_tint()
        {
            return ImGui::Style::lerp(ImGui::Style::color_accent_1, ImGui::Style::color_text_muted, 0.35f);
        }

        ImVec4 idle_tint()
        {
            return ImGui::Style::color_text_muted;
        }

        void push_button_colors(bool is_active)
        {
            const ImVec4 accent = ImGui::Style::color_accent_1;
            if (is_active)
            {
                ImGui::PushStyleColor(ImGuiCol_Button,        with_alpha(accent, 0.09f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, with_alpha(accent, 0.15f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive,  with_alpha(accent, 0.21f));
            }
            else
            {
                ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, with_alpha(ImGui::Style::color_text, 0.06f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive,  with_alpha(ImGui::Style::color_text, 0.10f));
            }
        }

        void toolbar_button(spartan::IconType icon_type, const char* tooltip_text, bool (*get_visibility)(Widget*), void (*on_press)(Widget*), Widget* widget = nullptr, float cursor_pos_x = -1.0f)
        {
            const bool is_active = get_visibility(widget);

            if (cursor_pos_x >= 0.0f)
            {
                ImGui::SetCursorPosX(cursor_pos_x);
            }

            ImGui::SetCursorPosY(tool_row_y(ImGui::GetWindowHeight()));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, tool_padding());
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, group_rounding());
            push_button_colors(is_active);

            const ImVec4 tint = is_active
                ? active_tint()
                : idle_tint();

            // image_button derives its id from the icon type, so two buttons sharing an icon share
            // an id, the tooltip is unique per button and makes the id unique whatever the icon is
            ImGui::PushID(tooltip_text);
            if (ImGuiSp::image_button(icon_type, spartan::math::Vector2(tool_icon_size(), tool_icon_size()), false, tint))
            {
                on_press(widget);
            }
            ImGui::PopID();


            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar(2);
            ImGuiSp::tooltip(tooltip_text);
        }

        void toggle_playing()
        {
            spartan::Engine::ToggleFlag(spartan::EngineMode::Playing);

            if (spartan::Engine::IsFlagSet(spartan::EngineMode::Playing))
            {
                ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
            }
            else
            {
                ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
            }
        }

        void toggle_paused()
        {
            spartan::Engine::ToggleFlag(spartan::EngineMode::Paused);
        }

        void draw_gizmo_mode_button(
            float menubar_height,
            float cursor_pos_x,
            const char* label,
            bool active,
            const char* tooltip,
            ::TransformGizmo::Operation op
        )
        {
            ImGui::SetCursorPosX(cursor_pos_x);
            ImGui::SetCursorPosY(tool_row_y(menubar_height));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, tool_padding());
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, group_rounding());
            push_button_colors(active);
            ImGui::PushStyleColor(ImGuiCol_Text, active ? active_tint() : title_text_color());
            ImGui::PushFont(Editor::font_bold, ImGui::GetFontSize() * 1.2f);

            if (ImGui::Button(label, ImVec2(tool_button_width(), tool_button_height())))
            {
                ImGui::TransformGizmo::set_operation(op);
            }

            ImGui::PopFont();
            ImGui::PopStyleColor();


            ImGuiSp::tooltip(tooltip);
            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar(2);
        }

        void draw_space_button(float menubar_height, float cursor_pos_x)
        {
            const bool is_world = ImGui::TransformGizmo::space() == ::TransformGizmo::Space::World;
            ImGui::SetCursorPosX(cursor_pos_x);
            ImGui::SetCursorPosY(tool_row_y(menubar_height));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, tool_padding());
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, group_rounding());
            push_button_colors(false);
            ImGui::PushStyleColor(ImGuiCol_Text, title_text_color());
            ImGui::PushFont(Editor::font_bold, ImGui::GetFontSize() * 0.9f);

            if (ImGui::Button(is_world ? "WLD" : "LOC", ImVec2(tool_button_width(), tool_button_height())))
            {
                ImGui::TransformGizmo::toggle_space();
            }

            ImGui::PopFont();
            ImGui::PopStyleColor();
            ImGuiSp::tooltip(is_world ? "World space (X)" : "Local space (X)");
            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar(2);
        }

        void draw_snap_button(float menubar_height, float cursor_pos_x)
        {
            bool snap_enabled = spartan::cvar_transform_snap.GetValueAs<bool>();

            ImGui::SetCursorPosX(cursor_pos_x);
            ImGui::SetCursorPosY(tool_row_y(menubar_height));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, tool_padding());
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, group_rounding());
            push_button_colors(snap_enabled);

            const ImVec4 tint = snap_enabled
                ? active_tint()
                : idle_tint();
            if (ImGuiSp::image_button(spartan::IconType::Snap, spartan::math::Vector2(tool_icon_size(), tool_icon_size()), false, tint))
            {
                spartan::ConsoleRegistry::Get().SetValueFromString("r.transform_snap", snap_enabled ? "0" : "1");
            }


            ImGuiSp::tooltip(snap_enabled ? "Disable transform snapping" : "Enable transform snapping");

            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar(2);
        }

        void draw_transform_group(float menubar_height, float cursor_pos_x)
        {
            const float width = snap_group_width();

            float button_x = cursor_pos_x + group_padding_x();
            const ::TransformGizmo::Operation op = ImGui::TransformGizmo::operation();

            draw_gizmo_mode_button(menubar_height, button_x, "W", op == ::TransformGizmo::Operation::Translate, "Translate (W)", ::TransformGizmo::Operation::Translate);
            button_x += tool_button_width() + button_gap();

            draw_gizmo_mode_button(menubar_height, button_x, "E", op == ::TransformGizmo::Operation::Rotate, "Rotate (E)", ::TransformGizmo::Operation::Rotate);
            button_x += tool_button_width() + button_gap();

            draw_gizmo_mode_button(menubar_height, button_x, "R", op == ::TransformGizmo::Operation::Scale, "Scale (R)", ::TransformGizmo::Operation::Scale);
            button_x += tool_button_width() + button_gap();

            draw_gizmo_mode_button(menubar_height, button_x, "T", op == ::TransformGizmo::Operation::Universal, "Universal (T)", ::TransformGizmo::Operation::Universal);
            button_x += tool_button_width() + button_gap();

            draw_space_button(menubar_height, button_x);
            button_x += tool_button_width() + button_gap();

            draw_snap_button(menubar_height, button_x);
        }

        void toggle_mcp()
        {
            if (spartan::McpServer::IsRunning())
            {
                spartan::McpServer::Shutdown();
            }
            else
            {
                spartan::McpServer::Start(spartan::McpServer::GetPort());
            }
        }

        void draw_mcp_button(float menubar_height, float cursor_pos_x)
        {
            const bool is_running = spartan::McpServer::IsRunning();

            ImGui::SetCursorPosX(cursor_pos_x);
            ImGui::SetCursorPosY(tool_row_y(menubar_height));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, tool_padding());
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, group_rounding());
            push_button_colors(is_running);

            const ImVec4 tint = is_running ? active_tint() : idle_tint();
            if (ImGuiSp::image_button(spartan::IconType::Mcp, spartan::math::Vector2(tool_icon_size(), tool_icon_size()), false, tint))
            {
                toggle_mcp();
            }

            const string address = "127.0.0.1:" + to_string(spartan::McpServer::GetPort());
            const string tooltip = is_running ? "Stop MCP\nListening on " + address : "Start MCP on " + address + "\nLets AI agents control the editor";
            ImGuiSp::tooltip(tooltip.c_str());

            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar(2);
        }

        bool draw_pause_button(float menubar_height, bool is_playing, bool is_active)
        {
            ImGui::SetCursorPosY(
                centered_y(
                    menubar_height,
                    transport_button_height()
                )
            );
            ImGui::PushStyleVar(
                ImGuiStyleVar_FramePadding,
                transport_padding()
            );
            ImGui::PushStyleVar(
                ImGuiStyleVar_FrameRounding,
                transport_button_height() * 0.5f
            );
            push_button_colors(false);
            if (is_active)
            {
                ImGui::PopStyleColor();
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::EditorUi::alpha(ImGui::Style::color_warning, 0.14f));
            }

            ImVec4 tint = is_active
                ? ImGui::Style::color_warning
                : ImGui::Style::color_text_muted;
            if (!is_playing)
            {
                tint.w = 0.45f;
            }

            ImGui::BeginDisabled(!is_playing);
            const bool pressed = ImGuiSp::image_button(
                spartan::IconType::Pause,
                spartan::math::Vector2(
                    transport_icon_size(),
                    transport_icon_size()
                ),
                false,
                tint
            );
            ImGui::EndDisabled();

            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar(2);
            ImGuiSp::tooltip(is_active ? "Resume (F6)" : "Pause (F6)");
            return pressed;
        }

        void draw_transport_group(float menubar_height, float cursor_pos_x)
        {
            const bool is_playing = spartan::Engine::IsFlagSet(spartan::EngineMode::Playing);
            const bool is_paused  = spartan::Engine::IsFlagSet(spartan::EngineMode::Paused);
            const bool is_live    = is_playing && !is_paused;

            // the capsule is the one lit object on the bar, it glows while the simulation runs
            {
                const float scale      = dpi();
                const float height     = transport_button_height() + transport_inset() * 2.0f;
                const ImVec2 window    = ImGui::GetWindowPos();
                const ImVec2 min_pos   = ImVec2(IM_ROUND(window.x + cursor_pos_x), IM_ROUND(window.y + (menubar_height - height) * 0.5f));
                const ImVec2 max_pos   = ImVec2(IM_ROUND(min_pos.x + get_transport_width()), IM_ROUND(min_pos.y + height));
                const float rounding   = height * 0.5f;
                const float live       = ImGui::EditorUi::animate(ImGui::GetID("##transport_live"), is_live ? 1.0f : 0.0f, 8.0f);
                const float held       = is_paused ? 1.0f : live;
                const ImVec4 signal    = is_paused ? ImGui::Style::color_warning : active_tint();
                ImDrawList* draw_list  = ImGui::GetWindowDrawList();
                const float breathe    = live > 0.01f ? 0.85f + 0.15f * sinf(static_cast<float>(ImGui::GetTime()) * 3.0f) : 1.0f;
                if (held > 0.01f)
                {
                    ImGui::EditorUi::draw_glow(draw_list, min_pos, max_pos, signal, rounding, 12.0f * scale, 0.6f * held * breathe);
                }
                draw_list->AddRectFilled(min_pos, max_pos, ImGui::EditorUi::color(ImGui::Style::lerp(ImGui::EditorUi::alpha(ImGui::Style::color_text, 0.05f), ImGui::EditorUi::alpha(signal, 0.10f), held)), rounding);
                if (held > 0.01f)
                {
                    draw_list->AddRect(min_pos, max_pos, ImGui::EditorUi::color(ImGui::EditorUi::alpha(signal, 0.45f * held)), rounding, max(1.0f, scale));
                }
            }

            float button_x = cursor_pos_x + transport_inset();
            ImGui::SetCursorPosX(button_x);
            ImGui::SetCursorPosY(centered_y(menubar_height, transport_button_height()));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, transport_padding());
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, transport_button_height() * 0.5f);
            push_button_colors(is_live);

            const ImVec4 play_tint = is_live ? active_tint() : title_text_color();
            if (ImGuiSp::image_button(spartan::IconType::Play, spartan::math::Vector2(transport_icon_size(), transport_icon_size()), false, play_tint))
            {
                toggle_playing();
            }
            ImGuiSp::tooltip(is_playing ? "Stop (F5)" : "Play (F5)");

            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar(2);

            ImGui::SameLine(0, button_gap());
            if (draw_pause_button(menubar_height, is_playing, is_paused))
            {
                toggle_paused();
            }
        }

        void draw_panel_menu(size_t first, bool follows_worlds)
        {
            for (size_t i = first; i < widgets.size(); ++i)
            {
                if (starts_group(i))
                {
                    if (i != first || follows_worlds)
                        ImGui::Separator();
                    ImGui::TextDisabled("%s", group_label(widgets[i]->GetToolbarSlot().group));
                }
                menu_entry(widgets[i]);
            }
            if (ImGui::MenuItem("MCP server", nullptr, spartan::McpServer::IsRunning()))
            {
                toggle_mcp();
            }
        }

        void draw_overflow_button(float menubar_height, size_t first_hidden_widget)
        {
            bool has_active_widget = false;
            for (size_t i = first_hidden_widget; i < widgets.size(); i++)
            {
                has_active_widget |= widgets[i]->GetVisible();
            }

            ImGui::SetCursorPosY(tool_row_y(menubar_height));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, group_rounding());
            push_button_colors(has_active_widget);

            if (ImGui::Button("...", ImVec2(tool_button_width(), tool_button_height())))
            {
                ImGui::OpenPopup("##toolbar_overflow");
            }


            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar();
            ImGuiSp::tooltip("More tools");

            if (ImGui::BeginPopup("##toolbar_overflow"))
            {
                draw_panel_menu(first_hidden_widget, false);
                ImGui::EndPopup();
            }
        }

        void draw_right_groups(float menubar_height, float cursor_pos_x, size_t visible_widget_count, bool show_overflow)
        {
            float group_x = cursor_pos_x;

            {
                draw_group_label("TRANSFORM", group_x, snap_group_width(), menubar_height);
                draw_transform_group(menubar_height, group_x);
                group_x += snap_group_width() + group_gap();
            }

            {
                const float width = capture_group_width();
                draw_group_label("CAPTURE", group_x, width, menubar_height);
                draw_title_separator(group_x - group_gap() * 0.5f, menubar_height);

                static auto screenshot_visible = [](Widget*) { return false; };
                static auto screenshot_press   = [](Widget*) { spartan::Renderer::Screenshot(); };
                toolbar_button(spartan::IconType::Screenshot, "Screenshot", screenshot_visible, screenshot_press, nullptr, group_x + group_padding_x());

#if defined(_WIN32)
                ImGui::SameLine(0, button_gap());
                toolbar_button(spartan::IconType::Camera, "Video Recorder\nF9  Start or stop\nF10  Pause or resume\nF8  Mark moment", [](Widget* w) { return w->GetVisible(); },
                    [](Widget* w) { w->SetVisible(!w->GetVisible()); }, editor->GetWidget<VideoRecorder>());
#endif
                ImGui::SameLine(0, button_gap());

                static auto renderdoc_visible = [](Widget*)
                {
                    return spartan::cvar_debug_renderdoc.GetValue();
                };
                static auto renderdoc_press   = [](Widget*)
                {
                    if (spartan::cvar_debug_renderdoc.GetValue())
                    {
                        spartan::RenderDoc::FrameCapture();
                    }
                    else
                    {
                        SP_LOG_WARNING("%s is disabled. To enable, set \"debug_renderdoc\" to \"true\" in spartan.xml and restart", spartan::RenderDoc::GetCaptureName());
                    }
                };
                toolbar_button(spartan::IconType::RenderDoc, spartan::RenderDoc::GetCaptureName(), renderdoc_visible, renderdoc_press, nullptr);

                group_x += width + group_gap();
            }

            {
                draw_title_separator(group_x - group_gap() * 0.5f, menubar_height);

                static auto world_visible = [](Widget*) { return GeneralWindows::GetVisibilityWorlds(); };
                static auto world_press   = [](Widget*) { GeneralWindows::SetVisibilityWorlds(!GeneralWindows::GetVisibilityWorlds()); };
                toolbar_button(spartan::IconType::World, "Worlds", world_visible, world_press, nullptr, group_x + group_padding_x());

                ToolbarGroup group = ToolbarGroup::World;
                float x = group_x + group_padding_x();
                for (size_t i = 0; i < visible_widget_count; ++i)
                {
                    x += tool_button_width();
                    if (starts_group(i))
                    {
                        draw_group_label(group_label(group), group_x, x - group_x, menubar_height);
                        draw_title_separator(x + group_gap() * 0.5f, menubar_height);
                        x += group_gap();
                        group_x = x;
                        group = widgets[i]->GetToolbarSlot().group;
                    }
                    else
                    {
                        x += button_gap();
                    }

                    Widget* widget = widgets[i];
                    const auto icon = static_cast<spartan::IconType>(widget->GetToolbarIcon());

                    static auto is_visible = [](Widget* w) { return w->GetVisible(); };
                    static auto toggle     = [](Widget* w) { w->SetVisible(!w->GetVisible()); };
                    toolbar_button(icon, widget->GetTitle(), is_visible, toggle, widget, x);
                }

                x += tool_button_width();
                if (!show_overflow)
                {
                    x += button_gap();
                    draw_mcp_button(menubar_height, x);
                    x += tool_button_width();
                }
                draw_group_label(group_label(group), group_x, x - group_x, menubar_height);
                if (show_overflow)
                {
                    draw_title_separator(x + group_gap() * 0.5f, menubar_height);
                    x += group_gap();
                    draw_group_label("MORE", x, tool_button_width(), menubar_height);
                    ImGui::SetCursorPosX(x);
                    draw_overflow_button(menubar_height, visible_widget_count);
                }
            }
        }

        void draw_compact_tools(float menubar_height, float cursor_pos_x)
        {
            ImGui::SetCursorPos(ImVec2(cursor_pos_x, centered_y(menubar_height, tool_button_height())));
            if (ImGui::Button("Tools", ImVec2(64.0f * dpi(), tool_button_height())))
            {
                ImGui::OpenPopup("##compact_tools");
            }
            if (ImGui::BeginPopup("##compact_tools"))
            {
                ImGui::TextDisabled("TRANSFORM");
                const auto operation = ImGui::TransformGizmo::operation();
                if (ImGui::MenuItem("Translate", "W", operation == ::TransformGizmo::Operation::Translate))
                    ImGui::TransformGizmo::set_operation(::TransformGizmo::Operation::Translate);
                if (ImGui::MenuItem("Rotate", "E", operation == ::TransformGizmo::Operation::Rotate))
                    ImGui::TransformGizmo::set_operation(::TransformGizmo::Operation::Rotate);
                if (ImGui::MenuItem("Scale", "R", operation == ::TransformGizmo::Operation::Scale))
                    ImGui::TransformGizmo::set_operation(::TransformGizmo::Operation::Scale);
                if (ImGui::MenuItem("Universal", "T", operation == ::TransformGizmo::Operation::Universal))
                    ImGui::TransformGizmo::set_operation(::TransformGizmo::Operation::Universal);
                if (ImGui::MenuItem("World space", "X", ImGui::TransformGizmo::space() == ::TransformGizmo::Space::World))
                    ImGui::TransformGizmo::toggle_space();
                const bool snap = spartan::cvar_transform_snap.GetValueAs<bool>();
                if (ImGui::MenuItem("Transform snapping", nullptr, snap))
                    spartan::ConsoleRegistry::Get().SetValueFromString("r.transform_snap", snap ? "0" : "1");
                ImGui::Separator();
                ImGui::TextDisabled("WORLD");
                if (ImGui::MenuItem("Worlds", nullptr, GeneralWindows::GetVisibilityWorlds()))
                    GeneralWindows::SetVisibilityWorlds(!GeneralWindows::GetVisibilityWorlds());
                draw_panel_menu(0, true);
                ImGui::Separator();
                ImGui::TextDisabled("CAPTURE");
                if (ImGui::MenuItem("Screenshot"))
                    spartan::Renderer::Screenshot();
#if defined(_WIN32)
                menu_entry(editor->GetWidget<VideoRecorder>());
#endif
                if (ImGui::MenuItem(spartan::RenderDoc::GetCaptureName(), nullptr, false, spartan::cvar_debug_renderdoc.GetValue()))
                    spartan::RenderDoc::FrameCapture();
                ImGui::EndPopup();
            }
        }

        void tick(float menubar_height, float left_content_end_x)
        {
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            const float size_avail_x      = viewport->Size.x;
            const float transport_width  = get_transport_width();
            const float transport_min_x  = left_content_end_x + group_gap();
            size_t visible_widget_count  = widgets.size();
            bool show_overflow            = false;
            float right_start_x           = 0.0f;

            while (true)
            {
                show_overflow = visible_widget_count < widgets.size();
                right_start_x = get_right_toolbar_start(size_avail_x, visible_widget_count, show_overflow);
                if (transport_min_x + transport_width + group_gap() <= right_start_x || visible_widget_count == 0)
                {
                    break;
                }
                // Keep the label centered over a complete group as the window narrows.
                do
                {
                    --visible_widget_count;
                } while (visible_widget_count > 0 && !starts_group(visible_widget_count));
            }

            const float transport_max_x  = right_start_x - transport_width - group_gap();
            if (transport_min_x > transport_max_x || (show_overflow && visible_widget_count == 0))
            {
                draw_transport_group(menubar_height, transport_min_x);
                draw_compact_tools(menubar_height, transport_min_x + transport_width + group_gap());
                titlebar_interactive_spans.emplace_back(transport_min_x, transport_min_x + transport_width + group_gap() + 64.0f * dpi());
                return;
            }
            float transport_pos_x        = (size_avail_x - transport_width) * 0.5f;

            if (transport_min_x <= transport_max_x)
            {
                transport_pos_x = max(transport_min_x, min(transport_pos_x, transport_max_x));
            }
            else
            {
                transport_pos_x = transport_min_x;
            }

            draw_transport_group(menubar_height, transport_pos_x);
            draw_right_groups(menubar_height, right_start_x, visible_widget_count, show_overflow);
            titlebar_interactive_spans.emplace_back(transport_pos_x, transport_pos_x + transport_width);
            titlebar_interactive_spans.emplace_back(right_start_x, size_avail_x);
        }
    }

    // window buttons: minimize, maximize, close for custom title bar
    namespace buttons_titlebar
    {
        const float icon_size_base     = 12.0f;  // base icon size
        const float button_padding_x   = 18.0f;  // horizontal padding around each button
        const float button_padding_y   = 8.0f;   // vertical padding
        const float separator_gap      = 20.0f;  // gap between toolbar and window controls

        float get_total_width()
        {
            // 3 buttons width + separator gap + margin
            float dpi = spartan::Window::GetDpiScale();
            float margin = 2.0f;
            return (3.0f * (icon_size_base + button_padding_x * 2.0f) + separator_gap + margin) * dpi;
        }

        void tick(float menubar_height)
        {
            const float dpi = spartan::Window::GetDpiScale();

            const float icon_size_scaled = icon_size_base * dpi;
            const float button_width     = icon_size_scaled + button_padding_x * 2.0f * dpi;
            const spartan::math::Vector2 icon_size = spartan::math::Vector2(icon_size_scaled, icon_size_scaled);

            // calculate vertical centering
            const float button_height = icon_size_scaled + button_padding_y * 2.0f * dpi;
            const float offset_y = (menubar_height - button_height) * 0.5f;

            // position first button - use window width and account for small margin
            const float window_width = ImGui::GetWindowWidth();
            const float margin = 2.0f * dpi;  // small margin from edge
            float start_x = window_width - (3.0f * button_width) - margin;
            draw_title_separator(start_x - separator_gap * 0.5f * dpi, menubar_height);
            ImGui::SetCursorPosX(start_x);
            ImGui::SetCursorPosY(offset_y);

            // minimize button
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(
                ImGuiCol_ButtonHovered,
                ImGui::Style::color_surface_hover
            );
            ImGui::PushStyleColor(
                ImGuiCol_ButtonActive,
                ImGui::Style::color_surface_active
            );
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(button_padding_x * dpi, button_padding_y * dpi));

            if (ImGuiSp::image_button(spartan::IconType::Minimize, icon_size, false, title_text_color()))
            {
                spartan::Window::Minimize();
            }
            ImGuiSp::tooltip("Minimize");

            ImGui::SameLine(0, 0);
            ImGui::SetCursorPosY(offset_y);

            // maximize/restore button
            if (ImGuiSp::image_button(spartan::IconType::Maximize, icon_size, false, title_text_color()))
            {
                spartan::Window::Maximize();
            }
            ImGuiSp::tooltip(spartan::Window::IsMaximized() ? "Restore" : "Maximize");

            ImGui::PopStyleColor(3);

            ImGui::SameLine(0, 0);
            ImGui::SetCursorPosY(offset_y);

            // close button with red hover
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.75f, 0.12f, 0.12f, 0.92f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.62f, 0.08f, 0.08f, 1.0f));

            if (ImGuiSp::image_button(spartan::IconType::X, icon_size, false, title_text_color()))
            {
                spartan::Window::Close();
            }
            ImGuiSp::tooltip("Close");

            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar();
        }
    }
}

void MenuBar::Initialize(Editor* _editor)
{
    editor      = _editor;
    file_dialog = make_unique<FileDialog>(true, FileDialog_Type_FileSelection, FileDialog_Op_Open, FileDialog_Filter_World);

    auto& toolbar = buttons_toolbar::widgets;
    editor->ForEachWidget([&toolbar](Widget* widget)
    {
        if (widget->GetToolbarSlot().group != ToolbarGroup::None)
            toolbar.push_back(widget);
    });
    stable_sort(toolbar.begin(), toolbar.end(), [](Widget* a, Widget* b)
    {
        const ToolbarSlot lhs = a->GetToolbarSlot();
        const ToolbarSlot rhs = b->GetToolbarSlot();
        return lhs.group != rhs.group ? lhs.group < rhs.group : lhs.order < rhs.order;
    });

    spartan::Engine::SetFlag(spartan::EngineMode::Playing, false);
}

void MenuBar::Shutdown()
{
    file_dialog.reset();
    buttons_toolbar::widgets.clear();
    editor = nullptr;
}

void MenuBar::Tick()
{
    if (!ImGuiSp::editor_shortcuts_blocked() && !ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopup))
    {
        if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_K,false))
            palette_requested = true;
        if (scene_tools_available())
        {
            if (ImGui::IsKeyPressed(ImGuiKey_F11,false))
                Viewport::TogglePresentation();
            if (ImGui::GetIO().KeyCtrl && ImGui::GetIO().KeyShift && ImGui::IsKeyPressed(ImGuiKey_C,false))
                Viewport::ToggleComparison();
        }
    }

    // Global history shortcuts also work when the hierarchy window is closed.
    if (ImGui::GetIO().KeyCtrl && !ImGuiSp::editor_shortcuts_blocked() && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        if (ImGui::IsKeyPressed(ImGuiKey_Y, false) || (ImGui::GetIO().KeyShift && ImGui::IsKeyPressed(ImGuiKey_Z, false)))
            spartan::CommandStack::Redo();
        else if (ImGui::IsKeyPressed(ImGuiKey_Z, false))
            spartan::CommandStack::Undo();
    }

    // keyboard shortcuts
    {
        const bool keyboard_captured = ImGui::GetIO().WantTextInput || ImGui::GetIO().WantCaptureKeyboard;
        if (!keyboard_captured)
        {
            if (ImGui::IsKeyPressed(ImGuiKey_F5, false))
            {
                buttons_toolbar::toggle_playing();
            }

            if (ImGui::IsKeyPressed(ImGuiKey_F6, false))
            {
                buttons_toolbar::toggle_paused();
            }

            if (ImGui::IsKeyPressed(ImGuiKey_F7, false))
            {
                Viewport::TogglePerformanceOverlay();
            }

            const bool ctrl  = ImGui::GetIO().KeyCtrl;
            const bool shift = ImGui::GetIO().KeyShift;
            if (ctrl && ImGui::IsKeyPressed(ImGuiKey_O, false) && !ImGuiSp::editor_shortcuts_blocked())
            {
                windows::ShowWorldLoadDialog();
            }

            if (ctrl && shift && ImGui::IsKeyPressed(ImGuiKey_B, false) && !ImGuiSp::editor_shortcuts_blocked())
            {
                windows::ShowGameBuilder();
            }

            if (ctrl && ImGui::IsKeyPressed(ImGuiKey_S, false) && !ImGuiSp::editor_shortcuts_blocked())
            {
                if (shift)
                {
                    windows::ShowWorldSaveDialog();
                }
                else
                {
                    windows::SaveWorld();
                }
            }
        }
    }

    // menu bar
    {
        ImGuiStyle& style = ImGui::GetStyle();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(style.FramePadding.x, GetPaddingY() * spartan::Window::GetDpiScale()));

        if (ImGui::BeginMainMenuBar())
        {
            float menubar_height = ImGui::GetWindowHeight();

            // configure hit test regions for custom title bar
            spartan::Window::SetTitleBarHeight(menubar_height);
            spartan::Window::SetTitleBarButtonWidth(buttons_titlebar::get_total_width());

            // layout values
            float dpi              = spartan::Window::GetDpiScale();
            float icon_size        = 16.0f * dpi;
            float frame_padding_y  = ImGui::GetStyle().FramePadding.y;
            float text_height      = ImGui::GetTextLineHeight();
            float menu_item_height = text_height + frame_padding_y * 2.0f;
            float menu_y           = (menubar_height - menu_item_height) * 0.5f;
            float icon_y           = IM_ROUND((menubar_height - icon_size) * 0.5f + 0.5f);
            // logo
            ImGui::SetCursorPosX(14.0f * dpi);
            ImGui::SetCursorPosY(icon_y);
            const spartan::Icon& logo = spartan::ResourceCache::GetIcon(spartan::IconType::Logo);
            if (logo.texture)
            {
                ImGuiSp::image(logo.texture, ImVec2(icon_size, icon_size), logo.uv_min, logo.uv_max);
            }
            ImGui::SameLine(0, 10.0f * dpi);

            // the wordmark is an entry point to engine information
            {
                const char* wordmark   = "SPARTAN";
                const float font_size  = ImGui::GetFontSize();
                const float tracking   = font_size * 0.22f;
                const float width      = ImGui::EditorUi::calc_text_tracked(wordmark, tracking, Editor::font_bold, font_size);
                ImGui::SetCursorPosY(menu_y);
                if (ImGui::InvisibleButton("##wordmark", ImVec2(width, menu_item_height)))
                {
                    *GeneralWindows::GetVisibilityWindowAbout() = true;
                }
                // same baseline as the menu labels next to it
                const float hover       = ImGui::EditorUi::animate(ImGui::GetID("##wordmark_hover"), ImGui::IsItemHovered() ? 1.0f : 0.0f, 12.0f);
                const ImVec2 item_min   = ImGui::GetItemRectMin();
                const ImVec2 position   = ImVec2(IM_ROUND(item_min.x), IM_ROUND(item_min.y + frame_padding_y));
                const ImVec4 tint       = ImGui::Style::lerp(title_text_color(), buttons_toolbar::active_tint(), hover);
                ImGui::EditorUi::draw_text_tracked(ImGui::GetWindowDrawList(), position, ImGui::EditorUi::color(tint), wordmark, tracking, Editor::font_bold, font_size);
                ImGuiSp::tooltip("Spartan Engine by Panos Karabelas");
            }
            draw_title_separator(ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + 14.0f * dpi, menubar_height);
            ImGui::SameLine(0, 28.0f * dpi);

            // menus
            ImGui::SetCursorPosY(menu_y);
            buttons_menu::file();
            ImGui::SetCursorPosY(menu_y);
            buttons_menu::edit();
            ImGui::SetCursorPosY(menu_y);
            buttons_menu::view();
            ImGui::SetCursorPosY(menu_y);
            buttons_menu::help();

            float left_content_end_x = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;

            // Temporary capture status takes the same space as the world name.
            {
                const bool loading = spartan::ProgressTracker::IsLoading();
                ImVec4 signal = loading ? ImGui::Style::color_warning : ImGui::Style::color_accent_1;
#if defined(_WIN32)
                const string status = VideoRecorder::Status(signal);
                const string& world_name = status.empty() ? spartan::World::GetDisplayName() : status;
#else
                const string& world_name = spartan::World::GetDisplayName();
#endif
                if (!world_name.empty())
                {
                    float separator_gap     = 14.0f * dpi;
                    float separator_x       = left_content_end_x + separator_gap;
                    float chip_start_x      = separator_x + separator_gap;
                    float transport_width   = buttons_toolbar::get_transport_width();
                    float transport_left_x  = min((ImGui::GetWindowWidth() - transport_width) * 0.5f, buttons_toolbar::get_right_toolbar_start(ImGui::GetWindowWidth()) - transport_width - 12.0f * dpi);
                    float chip_width_max    = min(240.0f * dpi, transport_left_x - chip_start_x - 12.0f * dpi);

                    if (chip_width_max > 48.0f * dpi)
                    {
                        float chip_padding_x = 10.0f * dpi;
                        float chip_height    = text_height + 8.0f * dpi;
                        float chip_width     = min(ImGui::CalcTextSize(world_name.c_str()).x + chip_padding_x * 2.0f, chip_width_max);
                        float chip_y         = (menubar_height - chip_height) * 0.5f;

                        draw_title_separator(separator_x, menubar_height);
                        ImGui::SameLine();
                        ImGui::SetCursorPosX(chip_start_x);
                        ImGui::SetCursorPosY(chip_y);
                        ImGui::Dummy(ImVec2(chip_width, chip_height));

                        ImVec2 min_pos      = ImVec2(IM_ROUND(ImGui::GetItemRectMin().x), IM_ROUND(ImGui::GetItemRectMin().y));
                        ImVec2 max_pos      = ImVec2(IM_ROUND(ImGui::GetItemRectMax().x), IM_ROUND(ImGui::GetItemRectMax().y));
                        ImDrawList* draw    = ImGui::GetWindowDrawList();
                        float text_y        = min_pos.y + (chip_height - text_height) * 0.5f;
                        float rounding      = chip_height * 0.5f;
                        const float pulse   = loading ? 0.5f + 0.5f * sinf(static_cast<float>(ImGui::GetTime()) * 5.0f) : 1.0f;

                        // the world name sits in an accent pill, it turns amber and breathes while loading
                        draw->AddRectFilled(min_pos, max_pos, ImGui::EditorUi::color(ImGui::EditorUi::alpha(signal, 0.10f + 0.06f * pulse)), rounding);
                        draw->AddRect(min_pos, max_pos, ImGui::EditorUi::color(ImGui::EditorUi::alpha(signal, 0.35f + 0.35f * pulse)), rounding, max(1.0f, IM_ROUND(dpi)));
                        draw->PushClipRect(ImVec2(min_pos.x + chip_padding_x, min_pos.y), ImVec2(max_pos.x - chip_padding_x, max_pos.y), true);
                        draw->AddText(ImVec2(min_pos.x + chip_padding_x, text_y), ImGui::EditorUi::color(ImGui::Style::lerp(ImGui::Style::color_text, signal, 0.35f)), world_name.c_str());
                        draw->PopClipRect();

                        left_content_end_x = max_pos.x - ImGui::GetWindowPos().x;
                    }
                }
            }

            // transport + tool buttons
            titlebar_interactive_spans.clear();
            titlebar_interactive_spans.emplace_back(0.0f, left_content_end_x);
            buttons_toolbar::tick(menubar_height, left_content_end_x);
            spartan::Window::SetTitleBarInteractiveSpans(titlebar_interactive_spans);

            // window control buttons (minimize, maximize, close)
            buttons_titlebar::tick(menubar_height);

            // title bar drag and double-click handling
            {
                bool any_item_hovered = ImGui::IsAnyItemHovered() || ImGui::IsAnyItemActive() || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
                spartan::Window::SetTitleBarHovered(any_item_hovered);

                bool mouse_in_menubar = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
                if (mouse_in_menubar && !any_item_hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                {
                    spartan::Window::Maximize();
                }
            }

            // while the simulation runs, a signal spreads out of the black under the transport
            const bool live       = spartan::Engine::IsPlayingUnpaused();
            const float intensity = ImGui::EditorUi::animate(ImGui::GetID("##titlebar_signal"), live ? 1.0f : 0.0f, 6.0f);
            if (intensity > 0.01f)
            {
                ImDrawList* draw_list = ImGui::GetWindowDrawList();
                const ImVec2 window   = ImGui::GetWindowPos();
                const float width     = ImGui::GetWindowWidth();
                const float y         = window.y + menubar_height - 1.0f;
                const float center_x  = window.x + width * 0.5f;
                const float spread    = width * 0.28f * intensity;
                const ImU32 clear     = ImGui::EditorUi::color(ImGui::EditorUi::alpha(buttons_toolbar::active_tint(), 0.0f));
                const ImU32 signal    = ImGui::EditorUi::color(ImGui::EditorUi::alpha(buttons_toolbar::active_tint(), 0.7f * intensity));
                draw_list->AddRectFilledMultiColor(ImVec2(center_x - spread, y), ImVec2(center_x, y + 1.0f), clear, signal, signal, clear);
                draw_list->AddRectFilledMultiColor(ImVec2(center_x, y), ImVec2(center_x + spread, y + 1.0f), signal, clear, clear, signal);
            }

            ImGui::EndMainMenuBar();
        }

        ImGui::PopStyleVar();
    }

    // auxiliary windows
    {
        if (show_imgui_metrics_window)
        {
            ImGui::ShowMetricsWindow();
        }

#if defined(DEBUG) || defined(DEVELOPMENT)
        if (show_imgui_demo_window)
        {
            ImGui::ShowDemoWindow(&show_imgui_demo_window);
        }
#endif

        editor->GetWidget<Style>()->SetVisible(show_imgui_style_window);
    }

    windows::DrawFileDialog();
    command_palette();
    Viewport::DrawPresentation();
}

void MenuBar::ShowWorldSaveDialog()
{
    windows::ShowWorldSaveDialog();
}

void MenuBar::ShowWorldLoadDialog()
{
    windows::ShowWorldLoadDialog();
}
