/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ========================
#include "pch.h"
#include "WorldSelector.h"
#include "../Updates.h"
#include "../WorldPreviews.h"
#include "../GeneralWindows.h"
#include "../imgui/ImGui_EditorUi.h"
#include "../imgui/ImGui_Extension.h"
#include "../imgui/ImGui_Style.h"
#include "../imgui/source/imgui_stdlib.h"
#include "../widgets/Documentation.h"
#include "../widgets/Viewport.h"
#include "core/ProgressTracker.h"
#include "core/ThreadPool.h"
#include <cctype>
#include <filesystem>
#include <future>
#include <unordered_set>
SP_WARNINGS_OFF
#include "io/pugixml.hpp"
SP_WARNINGS_ON
//===================================

//= NAMESPACES =====
using namespace std;
//==================

namespace
{
    Editor* editor = nullptr;

    vector<spartan::WorldMetadata> world_files;
    vector<int> visible_indices;
    int selected_index         = 0;
    int selected_visible_index = 0;
    int visible_columns        = 1;

    bool visible_download_prompt  = false;
    bool visible_world_list       = false;
    bool downloaded_and_extracted = false;
    bool download_failed          = false;
    bool download_failed_worlds   = false; // the failed step was the worlds, not the project package
    string download_error;                 // why it failed, shown in the prompt

    const float card_rounding      = 8.0f;
    const float panel_rounding     = 8.0f;
    const float card_padding       = 12.0f;
    const float card_spacing       = 12.0f;
    const float card_width_base    = 230.0f;
    const float card_height_base   = 272.0f;
    const float card_image_share   = 0.54f; // of the card height, the rest is the title, description and chip
    const float section_spacing    = 14.0f;
    const float details_width_base = 370.0f;

    struct LauncherColors
    {
        ImU32 card_bg            = 0;
        ImU32 card_bg_hover      = 0;
        ImU32 card_bg_selected   = 0;
        ImU32 card_border        = 0;
        ImU32 card_border_accent = 0;
        ImU32 panel_bg           = 0;
        ImU32 panel_border       = 0;
        ImU32 surface_bg         = 0;
        ImU32 chip_bg            = 0;
        ImU32 shadow             = 0;
        ImU32 preview_bg         = 0;
        ImU32 text_primary       = 0;
        ImU32 text_muted         = 0;
        ImU32 accent             = 0;
        ImU32 warning            = 0;
        ImVec4 button            = {};
        ImVec4 button_hover      = {};
        ImVec4 button_active     = {};
        ImVec4 primary           = {};
        ImVec4 primary_hover     = {};
        ImVec4 primary_active    = {};
    };

    LauncherColors colors;
    ImGuiTextFilter search_filter;

    float last_click_time    = -1.0f;
    int last_click_index     = -1;
    bool scroll_to_selection = false;

    string rename_world_path;
    string rename_buffer;
    bool rename_request_focus = false;
    string pending_rename_path;
    string pending_rename_name;
    string pending_delete_path;
    string pending_duplicate_path;

    void load_selected_world();

    unordered_map<string, int64_t> world_last_opened;

    const char* world_recency_file = "settings/spartan_worlds.xml";

    bool prompt_missing_worlds_only = false;
    bool worlds_prompt_declined     = false;

    float dpi()
    {
        return spartan::Window::GetDpiScale();
    }

    float scaled(float value)
    {
        return value * dpi();
    }

    ImVec2 scaled_vec(float x, float y)
    {
        return ImVec2(scaled(x), scaled(y));
    }

    ImVec4 with_alpha(const ImVec4& color, float alpha)
    {
        return ImVec4(color.x, color.y, color.z, alpha);
    }

    ImU32 to_u32(const ImVec4& color)
    {
        return ImGui::ColorConvertFloat4ToU32(color);
    }

    void update_colors()
    {
        const ImVec4 bg_1    = ImGui::Style::bg_color_1;
        const ImVec4 bg_2    = ImGui::Style::bg_color_2;
        const ImVec4 accent  = ImGui::Style::color_accent_1;
        const ImVec4 warning = ImGui::Style::color_warning;
        const ImVec4 text    = ImGui::GetStyle().Colors[ImGuiCol_Text];
        const ImVec4 muted   = ImGui::GetStyle().Colors[ImGuiCol_TextDisabled];

        colors.card_bg            = to_u32(ImGui::Style::lerp(bg_1, bg_2, 0.28f));
        colors.card_bg_hover      = to_u32(ImGui::Style::lerp(bg_1, bg_2, 0.42f));
        colors.card_bg_selected   = to_u32(ImGui::Style::lerp(bg_1, accent, 0.20f));
        colors.card_border        = to_u32(with_alpha(ImGui::Style::lerp(bg_1, bg_2, 0.75f), 0.90f));
        colors.card_border_accent = to_u32(accent);
        colors.panel_bg           = to_u32(with_alpha(ImGui::Style::lerp(bg_1, bg_2, 0.18f), 0.96f));
        colors.panel_border       = to_u32(with_alpha(ImGui::Style::lerp(bg_1, bg_2, 0.70f), 0.78f));
        colors.surface_bg         = to_u32(with_alpha(ImGui::Style::lerp(bg_1, bg_2, 0.10f), 0.96f));
        colors.chip_bg            = to_u32(with_alpha(ImGui::Style::lerp(bg_1, bg_2, 0.55f), 0.78f));
        colors.shadow             = IM_COL32(0, 0, 0, 75);
        colors.preview_bg         = to_u32(with_alpha(ImGui::Style::lerp(bg_1, bg_2, 0.10f), 0.92f));
        colors.text_primary       = to_u32(text);
        colors.text_muted         = to_u32(muted);
        colors.accent             = to_u32(accent);
        colors.warning            = to_u32(warning);
        colors.button             = with_alpha(ImGui::Style::lerp(bg_1, bg_2, 0.50f), 0.80f);
        colors.button_hover       = with_alpha(ImGui::Style::lerp(bg_1, bg_2, 0.70f), 0.95f);
        colors.button_active      = with_alpha(ImGui::Style::lerp(bg_1, bg_2, 0.85f), 1.00f);
        colors.primary            = with_alpha(accent, 0.32f);
        colors.primary_hover      = with_alpha(accent, 0.46f);
        colors.primary_active     = with_alpha(accent, 0.62f);
    }

    bool launcher_button(const char* label, const ImVec2& size, bool primary = false)
    {
        return ImGuiSp::command_button(label, size, primary);
    }

    void draw_panel_background(const ImVec2& min_pos, const ImVec2& max_pos)
    {
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        draw_list->AddRectFilled(min_pos, max_pos, colors.panel_bg, scaled(panel_rounding));
        draw_list->AddRect(min_pos, max_pos, colors.panel_border, scaled(panel_rounding));
    }

    void begin_panel(const char* id, const ImVec2& size)
    {
        ImGui::BeginChild(id, size, false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        draw_panel_background(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x, ImGui::GetWindowPos().y + ImGui::GetWindowSize().y));
        ImGui::SetCursorPos(scaled_vec(14.0f, 14.0f));
    }

    void end_panel()
    {
        ImGui::EndChild();
    }

