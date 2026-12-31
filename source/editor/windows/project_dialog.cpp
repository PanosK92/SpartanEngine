/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "project_dialog.h"
#include "../project_creation.h"
#include "../editor.h"
#include "../game_build.h"
#include "../imgui/imgui_editor_ui.h"
#include "../imgui/imgui_style.h"
#include "../imgui/source/imgui_stdlib.h"
#include "core/window.h"
#include <mutex>
#if !defined(__EMSCRIPTEN__)
SP_WARNINGS_OFF
#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_process.h>
SP_WARNINGS_ON

namespace ProjectDialog
{
    namespace
    {
        namespace ui = ImGui::EditorUi;
        namespace style = ImGui::Style;
        namespace fs = std::filesystem;
        using namespace project_creation;

        constexpr const char* popup = "##project_dialog";
        bool requested = false;
        bool existing = false;
        bool blank = false;
        string name = "My Game";
        string parent;
        string project;
        string error;
        string validation;
        bool dirty = true;

        // SDL may deliver the result from another thread.
        std::mutex picker_mutex;
        bool picking = false;
        string picked;

        void SDLCALL folder_chosen(void*, const char* const* paths, int)
        {
            std::lock_guard lock(picker_mutex);
            picking = false;
            if (paths && paths[0])
                picked = paths[0];
        }

        void browse(const string& location)
        {
            {
                std::lock_guard lock(picker_mutex);
                if (picking)
                    return;
                picking = true;
            }
            auto start = path_from_utf8(location);
            std::error_code ec;
            while (!start.empty() && !fs::is_directory(start, ec) && start != start.parent_path())
                start = start.parent_path();
            const string folder = utf8(start);
            SDL_ShowOpenFolderDialog(folder_chosen, nullptr, static_cast<SDL_Window*>(spartan::Window::GetHandleSDL()),
                                     folder.empty() ? nullptr : folder.c_str(), false);
        }

        bool launch(const fs::path& root)
        {
            // The engine resolves asset paths and settings at startup. Keep the current session untouched.
            const auto binary = game_build::current_engine_binary();
            if (binary.empty())
                return false;
            const string exe = utf8(fs::path(spartan::FileSystem::GetExecutableDirectory()) / binary);
            const string argument = "--project-root=" + utf8(root);
            std::error_code ec;
            const bool game = fs::is_regular_file(root / "worlds/game.world", ec);
            const char* args[] = {exe.c_str(), argument.c_str(), game ? "--world" : nullptr, "worlds/game.world", nullptr};
            const auto props = SDL_CreateProperties();
            SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, args);
            SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
            SDL_Process* process = SDL_CreateProcessWithProperties(props);
            SDL_DestroyProperties(props);
            if (!process)
                return false;
            SDL_DestroyProcess(process);
            return true;
        }

        // Self-contained perspective previews work before the example library is installed.
        void preview(ImDrawList* draw, ImVec2 a, ImVec2 b, bool empty)
        {
            const float w = b.x - a.x;
            const float h = b.y - a.y;
            const float horizon = a.y + h * 0.48f;
            const ImU32 sky = empty ? IM_COL32(16,20,28,255) : IM_COL32(61,117,179,255);
            const ImU32 mist = empty ? IM_COL32(31,39,51,255) : IM_COL32(194,220,244,255);
            draw->AddRectFilledMultiColor(a, ImVec2(b.x, horizon), sky, sky, mist, mist);
            if (!empty)
            {
                const ImVec2 sun(a.x + w * 0.72f, a.y + h * 0.24f);
                for (int i = 5; i > 0; --i)
                    draw->AddCircleFilled(sun, h * 0.045f * i, IM_COL32(255,248,219,22));
                draw->AddCircleFilled(sun, h * 0.055f, IM_COL32(255,250,230,255));
            }

            const ImU32 ground = empty ? IM_COL32(18,23,31,255) : IM_COL32(147,160,178,255);
            draw->AddRectFilledMultiColor(ImVec2(a.x,horizon), b, mist, mist, ground, ground);
            draw->PushClipRect(a, b, true);
            const auto point = [&](int col, float t)
            {
                return ImVec2(a.x + w * (0.5f + (col + 0.5f) * t * 0.23f), horizon + t * (b.y - horizon));
            };
            for (int row = 0; row < 12; ++row)
            {
                const float t = 2.0f / (row + 2);
                const float next = 2.0f / (row + 3);
                if (empty)
                    draw->AddLine(point(-24,t), point(24,t), IM_COL32(100,133,171,85));
                else
                {
                    for (int col = -18 + row % 2; col < 18; col += 2)
                        draw->AddQuadFilled(point(col,t), point(col,next), point(col+1,next), point(col+1,t),
                                            IM_COL32(49,66,86,static_cast<int>(110*t)));
                }
            }
            if (empty)
                for (int col = -18; col <= 18; ++col)
                    draw->AddLine(point(col,0.13f), point(col,1), IM_COL32(100,133,171,85));
            draw->PopClipRect();
        }

        void card(bool empty, float width, float image_height)
        {
            const char* title = empty ? "Blank" : "Default";
            const bool narrow = width < ui::scaled(215);
            const char* detail = empty ? "Camera only" : narrow ? "Camera, sun, ground" : "Camera, sunlight and ground";
            const float pad = ui::scaled(10);
            const float radius = ui::scaled(7);
            const ImVec2 a = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton(title, ImVec2(width, image_height + ui::scaled(56)), ImGuiButtonFlags_EnableNav))
                blank = empty;
            const bool selected = blank == empty;
            const bool hover = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            if (ImGui::IsItemHovered())
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            const ImVec2 b = ImGui::GetItemRectMax();
            ImDrawList* draw = ImGui::GetWindowDrawList();
            draw->AddRectFilled(a, b, ui::color(hover ? style::color_surface_hover : style::color_panel), radius);
            if (image_height > 0)
                preview(draw, ImVec2(a.x+2, a.y+2), ImVec2(b.x-2, a.y+image_height), empty);
            const auto accent = ui::color(style::color_accent_1);
            draw->AddRect(a, b, selected ? accent : ui::color(hover ? style::color_text_muted : style::color_border_strong),
                          radius, ui::scaled(selected ? 2.0f : 1.0f));
            if (selected)
            {
                const ImVec2 c(b.x - ui::scaled(17), a.y + ui::scaled(17));
                draw->AddCircleFilled(c, ui::scaled(10), IM_COL32(14,26,36,235));
                draw->AddLine(ImVec2(c.x-pad*0.5f,c.y), ImVec2(c.x-pad*0.15f,c.y+pad*0.35f), accent, ui::scaled(2));
                draw->AddLine(ImVec2(c.x-pad*0.15f,c.y+pad*0.35f), ImVec2(c.x+pad*0.5f,c.y-pad*0.4f), accent, ui::scaled(2));
            }
            draw->AddText(Editor::font_bold, ui::scaled(15), ImVec2(a.x+pad,a.y+image_height+pad), ui::color(style::color_text), title);
            draw->AddText(ImGui::GetFont(), ui::scaled(13), ImVec2(a.x+pad,a.y+image_height+ui::scaled(30)), ui::color(style::color_text_muted), detail);
        }

        void submit()
        {
            auto root = path_from_utf8(existing ? project : parent);
            error = existing ? validate(root, {}, true) : create(root, name, blank);
            if (!error.empty())
                return;
            if (!existing)
            {
                root /= path_from_utf8(name);
                project = utf8(root);
            }
            if (launch(root))
            {
                ImGui::CloseCurrentPopup();
                return;
            }
            // Keep the created project and offer a retry without recreating any files.
            existing = true;
            error = "Could not start the editor. The project is still on disk.";
        }
    }

    void Show(bool open_existing)
    {
        existing = open_existing;
        requested = true;
        dirty = true;
        error.clear();
        if (parent.empty())
        {
            const char* home = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
            if (!home)
                home = SDL_GetUserFolder(SDL_FOLDER_HOME);
            if (home)
                parent = utf8(path_from_utf8(home) / "Spartan Projects");
        }
        if (project.empty())
            project = parent;
    }

    void Tick()
    {
        if (requested)
        {
            ImGui::OpenPopup(popup);
            requested = false;
        }
        if (!ImGui::IsPopupOpen(popup))
            return;

        const auto* viewport = ImGui::GetMainViewport();
        const float width = std::min(ui::scaled(576), viewport->WorkSize.x - ui::scaled(24));
        const bool compact = viewport->WorkSize.y < ui::scaled(460);
        const float pad = ui::scaled(compact || width < ui::scaled(450) ? 14.0f : 24.0f);
        const float gap = ui::scaled(10);
        const float button_h = ui::scaled(34);
        ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f,0.5f));
        ImGui::SetNextWindowSize(ImVec2(width, 0));
        ImGui::SetNextWindowSizeConstraints(ImVec2(width,0), ImVec2(width, viewport->WorkSize.y - gap));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad,pad));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ui::scaled(10));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, ui::scaled(compact ? 5.0f : 8.0f)));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(gap,ui::scaled(8)));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ui::scaled(5));
        if (ImGui::BeginPopupModal(popup, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_AlwaysAutoResize))
        {
            bool waiting;
            {
                std::lock_guard lock(picker_mutex);
                waiting = picking;
                if (!picked.empty())
                {
                    (existing ? project : parent) = std::move(picked);
                    picked.clear();
                    dirty = true;
                }
            }
            ImGui::BeginDisabled(waiting);
            const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
            if (!compact)
                ui::micro_label("SPARTAN", style::color_text_muted, Editor::font_mono_medium);
            ImGui::PushFont(Editor::font_bold, ui::scaled(24));
            ImGui::TextUnformatted(existing ? "Open Project" : "New Project");
            ImGui::PopFont();
            if (width >= ui::scaled(365))
            {
                ImGui::SameLine(right - ui::scaled(124));
                if (ImGui::Button(existing ? "New Project" : "Open Existing", ImVec2(ui::scaled(124),0)))
                {
                    existing = !existing;
                    dirty = true;
                }
            }
            ImGui::Spacing();
            if (!existing)
            {
                ImGui::TextUnformatted("Project name");
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::IsWindowAppearing())
                    ImGui::SetKeyboardFocusHere();
                dirty |= ImGui::InputText("##project_name", &name, ImGuiInputTextFlags_AutoSelectAll);
                ImGui::Spacing();
            }
            string& location = existing ? project : parent;
            ImGui::TextUnformatted(existing ? "Project folder" : "Location");
            const float browse_w = ui::scaled(86);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - browse_w - gap);
            dirty |= ImGui::InputText("##location", &location);
            ImGui::SameLine();
            if (ImGui::Button("Browse", ImVec2(browse_w,0)))
                browse(location);

            if (dirty)
            {
                error.clear();
                validation = validate(path_from_utf8(location), name, existing);
                dirty = false;
            }
            ImGui::PushTextWrapPos(right);
            if (!error.empty() || !validation.empty())
                ImGui::TextColored(style::color_warning, "%s", error.empty() ? validation.c_str() : error.c_str());
            else if (existing)
                ImGui::TextDisabled("Opens this project in a new editor window.");
            else
                ImGui::TextDisabled("%s", utf8(path_from_utf8(parent) / path_from_utf8(name)).c_str());
            ImGui::PopTextWrapPos();

            if (!existing)
            {
                ImGui::Spacing();
                ImGui::TextUnformatted("Starting world");
                const float card_w = std::floor((ImGui::GetContentRegionAvail().x - gap) * 0.5f);
                const float image_h = viewport->WorkSize.y > ui::scaled(550) ? ui::scaled(104) : 0.0f;
                card(false,card_w,image_h);
                ImGui::SameLine();
                card(true,card_w,image_h);
            }
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            const float primary_w = ui::scaled(142);
            const float cancel_w = ui::scaled(86);
            ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),right-primary_w-cancel_w-gap));
            if (ImGui::Button("Cancel", ImVec2(cancel_w,button_h)) || (!waiting && ImGui::IsKeyPressed(ImGuiKey_Escape)))
                ImGui::CloseCurrentPopup();
            ImGui::SameLine();
            ImGui::BeginDisabled(!validation.empty());
            ImGui::PushStyleColor(ImGuiCol_Button, style::color_accent_1);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, style::color_accent_hi);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, style::color_accent_1);
            ImGui::PushStyleColor(ImGuiCol_Text, style::color_void);
            if (ImGui::Button(existing ? "Open Project" : "Create & Open", ImVec2(primary_w,button_h)))
                submit();
            ImGui::PopStyleColor(4);
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar(5);
    }
}
#endif