    void draw_chip(const char* text, ImU32 bg_col, ImU32 text_col)
    {
        ImVec2 text_size = ImGui::CalcTextSize(text);
        ImVec2 pos       = ImGui::GetCursorScreenPos();
        ImVec2 size      = ImVec2(text_size.x + scaled(16.0f), text_size.y + scaled(6.0f));
        ImDrawList* draw = ImGui::GetWindowDrawList();

        draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), bg_col, size.y * 0.5f);
        draw->AddText(ImVec2(pos.x + scaled(8.0f), pos.y + scaled(3.0f)), text_col, text);
        ImGui::Dummy(size);
    }

    void open_documentation()
    {
        if (Documentation* documentation = editor->GetWidget<Documentation>())
        {
            documentation->SetVisible(true);
        }
    }

    // wraps to at most max_lines and ends the last one in an ellipsis, a clip rect would cut a line in half
    void draw_text_clamped(ImDrawList* draw_list, ImFont* font, float size, ImVec2 position, float width, int max_lines, ImU32 color, const char* text)
    {
        const char* text_end    = text + strlen(text);
        const char* line        = text;
        const float line_height = size + scaled(2.0f);

        for (int i = 0; i < max_lines && line < text_end; i++)
        {
            const char* newline  = static_cast<const char*>(memchr(line, '\n', text_end - line));
            const char* limit    = newline ? newline : text_end;
            const char* line_end = font->CalcWordWrapPosition(size, line, limit, width);
            if (line_end == line && line < limit)
            {
                // a word wider than the card still has to advance
                line_end++;
                while (line_end < limit && (*line_end & 0xC0) == 0x80)
                {
                    line_end++;
                }
            }

            const char* next = line_end;
            while (next < text_end && (*next == ' ' || *next == '\n'))
            {
                next++;
            }

            if (i == max_lines - 1 && next < text_end)
            {
                string clipped(line, line_end);
                const float ellipsis_width = font->CalcTextSizeA(size, FLT_MAX, 0.0f, "...").x;
                while (!clipped.empty() && font->CalcTextSizeA(size, FLT_MAX, 0.0f, clipped.c_str()).x + ellipsis_width > width)
                {
                    // one whole utf8 character at a time
                    while (!clipped.empty() && (clipped.back() & 0xC0) == 0x80)
                    {
                        clipped.pop_back();
                    }
                    if (!clipped.empty())
                    {
                        clipped.pop_back();
                    }
                }
                while (!clipped.empty() && (clipped.back() == ' ' || clipped.back() == ',' || clipped.back() == '.' || clipped.back() == ':'))
                {
                    clipped.pop_back();
                }
                clipped += "...";
                draw_list->AddText(font, size, position, color, clipped.c_str());
            }
            else
            {
                draw_list->AddText(font, size, position, color, line, line_end);
            }

            position.y += line_height;
            line        = next;
        }
    }

    string lowercase_copy(string value)
    {
        transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
        return value;
    }

    string normalize_world_path(string path)
    {
        replace(path.begin(), path.end(), '\\', '/');
#if defined(_WIN32)
        return lowercase_copy(path);
#else
        return path;
#endif
    }

    int64_t get_current_timestamp()
    {
        return static_cast<int64_t>(chrono::duration_cast<chrono::milliseconds>(chrono::system_clock::now().time_since_epoch()).count());
    }

    int64_t get_last_opened(const string& path)
    {
        const auto it = world_last_opened.find(normalize_world_path(path));
        if (it != world_last_opened.end())
        {
            return it->second;
        }

        return 0;
    }

    void load_world_recency()
    {
        world_last_opened.clear();

        if (!spartan::FileSystem::Exists(world_recency_file))
        {
            return;
        }

        pugi::xml_document doc;
        if (!doc.load_file(world_recency_file))
        {
            return;
        }

        pugi::xml_node root = doc.child("WorldRecency");
        for (pugi::xml_node world_node = root.child("World"); world_node; world_node = world_node.next_sibling("World"))
        {
            const string path             = normalize_world_path(world_node.attribute("path").as_string());
            const string last_opened_text = world_node.attribute("last_opened").as_string();
            if (path.empty() || last_opened_text.empty())
            {
                continue;
            }

            try
            {
                world_last_opened[path] = stoll(last_opened_text);
            }
            catch (...)
            {
                continue;
            }
        }
    }

    void save_world_recency()
    {
        pugi::xml_document doc;
        pugi::xml_node root = doc.append_child("WorldRecency");

        for (const auto& [path, last_opened] : world_last_opened)
        {
            const string last_opened_text = to_string(last_opened);
            pugi::xml_node world_node = root.append_child("World");
            world_node.append_attribute("path").set_value(path.c_str());
            world_node.append_attribute("last_opened").set_value(last_opened_text.c_str());
        }

        if (!doc.save_file(world_recency_file))
        {
            SP_LOG_ERROR("Failed to save world recency file: %s", world_recency_file);
        }
    }

    void record_world_opened(const string& path)
    {
        world_last_opened[normalize_world_path(path)] = get_current_timestamp();
        save_world_recency();
    }

    int world_index_from_path(const string& path)
    {
        const string normalized_path = normalize_world_path(path);
        for (int i = 0; i < static_cast<int>(world_files.size()); i++)
        {
            if (normalize_world_path(world_files[i].file_path) == normalized_path)
            {
                return i;
            }
        }

        return -1;
    }

    void sort_world_files()
    {
        stable_sort(world_files.begin(), world_files.end(), [](const spartan::WorldMetadata& a, const spartan::WorldMetadata& b)
        {
            return get_last_opened(a.file_path) > get_last_opened(b.file_path);
        });
    }

    bool is_work_in_progress(const spartan::WorldMetadata& world)
    {
        return lowercase_copy(world.name).find("plant") != string::npos;
    }

    string source_label(const string& path)
    {
        string lowercase_path = lowercase_copy(path);
        if (lowercase_path.find("project/") != string::npos)
        {
            return "project";
        }

        return "bundled";
    }

    bool world_matches_filter(const spartan::WorldMetadata& world)
    {
        if (!search_filter.IsActive())
        {
            return true;
        }

        return search_filter.PassFilter(world.name.c_str()) ||
               search_filter.PassFilter(world.description.c_str()) ||
               search_filter.PassFilter(world.file_path.c_str());
    }

    int visible_position_from_world_index(int world_index)
    {
        for (int i = 0; i < static_cast<int>(visible_indices.size()); i++)
        {
            if (visible_indices[i] == world_index)
            {
                return i;
            }
        }

        return -1;
    }

    void rebuild_visible_indices()
    {
        visible_indices.clear();

        for (int i = 0; i < static_cast<int>(world_files.size()); i++)
        {
            if (world_matches_filter(world_files[i]))
            {
                visible_indices.push_back(i);
            }
        }

        if (visible_indices.empty())
        {
            selected_index         = -1;
            selected_visible_index = -1;
            return;
        }

        selected_visible_index = visible_position_from_world_index(selected_index);
        if (selected_visible_index == -1)
        {
            selected_visible_index = 0;
            selected_index         = visible_indices[0];
            scroll_to_selection    = true;
        }
    }

    void select_visible_index(int visible_index)
    {
        if (visible_indices.empty())
        {
            selected_index         = -1;
            selected_visible_index = -1;
            return;
        }

        visible_index           = clamp(visible_index, 0, static_cast<int>(visible_indices.size()) - 1);
        selected_visible_index  = visible_index;
        selected_index          = visible_indices[visible_index];
    }

    const spartan::WorldMetadata* selected_world()
    {
        if (selected_index >= 0 && selected_index < static_cast<int>(world_files.size()))
        {
            return &world_files[selected_index];
        }

        return nullptr;
    }

    bool is_asset_only_directory(const string& directory_name)
    {
        string lower = directory_name;
        transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c)
        {
            return static_cast<char>(tolower(c));
        });

        constexpr const char* resources_suffix = "_resources";
        constexpr size_t suffix_len            = 10;
        if (lower.size() >= suffix_len && lower.compare(lower.size() - suffix_len, suffix_len, resources_suffix) == 0)
        {
            return true;
        }

        static const unordered_set<string> skipped =
        {
            ".git",
            "audio",
            "cache",
            "fonts",
            "materials",
            "meshes",
            "models",
            "music",
            "prefabs",
            "previews",
            "scripts",
            "shaders",
            "terrain",
            "textures"
        };

        return skipped.find(lower) != skipped.end();
    }

    void scan_directory_recursive(const string& directory, unordered_set<string>& visited, vector<spartan::WorldMetadata>& found)
    {
        error_code error;
        if (!filesystem::is_directory(directory, error) || error)
        {
            return;
        }

        // runtime asset junctions can point back into the project, resolve before descending to avoid cycles
        const auto canonical = filesystem::canonical(directory, error);
        if (error || !visited.insert(canonical.generic_string()).second)
        {
            return;
        }

        vector<string> subdirectories;
        for (const auto& entry : filesystem::directory_iterator(directory, filesystem::directory_options::skip_permission_denied, error))
        {
            if (error)
            {
                break;
            }

            error_code entry_error;
            if (entry.is_directory(entry_error))
            {
                if (!entry_error && !is_asset_only_directory(entry.path().filename().string()))
                {
                    subdirectories.push_back(entry.path().generic_string());
                }
            }
            else if (entry.is_regular_file(entry_error) && !entry_error)
            {
                string file_path = entry.path().generic_string();
                if (spartan::FileSystem::IsEngineWorldFile(file_path))
                {
                    spartan::WorldMetadata metadata;
                    if (spartan::World::ReadMetadata(file_path, metadata))
                    {
                        found.push_back(metadata);
                    }
                }
            }
        }

        for (const string& subdir : subdirectories)
        {
            scan_directory_recursive(subdir, visited, found);
        }
    }

    // touches no selector state, so the first scan can run on a worker while the editor starts
    vector<spartan::WorldMetadata> collect_world_files()
    {
        vector<spartan::WorldMetadata> found;
        unordered_set<string> visited;

        vector<string> worlds_dirs = { "worlds", "../worlds" };
        // an empty worlds/ next to the executable must not hide ../worlds, where downloads install
        for (const string& worlds_dir : worlds_dirs)
        {
            const size_t found_before = found.size();
            scan_directory_recursive(worlds_dir, visited, found);
            if (found.size() > found_before)
            {
                break;
            }
        }

        string project_dir = spartan::ResourceCache::GetProjectDirectory();
        scan_directory_recursive(project_dir, visited, found);

        return found;
    }

    // walking directories runs off the ui thread so the first frame never stalls
    future<vector<spartan::WorldMetadata>> initial_scan;

    void apply_world_files(vector<spartan::WorldMetadata>&& found)
    {
        string selected_path;
        if (selected_index >= 0 && selected_index < static_cast<int>(world_files.size()))
        {
            selected_path = world_files[selected_index].file_path;
        }

        world_files = move(found);
        sort_world_files();

        for (const spartan::WorldMetadata& world : world_files)
        {
            WorldPreviews::Prefetch(world.file_path);
        }

        if (!selected_path.empty())
        {
            selected_index = world_index_from_path(selected_path);
        }

        if (selected_index < 0 || selected_index >= static_cast<int>(world_files.size()))
        {
            selected_index = world_files.empty() ? -1 : 0;
        }
    }

    void scan_for_world_files()
    {
        // a fresh scan supersedes the startup one
        if (initial_scan.valid())
        {
            initial_scan.get();
        }

        apply_world_files(collect_world_files());
    }

    void apply_initial_scan_if_ready()
    {
        if (initial_scan.valid() && initial_scan.wait_for(chrono::seconds(0)) == future_status::ready)
        {
            apply_world_files(initial_scan.get());
        }
    }

    string sanitize_world_name(string name)
    {
        size_t start = 0;
        while (
            start < name.size() &&
            isspace(static_cast<unsigned char>(name[start]))
        )
        {
            start++;
        }

        size_t end = name.size();
        while (
            end > start &&
            isspace(static_cast<unsigned char>(name[end - 1]))
        )
        {
            end--;
        }
        name = name.substr(start, end - start);

        string cleaned;
        cleaned.reserve(name.size());
        for (unsigned char character : name)
        {
            if (
                character < 32 ||
                character == '<' ||
                character == '>' ||
                character == ':' ||
                character == '"' ||
                character == '/' ||
                character == '\\' ||
                character == '|' ||
                character == '?' ||
                character == '*'
            )
            {
                cleaned += '_';
            }
            else
            {
                cleaned += static_cast<char>(character);
            }
        }

        while (
            !cleaned.empty() &&
            (cleaned.back() == '.' || cleaned.back() == ' ')
        )
        {
            cleaned.pop_back();
        }

        return cleaned;
    }

    bool is_same_world_path(const string& a, const string& b)
    {
        return normalize_world_path(a) == normalize_world_path(b);
    }

    bool is_loaded_world(const string& path)
    {
        const string loaded = spartan::World::GetFilePath();
        return !loaded.empty() && is_same_world_path(loaded, path);
    }

    string authored_preview_path(const string& world_file_path)
    {
        return string(spartan::ResourceCache::GetProjectDirectory()) +
            "/previews/" +
            spartan::FileSystem::GetFileNameWithoutExtensionFromFilePath(
                world_file_path
            ) +
            ".png";
    }

    string unique_copy_world_path(const string& world_file_path)
    {
        const string directory =
            spartan::FileSystem::GetDirectoryFromFilePath(world_file_path);
        const string stem =
            spartan::FileSystem::GetFileNameWithoutExtensionFromFilePath(
                world_file_path
            );

        auto path_for = [&](const string& suffix)
        {
            return directory +
                stem +
                suffix +
                string(spartan::EXTENSION_WORLD);
        };

        string candidate = path_for("_copy");
        int index = 2;
        while (spartan::FileSystem::Exists(candidate))
        {
            candidate = path_for("_copy" + to_string(index));
            index++;
        }

        return candidate;
    }

    void copy_directory_if_exists(
        const string& source,
        const string& destination
    )
    {
        if (
            source.empty() ||
            destination.empty() ||
            !spartan::FileSystem::Exists(source)
        )
        {
            return;
        }

        error_code error;
        filesystem::copy(
            source,
            destination,
            filesystem::copy_options::recursive |
            filesystem::copy_options::overwrite_existing,
            error
        );
        if (error)
        {
            SP_LOG_ERROR(
                "Failed to copy %s to %s: %s",
                source.c_str(),
                destination.c_str(),
                error.message().c_str()
            );
        }
    }

    bool write_world_display_name(
        const string& world_file_path,
        const string& name
    )
    {
        pugi::xml_document doc;
        if (!doc.load_file(world_file_path.c_str()))
        {
            SP_LOG_ERROR(
                "Failed to load world for rename: %s",
                world_file_path.c_str()
            );
            return false;
        }

        pugi::xml_node world_node = doc.child("World");
        if (!world_node)
        {
            SP_LOG_ERROR(
                "No World node in: %s",
                world_file_path.c_str()
            );
            return false;
        }

        pugi::xml_attribute name_attr = world_node.attribute("name");
        if (name_attr)
        {
            name_attr.set_value(name.c_str());
        }
        else
        {
            world_node.append_attribute("name").set_value(name.c_str());
        }

        if (!doc.save_file(world_file_path.c_str()))
        {
            SP_LOG_ERROR(
                "Failed to save world name: %s",
                world_file_path.c_str()
            );
            return false;
        }

        return true;
    }

    void relocate_world_recency(
        const string& old_path,
        const string& new_path
    )
    {
        const string old_key = normalize_world_path(old_path);
        const string new_key = normalize_world_path(new_path);
        const auto it = world_last_opened.find(old_key);
        if (it == world_last_opened.end())
        {
            return;
        }

        const int64_t last_opened = it->second;
        world_last_opened.erase(it);
        if (!new_path.empty())
        {
            world_last_opened[new_key] = last_opened;
        }
        save_world_recency();
    }

    void refresh_world_list(const string& select_path)
    {
        scan_for_world_files();
        if (!select_path.empty())
        {
            const int index = world_index_from_path(select_path);
            if (index >= 0)
            {
                selected_index = index;
            }
        }
        rebuild_visible_indices();
        scroll_to_selection = true;
    }

    void start_world_rename(int world_index)
    {
        if (
            world_index < 0 ||
            world_index >= static_cast<int>(world_files.size())
        )
        {
            return;
        }

        const spartan::WorldMetadata& world = world_files[world_index];
        rename_world_path = world.file_path;
        rename_buffer = world.name.empty()
            ? spartan::FileSystem::GetFileNameWithoutExtensionFromFilePath(
                world.file_path
            )
            : world.name;
        rename_request_focus = true;
        select_visible_index(
            visible_position_from_world_index(world_index)
        );
    }

    void apply_world_rename(const string& old_path, const string& raw_name)
    {
        const string name = sanitize_world_name(raw_name);
        if (name.empty())
        {
            SP_LOG_ERROR("World name cannot be empty");
            return;
        }

        const string directory =
            spartan::FileSystem::GetDirectoryFromFilePath(old_path);
        const string new_path =
            directory + name + string(spartan::EXTENSION_WORLD);

        if (
            !is_same_world_path(old_path, new_path) &&
            spartan::FileSystem::Exists(new_path)
        )
        {
            SP_LOG_ERROR(
                "A world named %s already exists",
                name.c_str()
            );
            return;
        }

        const string old_resources =
            spartan::World::GetResourceDirectory(old_path);
        const string new_resources =
            spartan::World::GetResourceDirectory(new_path);
        if (
            !is_same_world_path(old_resources, new_resources) &&
            spartan::FileSystem::Exists(old_resources)
        )
        {
            if (spartan::FileSystem::Exists(new_resources))
            {
                SP_LOG_ERROR(
                    "Resource folder already exists: %s",
                    new_resources.c_str()
                );
                return;
            }
            spartan::FileSystem::Rename(old_resources, new_resources);
        }

        const string old_preview = authored_preview_path(old_path);
        const string new_preview = authored_preview_path(new_path);
        if (
            !is_same_world_path(old_preview, new_preview) &&
            spartan::FileSystem::Exists(old_preview)
        )
        {
            spartan::FileSystem::Rename(old_preview, new_preview);
        }

        if (!is_same_world_path(old_path, new_path))
        {
            spartan::FileSystem::Rename(old_path, new_path);
            if (!spartan::FileSystem::Exists(new_path))
            {
                SP_LOG_ERROR(
                    "Failed to rename world to %s",
                    new_path.c_str()
                );
                return;
            }
        }

        write_world_display_name(new_path, name);
        relocate_world_recency(old_path, new_path);

        if (is_loaded_world(old_path))
        {
            spartan::World::SetFilePath(new_path);
        }

        WorldPreviews::Invalidate(old_path);
        WorldPreviews::Invalidate(new_path);
        refresh_world_list(new_path);
    }

    void apply_world_delete(const string& path)
    {
        if (path.empty() || !spartan::FileSystem::Exists(path))
        {
            return;
        }

        const string resources =
            spartan::World::GetResourceDirectory(path);
        const string preview = authored_preview_path(path);
        const string generated_preview =
            WorldPreviews::GetPreviewPath(path);

        spartan::FileSystem::Delete(path);
        if (
            !resources.empty() &&
            spartan::FileSystem::Exists(resources)
        )
        {
            spartan::FileSystem::Delete(resources);
        }
        if (spartan::FileSystem::Exists(preview))
        {
            spartan::FileSystem::Delete(preview);
        }
        if (
            !is_same_world_path(preview, generated_preview) &&
            spartan::FileSystem::Exists(generated_preview)
        )
        {
            spartan::FileSystem::Delete(generated_preview);
        }

        WorldPreviews::Invalidate(path);
        relocate_world_recency(path, "");
        refresh_world_list("");
    }

    void apply_world_duplicate(const string& path)
    {
        if (path.empty() || !spartan::FileSystem::Exists(path))
        {
            return;
        }

        const string new_path = unique_copy_world_path(path);
        if (!spartan::FileSystem::CopyFileFromTo(path, new_path))
        {
            SP_LOG_ERROR(
                "Failed to duplicate world: %s",
                path.c_str()
            );
            return;
        }

        const string new_name =
            spartan::FileSystem::GetFileNameWithoutExtensionFromFilePath(
                new_path
            );
        write_world_display_name(new_path, new_name);

        copy_directory_if_exists(
            spartan::World::GetResourceDirectory(path),
            spartan::World::GetResourceDirectory(new_path)
        );

        const string old_preview = authored_preview_path(path);
        const string new_preview = authored_preview_path(new_path);
        if (spartan::FileSystem::Exists(old_preview))
        {
            spartan::FileSystem::CopyFileFromTo(old_preview, new_preview);
        }

        refresh_world_list(new_path);
    }

    void process_pending_world_actions()
    {
        if (!pending_rename_path.empty())
        {
            const string path = pending_rename_path;
            const string name = pending_rename_name;
            pending_rename_path.clear();
            pending_rename_name.clear();
            apply_world_rename(path, name);
        }

        if (!pending_duplicate_path.empty())
        {
            const string path = pending_duplicate_path;
            pending_duplicate_path.clear();
            apply_world_duplicate(path);
        }
    }

    void draw_delete_confirmation()
    {
        if (pending_delete_path.empty())
        {
            return;
        }

        const char* title = "Delete world?";
        if (!ImGui::IsPopupOpen(title))
        {
            ImGui::OpenPopup(title);
        }

        ImGui::SetNextWindowPos(
            ImGui::GetMainViewport()->GetWorkCenter(),
            ImGuiCond_Appearing,
            ImVec2(0.5f, 0.5f)
        );

        if (
            ImGui::BeginPopupModal(
                title,
                nullptr,
                ImGuiWindowFlags_AlwaysAutoResize |
                ImGuiWindowFlags_NoDocking
            )
        )
        {
            const string leaf =
                spartan::FileSystem::GetFileNameFromFilePath(
                    pending_delete_path
                );
            ImGui::Text("Delete %s from disk?", leaf.c_str());
            ImGui::TextDisabled(
                "The world file, preview and resources folder go with it."
            );
            if (is_loaded_world(pending_delete_path))
            {
                ImGui::Dummy(ImVec2(0.0f, scaled(4.0f)));
                ImGui::TextDisabled(
                    "This world is currently open. Saving will recreate it."
                );
            }

            ImGui::Dummy(ImVec2(0.0f, scaled(8.0f)));
            if (launcher_button("Delete", ImVec2(scaled(96.0f), 0.0f), true))
            {
                const string path = pending_delete_path;
                pending_delete_path.clear();
                ImGui::CloseCurrentPopup();
                apply_world_delete(path);
            }
            ImGui::SameLine(0.0f, scaled(8.0f));
            if (launcher_button("Cancel", ImVec2(scaled(96.0f), 0.0f)))
            {
                pending_delete_path.clear();
                ImGui::CloseCurrentPopup();
            }

            ImGui::EndPopup();
        }
    }

    void draw_world_context_menu(int world_index)
    {
        if (
            world_index < 0 ||
            world_index >= static_cast<int>(world_files.size())
        )
        {
            return;
        }

        if (!ImGui::BeginPopupContextItem("##world_context"))
        {
            return;
        }

        const spartan::WorldMetadata& world = world_files[world_index];
        select_visible_index(
            visible_position_from_world_index(world_index)
        );

        ImGui::TextDisabled("%s", world.name.c_str());
        ImGui::Separator();

        if (ImGui::MenuItem("Open", "Enter"))
        {
            load_selected_world();
        }
        if (ImGui::MenuItem("Rename", "F2"))
        {
            start_world_rename(world_index);
        }
        if (ImGui::MenuItem("Duplicate"))
        {
            pending_duplicate_path = world.file_path;
        }

        ImGui::Separator();
        if (ImGui::MenuItem("Copy path"))
        {
            ImGui::SetClipboardText(world.file_path.c_str());
        }
        if (ImGui::MenuItem("Show in explorer"))
        {
            error_code error;
            const filesystem::path absolute = filesystem::absolute(
                filesystem::path(
                    spartan::FileSystem::GetDirectoryFromFilePath(
                        world.file_path
                    )
                ),
                error
            );
            if (!error)
            {
                spartan::FileSystem::OpenUrl(
                    "file:///" + absolute.generic_string()
                );
            }
        }

        ImGui::Separator();
        if (ImGui::MenuItem("Delete", "Del"))
        {
            pending_delete_path = world.file_path;
        }

        ImGui::EndPopup();
    }

    // recursive like the launcher scan, so worlds the launcher can list are never reported as missing
    bool directory_has_world_file(const string& directory, unordered_set<string>& visited)
    {
        error_code error;
        if (!filesystem::is_directory(directory, error) || error)
        {
            return false;
        }

        const auto canonical = filesystem::canonical(directory, error);
        if (error || !visited.insert(canonical.generic_string()).second)
        {
            return false;
        }

        vector<string> subdirectories;
        for (const auto& entry : filesystem::directory_iterator(directory, filesystem::directory_options::skip_permission_denied, error))
        {
            if (error)
            {
                break;
            }

            error_code entry_error;
            if (entry.is_regular_file(entry_error) && !entry_error)
            {
                if (spartan::FileSystem::IsEngineWorldFile(entry.path().generic_string()))
                {
                    return true;
                }
            }
            else if (entry.is_directory(entry_error) && !entry_error)
            {
                if (!is_asset_only_directory(entry.path().filename().string()))
                {
                    subdirectories.push_back(entry.path().generic_string());
                }
            }
        }

        for (const string& subdirectory : subdirectories)
        {
            if (directory_has_world_file(subdirectory, visited))
            {
                return true;
            }
        }

        return false;
    }

    bool has_worlds_on_disk()
    {
        unordered_set<string> visited;
        for (const char* directory : { "worlds", "../worlds" })
        {
            if (directory_has_world_file(directory, visited))
            {
                return true;
            }
        }

        return false;
    }

    void show_world_list()
    {
        visible_download_prompt = false;
        visible_world_list      = true;
        scan_for_world_files();
    }

    void download_and_extract()
    {
        // decided from what is on disk now, not when the prompt opened, a retry may find the content already there
        downloaded_and_extracted   = Updates::IsProjectInstalled();
        const bool include_project = !downloaded_and_extracted;
        const bool include_worlds  = !has_worlds_on_disk();
        download_failed            = false;
        download_failed_worlds     = false;
        if (!include_project && !include_worlds)
        {
            show_world_list();
            return;
        }

        visible_download_prompt = false;
        Updates::InstallContent(include_project, include_worlds);
    }

    void prompt_text_centered(const char* text)
    {
        float text_w = ImGui::CalcTextSize(text).x;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - text_w) * 0.5f);
        ImGui::TextDisabled("%s", text);
    }

    // margin on each side of the failure reason, and the gap above and below it
    const float prompt_reason_margin = 28.0f;
    const float prompt_reason_gap    = 4.0f;

    void render_prompt_body(const char* body_0, const char* body_1, const string& reason, const char* primary_label, const char* secondary_label, void (*primary_action)(), void (*secondary_action)())
    {
        ImGui::SetCursorPosY(scaled(38.0f));
        prompt_text_centered(body_0);
        if (!reason.empty())
        {
            // in full and in the regular text color, this is what a screenshot of a failed install has to show
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + scaled(prompt_reason_gap));
            ImGui::SetCursorPosX(scaled(prompt_reason_margin));
            ImGui::PushTextWrapPos(ImGui::GetWindowWidth() - scaled(prompt_reason_margin));
            ImGui::TextUnformatted(reason.c_str());
            ImGui::PopTextWrapPos();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + scaled(prompt_reason_gap));
        }
        prompt_text_centered(body_1);

        ImGui::Dummy(ImVec2(0.0f, scaled(18.0f)));

        float button_w = scaled(148.0f);
        float total_w  = button_w * 2.0f + scaled(10.0f);
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - total_w) * 0.5f);

        if (launcher_button(primary_label, ImVec2(button_w, 0.0f), true))
        {
            primary_action();
        }

        ImGui::SameLine(0.0f, scaled(10.0f));
        if (launcher_button(secondary_label, ImVec2(button_w, 0.0f)))
        {
            secondary_action();
        }
    }

    void skip_download_prompt()
    {
        visible_download_prompt = false;
        download_failed         = false;

        // whatever is already extracted stays usable, a declined or failed download should not hide it
        if (Updates::IsProjectInstalled() || has_worlds_on_disk())
        {
            worlds_prompt_declined = true;
            show_world_list();
        }
    }

    void window_download_prompt()
    {
        if (!visible_download_prompt)
        {
            return;
        }

        update_colors();

        // a failed install says why, the prompt grows to fit the reason
        string reason;
        float reason_height = 0.0f;
        if (download_failed)
        {
            reason        = download_error.empty() ? "No reason was recorded, see logs/log.txt." : download_error;
            reason_height = ImGui::CalcTextSize(reason.c_str(), nullptr, false, scaled(500.0f - prompt_reason_margin * 2.0f)).y + ImGui::GetStyle().ItemSpacing.y + scaled(prompt_reason_gap) * 2.0f;
        }

        ImGui::SetNextWindowPos(editor->GetWidget<Viewport>()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(scaled(500.0f), scaled(150.0f) + reason_height), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, scaled(panel_rounding));
        const bool project_failed = download_failed && !download_failed_worlds;
        const char* title         = project_failed ? "Download project assets###download_prompt" : "Download starter worlds###download_prompt";
        if (ImGui::Begin(title, &visible_download_prompt,
            ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoResize))
        {
            draw_panel_background(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x, ImGui::GetWindowPos().y + ImGui::GetWindowSize().y));
            const char* body_0 = "No default worlds are present.";
            const char* body_1 = "Download the project assets and the worlds from GitHub.";
            if (project_failed)
            {
                body_0 = "Installing the project assets failed.";
                body_1 = "Retry resumes any partial download. The full log is logs/log.txt.";
            }
            else if (download_failed)
            {
                body_0 = "Downloading the worlds from GitHub failed.";
                body_1 = "Retry fetches only what is missing. The full log is logs/log.txt.";
            }
            else if (prompt_missing_worlds_only)
            {
                body_0 = "The world files are missing.";
                body_1 = "Download them from GitHub into ../worlds, like a clone.";
            }
            render_prompt_body(body_0, body_1, reason, download_failed ? "Retry" : "Download", "Not now", download_and_extract, skip_download_prompt);
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    void load_selected_world()
    {
        if (selected_index >= 0 && selected_index < static_cast<int>(world_files.size()))
        {
            const string world_path = world_files[selected_index].file_path;
            if (!spartan::World::LoadFromFile(world_path))
            {
                return;
            }
            record_world_opened(world_path);
            WorldPreviews::RequestGeneration(world_path);
        }
        visible_world_list = false;
    }

    void draw_world_preview(const spartan::WorldMetadata& world, const ImVec2& min_pos, const ImVec2& max_pos, float rounding)
    {
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        spartan::RHI_Texture* preview_tex = WorldPreviews::GetTexture(world.file_path);
        const spartan::Icon& world_icon   = spartan::ResourceCache::GetIcon(spartan::IconType::World);

        draw_list->AddRectFilled(min_pos, max_pos, colors.preview_bg, rounding);

        if (preview_tex && preview_tex->GetRhiResource())
        {
            // Fill cards and the larger detail preview without stretching the scene.
            const float image_aspect = static_cast<float>(preview_tex->GetWidth()) / preview_tex->GetHeight();
            const float frame_aspect = (max_pos.x - min_pos.x) / (max_pos.y - min_pos.y);
            ImVec2 uv_min(0.0f, 0.0f);
            ImVec2 uv_max(1.0f, 1.0f);
            if (image_aspect > frame_aspect)
            {
                uv_min.x = (1.0f - frame_aspect / image_aspect) * 0.5f;
                uv_max.x = 1.0f - uv_min.x;
            }
            else
            {
                uv_min.y = (1.0f - image_aspect / frame_aspect) * 0.5f;
                uv_max.y = 1.0f - uv_min.y;
            }
            draw_list->AddImageRounded(
                reinterpret_cast<ImTextureID>(preview_tex),
                min_pos,
                max_pos,
                uv_min,
                uv_max,
                IM_COL32(255, 255, 255, 255),
                rounding
            );
            return;
        }

        if (!world_icon.texture || !world_icon.texture->GetRhiResource())
        {
            return;
        }

        float icon_size = min(max_pos.x - min_pos.x, max_pos.y - min_pos.y) * 0.38f;
        ImVec2 icon_min = ImVec2(min_pos.x + (max_pos.x - min_pos.x - icon_size) * 0.5f, min_pos.y + (max_pos.y - min_pos.y - icon_size) * 0.5f);
        ImVec2 icon_max = ImVec2(icon_min.x + icon_size, icon_min.y + icon_size);
        draw_list->AddImage(
            reinterpret_cast<ImTextureID>(world_icon.texture),
            icon_min,
            icon_max,
            ImVec2(world_icon.uv_min.x, world_icon.uv_min.y),
            ImVec2(world_icon.uv_max.x, world_icon.uv_max.y),
            IM_COL32(255, 255, 255, 190)
        );
    }

    bool draw_world_card(int world_index, float card_w, float card_h)
    {
        const spartan::WorldMetadata& world = world_files[world_index];
        ImGui::PushID(world_index);

        ImVec2 card_min = ImGui::GetCursorScreenPos();
        ImVec2 card_max = ImVec2(card_min.x + card_w, card_min.y + card_h);
        ImGui::InvisibleButton(
            "##world_card",
            ImVec2(card_w, card_h),
            ImGuiButtonFlags_MouseButtonLeft |
            ImGuiButtonFlags_MouseButtonRight
        );
        const ImGuiID card_id = ImGui::GetItemID();
        const ImVec2 cursor_after_card = ImGui::GetCursorScreenPos();

        bool is_hovered  = ImGui::IsItemHovered();
        bool is_selected = selected_index == world_index;
        bool loaded      = false;
        const bool renaming =
            is_same_world_path(rename_world_path, world.file_path);

        if (is_selected && scroll_to_selection)
        {
            ImGui::SetScrollHereY(0.5f);
            scroll_to_selection = false;
        }

        if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
        {
            select_visible_index(
                visible_position_from_world_index(world_index)
            );
        }

        if (
            !renaming &&
            ImGui::IsItemClicked(ImGuiMouseButton_Left)
        )
        {
            float now = static_cast<float>(ImGui::GetTime());
            if (last_click_index == world_index && (now - last_click_time) < 0.4f)
            {
                selected_index = world_index;
                load_selected_world();
                loaded = true;
            }
            else
            {
                last_click_time = now;
                last_click_index = world_index;
                select_visible_index(visible_position_from_world_index(world_index));
            }
        }

        draw_world_context_menu(world_index);

        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        ImGui::EditorUi::draw_card(
            card_min,
            card_max,
            is_hovered,
            is_selected,
            card_rounding,
            card_id
        );

        float pad       = scaled(card_padding);
        ImVec2 image_min = ImVec2(card_min.x + pad, card_min.y + pad);
        ImVec2 image_max = ImVec2(card_max.x - pad, card_min.y + card_h * card_image_share);
        draw_world_preview(world, image_min, image_max, scaled(6.0f));

        ImVec2 text_min = ImVec2(card_min.x + pad, image_max.y + scaled(12.0f));
        ImVec2 text_max = ImVec2(card_max.x - pad, card_max.y - pad);
        draw_list->PushClipRect(text_min, text_max, true);

        ImFont* title_font = Editor::font_bold ? Editor::font_bold : ImGui::GetFont();
        float title_size   = ImGui::GetFontSize();
        float body_size    = ImGui::GetFontSize() * 0.82f;
        float path_size    = ImGui::GetFontSize() * 0.72f;
        float title_y      = text_min.y;

        if (renaming)
        {
            ImGui::SetCursorScreenPos(ImVec2(text_min.x, title_y));
            ImGui::SetNextItemWidth(max(1.0f, text_max.x - text_min.x));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, scaled(3.0f));
            ImGui::PushStyleVar(
                ImGuiStyleVar_FramePadding,
                scaled_vec(4.0f, 1.0f)
            );
            if (rename_request_focus)
            {
                ImGui::SetKeyboardFocusHere();
                rename_request_focus = false;
            }

            const bool committed = ImGui::InputText(
                "##world_rename",
                &rename_buffer,
                ImGuiInputTextFlags_EnterReturnsTrue |
                ImGuiInputTextFlags_AutoSelectAll
            );
            const bool deactivated = ImGui::IsItemDeactivated();
            const bool cancelled = ImGui::IsKeyPressed(ImGuiKey_Escape);
            ImGui::PopStyleVar(2);

            if (cancelled)
            {
                rename_world_path.clear();
            }
            else if (committed || deactivated)
            {
                pending_rename_path = world.file_path;
                pending_rename_name = rename_buffer;
                rename_world_path.clear();
            }

            ImGui::SetCursorScreenPos(cursor_after_card);
        }
        else
        {
            draw_list->AddText(
                title_font,
                title_size,
                ImVec2(text_min.x, title_y),
                colors.text_primary,
                world.name.c_str()
            );
        }

        string source = source_label(world.file_path);
        ImVec2 source_size = ImGui::CalcTextSize(source.c_str());
        ImVec2 chip_min    = ImVec2(text_min.x, text_max.y - source_size.y - scaled(6.0f));
        ImVec2 chip_max    = ImVec2(chip_min.x + source_size.x + scaled(14.0f), text_max.y);

        // as many whole lines as fit between the title and the chip, the details panel has the full text
        float desc_y = title_y + ImGui::GetTextLineHeightWithSpacing();
        const char* description = world.description.empty() ? "No description yet" : world.description.c_str();
        const int description_lines = max(1, static_cast<int>((chip_min.y - scaled(6.0f) - desc_y) / (body_size + scaled(2.0f))));
        draw_text_clamped(draw_list, ImGui::GetFont(), body_size, ImVec2(text_min.x, desc_y), text_max.x - text_min.x, description_lines, colors.text_muted, description);

        draw_list->AddRectFilled(chip_min, chip_max, colors.chip_bg, (chip_max.y - chip_min.y) * 0.5f);
        draw_list->AddText(ImGui::GetFont(), path_size, ImVec2(chip_min.x + scaled(7.0f), chip_min.y + scaled(3.0f)), colors.text_muted, source.c_str());

        draw_list->PopClipRect();

        if (is_work_in_progress(world))
        {
            const char* status = "wip";
            ImVec2 status_size = ImGui::CalcTextSize(status);
            ImVec2 chip_min    = ImVec2(image_min.x + scaled(8.0f), image_min.y + scaled(8.0f));
            ImVec2 chip_max    = ImVec2(chip_min.x + status_size.x + scaled(14.0f), chip_min.y + status_size.y + scaled(6.0f));

            draw_list->AddRectFilled(chip_min, chip_max, colors.warning, (chip_max.y - chip_min.y) * 0.5f);
            draw_list->AddText(ImVec2(chip_min.x + scaled(7.0f), chip_min.y + scaled(3.0f)), IM_COL32(0, 0, 0, 255), status);
        }

        if (
            !renaming &&
            ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)
        )
        {
            ImGui::SetTooltip("%s\n%s", world.name.c_str(), world.file_path.c_str());
        }

        ImGui::PopID();
        return loaded;
    }

    void render_card_grid_world_files(float content_width)
    {
        if (visible_indices.empty())
        {
            ImVec2 region = ImGui::GetContentRegionAvail();
            ImVec2 pos    = ImGui::GetCursorScreenPos();
            ImVec2 center = ImVec2(pos.x + region.x * 0.5f, pos.y + region.y * 0.42f);
            ImDrawList* draw = ImGui::GetWindowDrawList();

            const char* message = initial_scan.valid() ? "Looking for worlds..." : search_filter.IsActive() ? "No worlds match your search" : "No worlds found on disk";
            ImVec2 message_size = ImGui::CalcTextSize(message);
            float marker_half   = scaled(38.0f);
            draw->AddRectFilled(ImVec2(center.x - marker_half, center.y - marker_half), ImVec2(center.x + marker_half, center.y + marker_half), colors.preview_bg, scaled(8.0f));
            draw->AddText(ImVec2(center.x - message_size.x * 0.5f, center.y + scaled(52.0f)), colors.text_muted, message);
            return;
        }

        float spacing = scaled(card_spacing);
        float card_w  = scaled(card_width_base);
        float card_h  = scaled(card_height_base);
        visible_columns = max(1, static_cast<int>((content_width + spacing) / (card_w + spacing)));
        card_w = floorf((content_width - spacing * static_cast<float>(visible_columns - 1)) / static_cast<float>(visible_columns));

        int col = 0;
        for (int world_index : visible_indices)
        {
            if (col > 0)
            {
                ImGui::SameLine(0.0f, spacing);
            }

            if (draw_world_card(world_index, card_w, card_h))
            {
                return;
            }

            col++;
            if (col >= visible_columns)
            {
                col = 0;
            }
        }
    }

    void draw_header(float content_w)
    {
        const float start_x = ImGui::GetCursorPosX();
        const float start_y = ImGui::GetCursorPosY();
        ImGui::EditorUi::micro_label("Spartan Engine", ImGui::Style::color_accent_1, Editor::font_bold);
        if (Editor::font_bold)
        {
            ImGui::PushFont(Editor::font_bold, scaled(30.0f));
        }
        ImGui::TextUnformatted("Your worlds");
        if (Editor::font_bold)
        {
            ImGui::PopFont();
        }
        ImGui::TextDisabled("Double click a world to open it. New here? Press F1 for the documentation.");
        const float after_y = ImGui::GetCursorPosY();

        // top right utility cluster, level with the title: controls and documentation live together
        const char* controls_label = "Controls";
        const char* docs_label     = "Documentation (F1)";
        const float controls_w     = ImGui::CalcTextSize(controls_label).x + scaled(32.0f);
        const float docs_w         = ImGui::CalcTextSize(docs_label).x + scaled(36.0f);
        const float cluster_gap    = scaled(8.0f);
        const float cluster_w      = controls_w + cluster_gap + docs_w;
        ImGui::SetCursorPos(ImVec2(start_x + content_w - cluster_w, start_y + scaled(6.0f)));
        if (launcher_button(controls_label, ImVec2(controls_w, 0.0f)))
        {
            *GeneralWindows::GetVisibilityWindowControls() = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Editor, camera and vehicle shortcuts (Ctrl+P).");
        }
        ImGui::SameLine(0.0f, cluster_gap);
        if (launcher_button(docs_label, ImVec2(docs_w, 0.0f)))
        {
            open_documentation();
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Guides for the editor, worlds, terrain, scripting and more, readable inside the engine.");
        }
        ImGui::SetCursorPos(ImVec2(start_x, after_y));

        string count = search_filter.IsActive() ? to_string(visible_indices.size()) + " of " + to_string(world_files.size()) + " worlds" : to_string(world_files.size()) + " worlds";
        float count_w        = ImGui::CalcTextSize(count.c_str()).x + scaled(16.0f);
        float button_w       = scaled(92.0f);
        float check_button_w = scaled(132.0f);
        float search_w       = max(scaled(220.0f), content_w - count_w - button_w - check_button_w - scaled(36.0f));

        ImGui::Dummy(ImVec2(0.0f, scaled(6.0f)));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, scaled(6.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, scaled_vec(12.0f, 8.0f));
        ImGui::SetNextItemWidth(search_w);
        ImGui::SetNextItemShortcut(ImGuiMod_Ctrl | ImGuiKey_F, ImGuiInputFlags_Tooltip);
        if (ImGui::InputTextWithHint("##world_search", "Search worlds", search_filter.InputBuf, IM_ARRAYSIZE(search_filter.InputBuf), ImGuiInputTextFlags_EscapeClearsAll))
        {
            search_filter.Build();
            rebuild_visible_indices();
        }
        ImGui::PopStyleVar(2);

        ImGui::SameLine(0.0f, scaled(8.0f));
        if (launcher_button("Refresh", ImVec2(button_w, 0.0f)))
        {
            WorldPreviews::InvalidateAll();
            scan_for_world_files();
            rebuild_visible_indices();
        }

        ImGui::SameLine(0.0f, scaled(8.0f));
        const Updates::CheckStatus status = Updates::GetCheckStatus();
        const bool checking               = status == Updates::CheckStatus::Checking || Updates::IsBusy();
        const char* check_label           = "Check updates###check_updates";
        if (checking)
        {
            check_label = "Checking...###check_updates";
        }
        else if (status == Updates::CheckStatus::UpToDate)
        {
            check_label = "Up to date###check_updates";
        }
        else if (status == Updates::CheckStatus::Failed)
        {
            check_label = "Check failed###check_updates";
        }
        ImGui::BeginDisabled(checking || spartan::Engine::IsProjectMode());
        if (launcher_button(check_label, ImVec2(check_button_w, 0.0f)))
        {
            Updates::CheckNow();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            const char* tooltip = Updates::IsWorldsDirectoryAClone() ? "Check GitHub for a newer engine build and project package. The worlds are a git clone, use git pull for them." : "Check GitHub for a newer engine build, project package and worlds.";
            if (spartan::Engine::IsProjectMode())
                ImGui::SetTooltip("This project manages its own engine and content updates.");
            else
                ImGui::SetTooltip("%s", status == Updates::CheckStatus::Failed ? "GitHub could not be reached or answered unexpectedly, see the log for details." : tooltip);
        }

        ImGui::SameLine(0.0f, scaled(8.0f));
        ImGui::SetCursorPosX(start_x + content_w - count_w);
        draw_chip(count.c_str(), colors.chip_bg, colors.text_muted);
    }

    void draw_detail_panel(float width, float height)
    {
        begin_panel("##world_details", ImVec2(width, height));

        const spartan::WorldMetadata* world = selected_world();
        if (!world)
        {
            ImGui::TextDisabled("Select a world to see details.");
            end_panel();
            return;
        }

        float content_height = max(scaled(120.0f), height - scaled(66.0f));
        ImGui::BeginChild("##world_details_content", ImVec2(width - scaled(28.0f), content_height), false);

        ImVec2 preview_min = ImGui::GetCursorScreenPos();
        ImVec2 preview_max = ImVec2(preview_min.x + width - scaled(28.0f), preview_min.y + scaled(170.0f));
        draw_world_preview(*world, preview_min, preview_max, 0.0f);
        ImGui::Dummy(ImVec2(width - scaled(28.0f), scaled(170.0f)));

        ImGui::Dummy(ImVec2(0.0f, scaled(12.0f)));

        string source = source_label(world->file_path);
        draw_chip(source.c_str(), colors.chip_bg, colors.text_muted);
        if (is_work_in_progress(*world))
        {
            ImGui::SameLine(0.0f, scaled(8.0f));
            draw_chip("work in progress", colors.warning, IM_COL32(0, 0, 0, 255));
        }

        ImGui::Dummy(ImVec2(0.0f, scaled(8.0f)));
        if (Editor::font_bold)
        {
            ImGui::PushFont(Editor::font_bold, scaled(20.0f));
        }
        ImGui::TextUnformatted(world->name.c_str());
        if (Editor::font_bold)
        {
            ImGui::PopFont();
        }

        if (!world->description.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(colors.text_muted));
            ImGui::TextWrapped("%s", world->description.c_str());
            ImGui::PopStyleColor();
        }
        else
        {
            ImGui::TextDisabled("No description yet");
        }

        ImGui::Dummy(ImVec2(0.0f, scaled(14.0f)));
        ImGui::EditorUi::micro_label("Location", ImGui::Style::color_text_faint, Editor::font_bold);
        ImGui::PushTextWrapPos();
        ImGui::PushFont(Editor::font_mono, 0.0f);
        ImGui::TextColored(ImGui::Style::color_text_muted, "%s", world->file_path.c_str());
        ImGui::PopFont();
        ImGui::PopTextWrapPos();

        ImGui::Dummy(ImVec2(0.0f, scaled(14.0f)));
        ImGui::EditorUi::micro_label("Shortcuts", ImGui::Style::color_text_faint, Editor::font_bold);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(colors.text_muted));
        ImGui::TextWrapped("Enter opens, F2 renames, Del deletes, right click for more. F1 opens the documentation.");
        ImGui::PopStyleColor();

        ImGui::EndChild();

        float footer_w = width - scaled(28.0f);
        ImGui::SetCursorPosX(scaled(14.0f));
        if (launcher_button("Open World", ImVec2(footer_w, 0.0f), true))
        {
            load_selected_world();
        }

        end_panel();
    }

    void handle_keyboard()
    {
        if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
        {
            return;
        }

        const bool renaming = !rename_world_path.empty();
        const bool popup_open = ImGui::IsPopupOpen(
            "",
            ImGuiPopupFlags_AnyPopupId
        );

        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            if (!renaming && !popup_open)
            {
                visible_world_list = false;
            }
            return;
        }

        if (renaming || popup_open || ImGui::GetIO().WantTextInput)
        {
            return;
        }

        if (visible_indices.empty())
        {
            return;
        }

        int target = selected_visible_index;
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false))
        {
            target++;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false))
        {
            target--;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, false))
        {
            target += visible_columns;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, false))
        {
            target -= visible_columns;
        }

        if (target != selected_visible_index)
        {
            select_visible_index(target);
            scroll_to_selection = true;
        }

        if (ImGui::IsKeyPressed(ImGuiKey_F2, false))
        {
            start_world_rename(selected_index);
            return;
        }

        if (ImGui::IsKeyPressed(ImGuiKey_Delete, false))
        {
            if (
                selected_index >= 0 &&
                selected_index < static_cast<int>(world_files.size())
            )
            {
                pending_delete_path = world_files[selected_index].file_path;
            }
            return;
        }

        if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
        {
            load_selected_world();
        }
    }

    void window_world_list()
    {
        static bool was_visible     = false;
        static int placement_frames = 0;
        // an update prompt or install takes the launcher's place, the launcher stays open and returns after it
        if (!visible_world_list || Updates::IsPromptVisible() || Updates::IsBusy())
        {
            was_visible = false;
            return;
        }

        update_colors();

        // every open starts centered on the viewport and fully on screen, a restored ini position can sit off screen,
        // placement is held for a few frames since the docked viewport has no final position on the frames it opens
        if (!was_visible)
        {
            placement_frames = 10;
        }
        was_visible = true;
        const ImGuiCond placement_cond = placement_frames > 0 ? ImGuiCond_Always : ImGuiCond_Appearing;
        placement_frames = max(placement_frames - 1, 0);

        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        const ImVec2 available(viewport->WorkSize.x * 0.92f, viewport->WorkSize.y * 0.92f);
        const ImVec2 size(min(scaled(1440.0f), available.x), min(scaled(880.0f), available.y));
        const spartan::math::Vector2 center = editor->GetWidget<Viewport>()->GetCenter();
        const ImVec2 work_min = viewport->WorkPos;
        const ImVec2 work_max = ImVec2(viewport->WorkPos.x + viewport->WorkSize.x, viewport->WorkPos.y + viewport->WorkSize.y);
        const ImVec2 position(
            clamp(center.x - size.x * 0.5f, work_min.x, max(work_min.x, work_max.x - size.x)),
            clamp(center.y - size.y * 0.5f, work_min.y, max(work_min.y, work_max.y - size.y))
        );
        ImGui::SetNextWindowSize(size, placement_cond);
        ImGui::SetNextWindowSizeConstraints(scaled_vec(480.0f, 320.0f), ImVec2(FLT_MAX, FLT_MAX));
        ImGui::SetNextWindowPos(position, placement_cond);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, scaled_vec(16.0f, 16.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, scaled(panel_rounding));
        ImGuiWindowFlags flags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse;
        if (ImGui::Begin("World Launcher", &visible_world_list, flags))
        {
            if (spartan::FileSystem::IsDirectoryEmpty(spartan::ResourceCache::GetProjectDirectory()))
            {
                visible_world_list      = false;
                visible_download_prompt = true;
                ImGui::End();
                ImGui::PopStyleVar(2);
                return;
            }

            float content_w = ImGui::GetContentRegionAvail().x;
            rebuild_visible_indices();
            draw_header(content_w);
            ImGui::Dummy(ImVec2(0.0f, scaled(10.0f)));
            handle_keyboard();

            ImVec2 remaining = ImGui::GetContentRegionAvail();
            float panels_h = max(scaled(260.0f), remaining.y);
            float details_w  = min(scaled(details_width_base), max(scaled(320.0f), remaining.x * 0.32f));
            float grid_w     = remaining.x - details_w - scaled(section_spacing);
            if (grid_w < scaled(300.0f))
            {
                grid_w    = remaining.x;
                details_w = remaining.x;
            }

            begin_panel("##world_grid_panel", ImVec2(grid_w, panels_h));
            {
                ImGui::BeginChild("##world_grid_scroll", ImVec2(grid_w - scaled(28.0f), panels_h - scaled(28.0f)), false);
                render_card_grid_world_files(ImGui::GetContentRegionAvail().x);
                ImGui::EndChild();
            }
            end_panel();

            if (details_w != remaining.x)
            {
                ImGui::SameLine(0.0f, scaled(section_spacing));
                draw_detail_panel(details_w, panels_h);
            }
            else
            {
                ImGui::Dummy(ImVec2(0.0f, scaled(section_spacing)));
                draw_detail_panel(details_w, scaled(430.0f));
            }

            process_pending_world_actions();
            draw_delete_confirmation();
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
    }
}

void WorldSelector::Initialize(Editor* editor_in)
{
    editor = editor_in;
    load_world_recency();

    downloaded_and_extracted = Updates::IsProjectInstalled();

    if (downloaded_and_extracted)
    {
        initial_scan = spartan::ThreadPool::RunDetached(collect_world_files);
    }
}

void WorldSelector::Tick()
{
    apply_initial_scan_if_ready();

    const Updates::InstallResult result = Updates::TakeInstallResult();
    if (result == Updates::InstallResult::Installed)
    {
        downloaded_and_extracted = true;
        show_world_list();
    }
    else if (result != Updates::InstallResult::None)
    {
        download_failed          = true;
        download_failed_worlds   = result == Updates::InstallResult::WorldsFailed;
        download_error           = Updates::GetInstallError();
        downloaded_and_extracted = Updates::IsProjectInstalled();
        visible_download_prompt  = true;
    }

    // a world loading from anywhere else (menu, mcp, command line) makes the launcher redundant
    static bool was_loading = false;
    const bool is_loading   = spartan::World::IsLoadingFromFile();
    if (is_loading && !was_loading)
    {
        visible_world_list = false;
    }
    was_loading = is_loading;

    window_download_prompt();
    window_world_list();
}

bool WorldSelector::GetVisible()
{
    return visible_world_list || visible_download_prompt;
}

void WorldSelector::SetVisible(bool visibility)
{
    visible_world_list      = false;
    visible_download_prompt = false;

    if (!visibility)
    {
        return;
    }

    // a release download has the executables but not the repository's worlds/ directory
    const bool installing = Updates::IsBusy();
    if (!installing)
    {
        download_failed = false;
    }
    downloaded_and_extracted   = Updates::IsProjectInstalled();
    const bool worlds_missing  = !worlds_prompt_declined && !has_worlds_on_disk();
    prompt_missing_worlds_only = downloaded_and_extracted && worlds_missing;
    if (!spartan::Engine::IsProjectMode() && !installing && (!downloaded_and_extracted || worlds_missing))
    {
        visible_download_prompt = true;
        return;
    }

    visible_world_list = true;
    // while the startup scan is still running its result is fresh enough, rescanning would block the frame
    if (!initial_scan.valid())
    {
        scan_for_world_files();
    }
    selected_index         = world_files.empty() ? -1 : 0;
    selected_visible_index = 0;
    last_click_index       = -1;
    last_click_time        = -1.0f;
    scroll_to_selection    = true;
}

void WorldSelector::ShowDownloadPromptIfNeeded()
{
    if (spartan::Engine::IsProjectMode() || Updates::IsBusy())
    {
        return;
    }

    download_failed            = false;
    downloaded_and_extracted   = Updates::IsProjectInstalled();
    const bool worlds_missing  = !worlds_prompt_declined && !has_worlds_on_disk();
    prompt_missing_worlds_only = downloaded_and_extracted && worlds_missing;
    if (!downloaded_and_extracted || worlds_missing)
    {
        visible_download_prompt = true;
    }
}

const vector<spartan::WorldMetadata>& WorldSelector::GetWorlds()
{
    return world_files;
}

bool WorldSelector::IsRecent(const string& file_path)
{
    return world_last_opened.find(normalize_world_path(file_path)) != world_last_opened.end();
}

bool WorldSelector::OpenWorld(const string& file_path)
{
    if (file_path.empty() || !spartan::World::LoadFromFile(file_path))
    {
        return false;
    }

    record_world_opened(file_path);
    WorldPreviews::RequestGeneration(file_path);
    visible_world_list = false;
    return true;
}
