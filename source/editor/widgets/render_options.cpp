/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ========================
#include "pch.h"
#include "render_options.h"
#include "core/timer.h"
#include "rhi/device.h"
#include "rhi/vendor_technology.h"
#include "rhi/frame_generation.h"
#include "rendering/renderer.h"
#include "world/world.h"
#include "../imgui/imgui_extension.h"
//===================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan;
using namespace spartan::math;
//============================

namespace
{
    namespace ui    = ImGui::EditorUi;
    namespace style = ImGui::Style;

    vector<DisplayMode> display_modes;
    ImGuiTextFilter filter;

    // one page, many sections: while filtering a section draws its header only once a row survives,
    // so sections without a match disappear instead of leaving empty headers behind
    struct Section
    {
        const char* title   = nullptr;
        string summary;
        bool default_open   = true;
        bool title_matches  = false;
        bool header_drawn   = false;
        bool table_open     = false;
    };
    Section section;
    const char* row_cvar       = nullptr;
    uint32_t visible_row_count = 0;

    const float fps_unlocked = 10000.0f;
    const char* separator    = "  \xC2\xB7  "; // middle dot

    //= CVARS ==================================================================
    // switches are stored as either bool or float, the panel shows both as a number
    float cvar_get(const char* name)
    {
        if (const bool* value = ConsoleRegistry::Get().TryGetAs<bool>(name))
        {
            return *value ? 1.0f : 0.0f;
        }
        return ConsoleRegistry::Get().GetAs<float>(name);
    }

    // only write on user interaction, otherwise an async cvar update (eg world load) can be reverted
    void cvar_write(const char* name, const float value)
    {
        const bool is_bool = ConsoleRegistry::Get().TryGetAs<bool>(name) != nullptr;
        ConsoleRegistry::Get().SetValueFromString(name, is_bool ? (value != 0.0f ? "true" : "false") : to_string(value));
    }

    float cvar_default(const char* name)
    {
        // these register during static init, before the device can report ray tracing support, so their stored default always reads as off
        if (strcmp(name, "r.ray_traced_gi") == 0 ||
            strcmp(name, "r.ray_traced_sun_shadows") == 0 || strcmp(name, "r.ray_traced_local_shadows") == 0)
        {
            return RHI_Device::Caps().ray_tracing ? 1.0f : 0.0f;
        }

        if (strcmp(name, "r.split_rc.specular") == 0)
        {
            return cvar_ray_traced_reflections.GetValue() == 2.0f ? 1.0f : 0.0f;
        }

        const ConsoleVariable* variable = ConsoleRegistry::Get().Find(name);
        if (const bool* value = variable ? get_if<bool>(&variable->m_default_value) : nullptr)
        {
            return *value ? 1.0f : 0.0f;
        }
        const float* value = variable ? get_if<float>(&variable->m_default_value) : nullptr;
        return value ? *value : 0.0f;
    }

    bool cvar_modified(const char* name)
    {
        if (strcmp(name, "r.ray_traced_gi") == 0 && (cvar_restir_pt.GetValue() || cvar_path_tracing.GetValue()))
        {
            return true;
        }
        return fabsf(cvar_get(name) - cvar_default(name)) > 1e-4f;
    }

    string format_resolution(const uint32_t width, const uint32_t height)
    {
        return to_string(width) + " \xC3\x97 " + to_string(height); // multiplication sign
    }

    string format_resolution(const Vector2& resolution)
    {
        return format_resolution(static_cast<uint32_t>(resolution.x), static_cast<uint32_t>(resolution.y));
    }

    Renderer_AntiAliasing_Upsampling upscaler()
    {
        return cvar_antialiasing_upsampling.GetValueAs<Renderer_AntiAliasing_Upsampling>();
    }

    bool upscaler_is_temporal()
    {
        const Renderer_AntiAliasing_Upsampling method = upscaler();
        return method == Renderer_AntiAliasing_Upsampling::AA_Taau_Upscale_Taau || RHI_VendorTechnology::IsVendorUpscaler(method);
    }

    const char* upscaler_short_name()
    {
        switch (upscaler())
        {
            case Renderer_AntiAliasing_Upsampling::AA_Fxaa_Upscale_Linear:     return "FXAA";
            case Renderer_AntiAliasing_Upsampling::AA_Taau_Upscale_Taau:       return "TAAU";
            case Renderer_AntiAliasing_Upsampling::AA_Xess_Upscale_Xess:       return "XeSS";
            case Renderer_AntiAliasing_Upsampling::AA_Dlss_Upscale_Dlss:       return "DLSS";
            case Renderer_AntiAliasing_Upsampling::AA_Fsr_Upscale_Fsr:         return "FSR";
            case Renderer_AntiAliasing_Upsampling::AA_MetalFx_Upscale_MetalFx: return "MetalFX";
            default:                                                           return "Bilinear";
        }
    }

    //= SECTIONS ===============================================================
    void draw_section_header()
    {
        section.header_drawn = true;

        // a filtered view forces every section open under its own id, so clearing the
        // filter brings back exactly the sections the user had open before
        bool open = true;
        if (filter.IsActive())
        {
            ImGui::PushID("filtered");
            ImGui::SetNextItemOpen(true, ImGuiCond_Always);
            open = ImGuiSp::collapsing_header(section.title, ImGuiTreeNodeFlags_DefaultOpen);
            ImGui::PopID();
        }
        else
        {
            open = ImGuiSp::collapsing_header(section.title, section.default_open ? ImGuiTreeNodeFlags_DefaultOpen : 0);
        }

        // a quiet summary on the right edge, so a collapsed section still reports its state
        if (!section.summary.empty())
        {
            const ImVec2 min        = ImGui::GetItemRectMin();
            const ImVec2 max        = ImGui::GetItemRectMax();
            const ImVec2 size       = ImGui::CalcTextSize(section.summary.c_str());
            const float padding     = ImGui::GetStyle().FramePadding.x * 2.0f;
            const float title_right = min.x + ImGui::GetTreeNodeToLabelSpacing() + ImGui::CalcTextSize(section.title).x + padding;
            const float x           = max.x - padding - size.x;
            if (x > title_right)
            {
                const float y = min.y + (max.y - min.y - size.y) * 0.5f;
                ImGui::GetWindowDrawList()->AddText(ImVec2(x, y), ui::color(style::color_text_muted), section.summary.c_str());
            }
        }

        section.table_open = false;
        if (!open)
        {
            section.title = nullptr;
        }
    }

    // returns false when the section is collapsed, rows are then skipped entirely
    bool section_begin(const char* title, const string& summary = "", const bool default_open = true)
    {
        section               = Section();
        section.title         = title;
        section.summary       = summary;
        section.default_open  = default_open;
        section.title_matches = filter.IsActive() && (filter.PassFilter(title) || (string_view(title) == "Split Radiance Cascades" && filter.PassFilter("Split RC")));

        if (filter.IsActive())
        {
            return true;
        }

        draw_section_header();
        return section.title != nullptr;
    }

    // true when the section shows everything, custom content (like the resolution card) only draws then
    bool section_unfiltered()
    {
        return !filter.IsActive() && section.title != nullptr;
    }

    void section_end()
    {
        if (section.table_open)
        {
            ImGui::EndTable();
            ui::pop_table_style();
            section.table_open = false;
        }

        if (section.header_drawn)
        {
            ImGui::Dummy(ImVec2(0.0f, ui::scaled(6.0f)));
        }
    }

    bool ensure_rows()
    {
        if (!section.header_drawn)
        {
            draw_section_header();
        }

        if (!section.title)
        {
            return false;
        }

        if (!section.table_open)
        {
            ui::push_table_style();
            // every section uses the same table id so the label/value split stays aligned down the page
            const ImGuiTableFlags flags = ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg;
            section.table_open = ImGui::BeginTable("##render_option_rows", 2, flags);
            if (!section.table_open)
            {
                ui::pop_table_style();
                return false;
            }
            ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthStretch, 0.46f);
            ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.54f);
        }

        return true;
    }

    //= ROWS ===================================================================
    void draw_row_tooltip(const char* label, const char* tooltip, const char* cvar)
    {
        if (!ImGui::BeginTooltip())
        {
            return;
        }

        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 22.0f);
        ImGui::PushFont(Editor::font_bold, 0.0f);
        ImGui::TextUnformatted(label);
        ImGui::PopFont();
        if (tooltip)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, style::color_text_muted);
            ImGui::TextWrapped("%s", tooltip);
            ImGui::PopStyleColor();
        }
        if (cvar)
        {
            ImGui::Dummy(ImVec2(0.0f, ui::scaled(2.0f)));
            ImGui::PushStyleColor(ImGuiCol_Text, style::color_text_faint);
            ImGui::PushFont(Editor::font_mono, 0.0f);
            ImGui::Text("%s  default %g", cvar, cvar_default(cvar));
            ImGui::PopFont();
            ImGui::TextUnformatted(cvar_modified(cvar) ? "Right-click to reset" : "Right-click for options");
            ImGui::PopStyleColor();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    // label cell: a modified dot in the gutter, indented children hang off a hairline elbow
    bool row_begin(const char* label, const char* tooltip = nullptr, const char* cvar = nullptr, const int depth = 0, const char* keywords = nullptr)
    {
        const bool visible = !filter.IsActive() || section.title_matches || filter.PassFilter(label) ||
                             (cvar && filter.PassFilter(cvar)) || (keywords && filter.PassFilter(keywords));
        if (!visible || !ensure_rows())
        {
            return false;
        }

        visible_row_count++;
        row_cvar = cvar;

        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::PushID(label);

        const float gutter       = ui::scaled(12.0f);
        const float indent       = ui::scaled(14.0f);
        const float frame_height = ImGui::GetFrameHeight();
        const ImVec2 cell        = ImGui::GetCursorScreenPos();
        ImDrawList* draw_list    = ImGui::GetWindowDrawList();

        if (depth > 0)
        {
            const float x      = cell.x + gutter + indent * (static_cast<float>(depth) - 0.6f);
            const float y_mid  = IM_ROUND(cell.y + frame_height * 0.5f);
            const ImU32 line   = ui::color(style::color_border_strong);
            draw_list->AddLine(ImVec2(x, cell.y - ImGui::GetStyle().CellPadding.y), ImVec2(x, y_mid), line, 1.0f);
            draw_list->AddLine(ImVec2(x, y_mid), ImVec2(x + indent * 0.4f, y_mid), line, 1.0f);
        }

        if (cvar && cvar_modified(cvar))
        {
            ui::status_dot(draw_list, ImVec2(cell.x + gutter * 0.4f, cell.y + frame_height * 0.5f), ui::scaled(2.5f), style::color_accent_1);
        }

        ImGui::AlignTextToFramePadding();
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + gutter + indent * static_cast<float>(depth));
        ImGui::PushStyleColor(ImGuiCol_Text, depth > 0 ? style::color_text_muted : style::color_text);
        ImGui::TextUnformatted(label);
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
        {
            draw_row_tooltip(label, tooltip, cvar);
        }
        if (cvar && ImGui::IsItemClicked(ImGuiMouseButton_Right))
        {
            ImGui::OpenPopup("##row_menu");
        }

        ImGui::TableSetColumnIndex(1);
        ImGui::PushItemWidth(-FLT_MIN);
        return true;
    }

    void row_end()
    {
        if (row_cvar)
        {
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
            {
                ImGui::OpenPopup("##row_menu");
            }

            if (ImGui::BeginPopup("##row_menu"))
            {
                char reset_label[64];
                snprintf(reset_label, sizeof(reset_label), "Reset to default (%g)", cvar_default(row_cvar));
                if (ImGui::MenuItem(reset_label, nullptr, false, cvar_modified(row_cvar)))
                {
                    if (strcmp(row_cvar, "r.ray_traced_gi") == 0)
                    {
                        cvar_write("r.restir_pt", 0.0f);
                        cvar_write("r.path_tracing", 0.0f);
                    }
                    cvar_write(row_cvar, cvar_default(row_cvar));
                }
                if (ImGui::MenuItem("Copy console variable name"))
                {
                    ImGui::SetClipboardText(row_cvar);
                }
                ImGui::EndPopup();
            }
        }

        ImGui::PopItemWidth();
        ImGui::PopID();
        row_cvar = nullptr;
    }

    // a wrapped line under the value of the row above, for context that changes with the settings
    void row_note(const char* text, const ImVec4& color)
    {
        if (!section.table_open)
        {
            return;
        }

        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(1);
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::TextWrapped("%s", text);
        ImGui::PopStyleColor();
    }

    void push_combo_style()
    {
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered));
        ImGui::PushStyleColor(ImGuiCol_Text, style::color_text);
    }

    //= WIDGETS ================================================================
    void cvar_toggle(const char* label, const char* cvar, const char* tooltip = nullptr, const int depth = 0)
    {
        if (!row_begin(label, tooltip, cvar, depth))
        {
            return;
        }

        bool value = cvar_get(cvar) != 0.0f;
        if (ImGuiSp::toggle_switch("##toggle", &value))
        {
            cvar_write(cvar, value ? 1.0f : 0.0f);
        }
        row_end();
    }

    // the slider covers the useful range, ctrl+click can type up to hard_max when it is larger
    void cvar_slider(const char* label, const char* cvar, const char* tooltip, const float min, const float max, const char* format,
                     const float display_scale = 1.0f, const float hard_max = 0.0f, const int depth = 0, const ImGuiSliderFlags extra_flags = 0)
    {
        if (!row_begin(label, tooltip, cvar, depth))
        {
            return;
        }

        const float limit = hard_max > max ? hard_max : max;
        ImGuiSliderFlags flags = extra_flags | (hard_max > max ? ImGuiSliderFlags_None : ImGuiSliderFlags_AlwaysClamp);
        float value = cvar_get(cvar) * display_scale;
        if (ImGui::SliderFloat("##slider", &value, min * display_scale, max * display_scale, format, flags))
        {
            cvar_write(cvar, clamp(value / display_scale, min, limit));
        }
        ui::decorate_field();
        row_end();
    }

    void cvar_combo(const char* label, const char* cvar, const vector<string>& options, const char* tooltip = nullptr, const char* keywords = nullptr, const int depth = 0)
    {
        if (!row_begin(label, tooltip, cvar, depth, keywords))
        {
            return;
        }

        uint32_t index = static_cast<uint32_t>(cvar_get(cvar));
        if (ImGuiSp::combo_box("##combo", options, &index))
        {
            cvar_write(cvar, static_cast<float>(index));
        }
        row_end();
    }

    // a display mode picker whose first entry follows another size (the viewport or the output)
    void resolution_combo(const Vector2& current, void (*set_resolution)(uint32_t, uint32_t, bool), const char* follow_label, const Vector2& follow, const char* follow_cvar = nullptr)
    {
        const bool following = follow_cvar && cvar_get(follow_cvar) != 0.0f;
        const string preview = following ? string(follow_label) + "  (" + format_resolution(current) + ")" : format_resolution(current);
        push_combo_style();
        const bool open = ImGui::BeginCombo("##resolution", preview.c_str());
        ImGui::PopStyleColor(3);
        if (!open)
        {
            ui::decorate_field();
            return;
        }

        const uint32_t follow_w    = static_cast<uint32_t>(follow.x);
        const uint32_t follow_h    = static_cast<uint32_t>(follow.y);
        const string follow_text   = string(follow_label) + "  (" + format_resolution(follow_w, follow_h) + ")";
        const bool follow_selected = follow_cvar ? following : (current == follow);
        if (ImGui::Selectable(follow_text.c_str(), follow_selected))
        {
            if (follow_cvar)
            {
                cvar_write(follow_cvar, 1.0f);
            }
            set_resolution(follow_w, follow_h, true);
        }
        if (follow_selected)
        {
            ImGui::SetItemDefaultFocus();
        }
        ImGui::Separator();

        for (const DisplayMode& mode : display_modes)
        {
            const bool selected = !following && mode.width == current.x && mode.height == current.y;
            if (ImGui::Selectable(format_resolution(mode.width, mode.height).c_str(), selected))
            {
                if (follow_cvar)
                {
                    cvar_write(follow_cvar, 0.0f);
                }
                set_resolution(mode.width, mode.height, true);
            }
            if (selected)
            {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }

    //= RESOLUTION CARD ========================================================
    // render -> upscaler -> output at a glance, the one place that answers "what am I actually rendering"
    void draw_resolution_card()
    {
        const Vector2& output   = Renderer::GetResolutionOutput();
        const Vector2& render   = Renderer::GetResolutionRender();
        const uint32_t active_w = Renderer::GetScaledDimension(static_cast<uint32_t>(render.x));
        const uint32_t active_h = Renderer::GetScaledDimension(static_cast<uint32_t>(render.y));
        const float percent     = output.x > 0.0f ? 100.0f * static_cast<float>(active_w) / output.x : 100.0f;
        const bool native       = active_w == static_cast<uint32_t>(output.x) && active_h == static_cast<uint32_t>(output.y);
        const bool stretched    = !native && !upscaler_is_temporal() && percent < 100.0f;

        const string render_text = format_resolution(active_w, active_h);
        const string output_text = format_resolution(output);
        char render_caption[64];
        snprintf(render_caption, sizeof(render_caption), "%s%.0f%% of output", cvar_dynamic_resolution.GetValueAs<bool>() ? "auto, " : "", percent);
        const RHI_Viewport& viewport = Renderer::GetViewport();
        const bool match_viewport    = cvar_resolution_output_match_viewport.GetValueAs<bool>();
        const bool viewport_mismatch = fabsf(viewport.width - output.x) > 1.0f || fabsf(viewport.height - output.y) > 1.0f;
        const bool stretched_output  = viewport_mismatch && !match_viewport;
        const char* output_caption   = viewport_mismatch ? (match_viewport ? "matching viewport..." : "stretched to viewport") : (match_viewport ? "matches viewport" : "final image");

        const char* chip_text = upscaler_short_name();
        ImVec4 chip_color     = style::color_accent_1;
        if (native)
        {
            chip_text  = upscaler_is_temporal() ? upscaler_short_name() : "1:1";
            chip_color = style::color_ok;
        }
        else if (stretched)
        {
            chip_color = style::color_warning;
        }
        else if (percent > 100.0f)
        {
            chip_text = "Downsample";
        }

        ImDrawList* draw_list  = ImGui::GetWindowDrawList();
        ImFont* font_big       = Editor::font_bold;
        const float big_size   = ImGui::GetFontSize() * 1.2f;
        const float small_size = ImGui::GetFontSize();
        const float micro      = ui::micro_label_size();
        const float padding    = ui::scaled(12.0f);
        const float gap        = ui::scaled(4.0f);
        const float width      = ImGui::GetContentRegionAvail().x;
        const float height     = padding * 2.0f + micro + big_size + small_size + gap * 2.0f;
        const ImVec2 min       = ImGui::GetCursorScreenPos();
        const ImVec2 max       = ImVec2(min.x + width, min.y + height);
        ui::draw_card(min, max, false, false, 6.0f, ImGui::GetID("##resolution_card"));

        const float y_micro   = min.y + padding;
        const float y_big     = y_micro + micro + gap;
        const float y_caption = y_big + big_size + gap;
        const float left      = min.x + padding;
        const float right     = max.x - padding;

        // left block, render
        ui::draw_text_tracked(draw_list, ImVec2(left, y_micro), ui::color(style::color_text_muted), "RENDER", micro * 0.12f, nullptr, micro);
        draw_list->AddText(font_big, big_size, ImVec2(left, y_big), ui::color(style::color_text), render_text.c_str());
        draw_list->AddText(ImVec2(left, y_caption), ui::color(style::color_text_faint), render_caption);
        const float left_end = left + ImMax(font_big->CalcTextSizeA(big_size, FLT_MAX, 0.0f, render_text.c_str()).x, ImGui::CalcTextSize(render_caption).x);

        // right block, output, right aligned
        const float output_w  = font_big->CalcTextSizeA(big_size, FLT_MAX, 0.0f, output_text.c_str()).x;
        const float caption_w = ImGui::CalcTextSize(output_caption).x;
        const float label_w   = ui::calc_text_tracked("OUTPUT", micro * 0.12f, nullptr, micro);
        ui::draw_text_tracked(draw_list, ImVec2(right - label_w, y_micro), ui::color(style::color_text_muted), "OUTPUT", micro * 0.12f, nullptr, micro);
        draw_list->AddText(font_big, big_size, ImVec2(right - output_w, y_big), ui::color(style::color_text), output_text.c_str());
        draw_list->AddText(ImVec2(right - caption_w, y_caption), ui::color(stretched_output ? style::color_warning : style::color_text_faint), output_caption);
        const float right_start = right - ImMax(output_w, caption_w);

        // middle, an arrow carrying the upscaler, dropped when the panel is too narrow for it
        const ImVec2 chip_size = ImGui::CalcTextSize(chip_text);
        const ImVec2 chip_pad  = ui::scaled(ImVec2(7.0f, 3.0f));
        const float span_left  = left_end + ui::scaled(10.0f);
        const float span_right = right_start - ui::scaled(10.0f);
        if (span_right - span_left > chip_size.x + chip_pad.x * 2.0f + ui::scaled(16.0f))
        {
            const float y       = IM_ROUND(y_big + big_size * 0.5f);
            const float center  = (span_left + span_right) * 0.5f;
            const ImU32 line    = ui::color(ui::alpha(chip_color, 0.45f));
            const float head    = ui::scaled(4.0f);
            draw_list->AddLine(ImVec2(span_left, y), ImVec2(span_right, y), line, ImMax(1.0f, ui::scaled(1.0f)));
            draw_list->AddTriangleFilled(ImVec2(span_right, y), ImVec2(span_right - head * 1.5f, y - head), ImVec2(span_right - head * 1.5f, y + head), line);

            const ImVec2 chip_min = ImVec2(IM_ROUND(center - chip_size.x * 0.5f - chip_pad.x), IM_ROUND(y - chip_size.y * 0.5f - chip_pad.y));
            const ImVec2 chip_max = ImVec2(chip_min.x + chip_size.x + chip_pad.x * 2.0f, chip_min.y + chip_size.y + chip_pad.y * 2.0f);
            draw_list->AddRectFilled(chip_min, chip_max, ui::color(style::color_panel), ui::scaled(4.0f));
            draw_list->AddRectFilled(chip_min, chip_max, ui::color(ui::alpha(chip_color, 0.14f)), ui::scaled(4.0f));
            draw_list->AddRect(chip_min, chip_max, ui::color(ui::alpha(chip_color, 0.40f)), ui::scaled(4.0f), 1.0f);
            draw_list->AddText(ImVec2(chip_min.x + chip_pad.x, chip_min.y + chip_pad.y), ui::color(chip_color), chip_text);
        }

        ImGui::Dummy(ImVec2(width, height));
        ImGui::Dummy(ImVec2(0.0f, ui::scaled(2.0f)));
    }

    //= SECTION BODIES =========================================================
    void section_resolution()
    {
        const Vector2& output   = Renderer::GetResolutionOutput();
        const Vector2& render   = Renderer::GetResolutionRender();
        const uint32_t active_w = Renderer::GetScaledDimension(static_cast<uint32_t>(render.x));
        const float percent     = output.x > 0.0f ? 100.0f * static_cast<float>(active_w) / output.x : 100.0f;
        char summary[64];
        snprintf(summary, sizeof(summary), "%s%s%.0f%%", upscaler_short_name(), separator, percent);

        if (section_begin("Resolution & Upscaling", summary))
        {
            if (section_unfiltered())
            {
                draw_resolution_card();
            }

            if (row_begin("Output resolution", "Size of the final image, after upscaling. Match viewport keeps it synced to the editor viewport as it resizes; fixed resolutions stretch to fit.", "r.resolution_output_match_viewport"))
            {
                const RHI_Viewport& viewport = Renderer::GetViewport();
                resolution_combo(output, Renderer::SetResolutionOutput, "Match viewport", Vector2(viewport.width, viewport.height), "r.resolution_output_match_viewport");
                row_end();
            }

            if (row_begin("Render resolution", "Size of the frame the renderer draws before upscaling. Changing it reallocates render targets, use render scale for quick changes."))
            {
                resolution_combo(render, [](uint32_t width, uint32_t height, bool recreate)
                {
                    cvar_write("r.upscaler_max_input_height", 0.0f);
                    Renderer::SetResolutionRender(width, height, recreate);
                }, "Match output", output);
                row_end();
            }

            const bool dynamic = cvar_dynamic_resolution.GetValueAs<bool>();
            if (row_begin("Render scale", "Share of the render resolution that is shaded each frame. Cheap to change, nothing is reallocated. Auto lowers it whenever the GPU misses 60 fps.", "r.resolution_scale"))
            {
                const float toggle_width = ImGui::GetFrameHeight() * 0.78f * 1.85f + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize("Auto").x;
                ImGui::SetNextItemWidth(ImMax(ImGui::GetContentRegionAvail().x - toggle_width - ImGui::GetStyle().ItemSpacing.x, ui::scaled(40.0f)));
                ImGui::BeginDisabled(dynamic);
                float value = (dynamic ? Renderer::GetResolutionScale() : cvar_resolution_scale.GetValue()) * 100.0f;
                if (ImGui::SliderFloat("##scale", &value, 25.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
                {
                    cvar_write("r.resolution_scale", value / 100.0f);
                }
                ui::decorate_field();
                ImGui::EndDisabled();
                ImGui::SameLine();
                bool automatic = dynamic;
                if (ImGuiSp::toggle_switch("Auto", &automatic))
                {
                    cvar_write("r.dynamic_resolution", automatic ? 1.0f : 0.0f);
                }
                ImGuiSp::tooltip("Adjust the render scale automatically to hold 60 fps");
                row_end();
            }

            const float scale_requested = cvar_resolution_scale.GetValue();
            const float scale_effective = Renderer::GetResolutionScale();
            if (!filter.IsActive() && !dynamic && scale_effective > scale_requested + 0.005f)
            {
                char note[160];
                snprintf(note, sizeof(note), "Held at %.0f%%: %s needs at least %.0f%% of the output resolution as input.", scale_effective * 100.0f, upscaler_short_name(), percent);
                row_note(note, style::color_text_faint);
            }

            // Keep selection indices stable across devices. Unsupported upscalers fall back to TAAU.
            vector<string> upscalers = { "None (bilinear)", "FXAA (bilinear)", "TAAU", "Intel XeSS 3",
                "NVIDIA DLSS 4.5", "AMD FSR 4 (3.1 fallback)", "Apple MetalFX" };
            cvar_combo("Upscaler", "r.antialiasing_upsampling", upscalers, "Anti-aliasing and upscaling from render to output resolution. TAAU, XeSS, DLSS, FSR and MetalFX reconstruct detail over time. Unavailable upscalers fall back to TAAU.");

            if (!filter.IsActive() && !upscaler_is_temporal() && percent < 99.5f)
            {
                row_note("Stretched without reconstruction, expect a soft image. TAAU, XeSS, DLSS or FSR rebuild the missing detail.", style::color_warning);
            }

            if (upscaler_is_temporal())
            {
                cvar_slider("Reactivity", "r.dlss_reactivity", "How quickly the temporal upscaler drops history where things move or appear. Higher means less ghosting but more shimmer.", 0.0f, 1.0f, "%.2f", 1.0f, 0.0f, 1);
            }

            cvar_slider("Sharpening", "r.sharpness", "AMD FidelityFX Contrast Adaptive Sharpening, applied after upscaling. 0% is off.", 0.0f, 1.0f, "%.0f%%", 100.0f);
            cvar_toggle("Variable rate shading", "r.variable_rate_shading", "Shades low-detail parts of the image at a coarser rate to save GPU time.");
        }
        section_end();
    }

    void row_shadows(const bool sun_selectable)
    {
        const char* cvar_sun   = "r.ray_traced_sun_shadows";
        const char* cvar_local = "r.ray_traced_local_shadows";
        if (!sun_selectable)
        {
            // the path tracers always trace the sun
            cvar_toggle("Ray traced lamp shadows", cvar_local, "Trace shadows to point, spot and area lights. Sun visibility and indirect paths remain traced.");
            return;
        }

        if (!row_begin("Ray traced shadows", "Which lights trace their shadows, in direct lighting, GI and reflections. Off uses shadow maps for all of them. With only one kind picked, the other casts no shadows.",
            nullptr, 0, "RT sun shadows RT local shadows r.ray_traced_sun_shadows r.ray_traced_local_shadows"))
        {
            return;
        }

        uint32_t index = (cvar_get(cvar_sun) != 0.0f ? 1u : 0u) | (cvar_get(cvar_local) != 0.0f ? 2u : 0u);
        if (ImGuiSp::combo_box("##combo", { "Off", "Sun", "Lamps", "Sun and lamps" }, &index))
        {
            cvar_write(cvar_sun,   (index & 1u) != 0u ? 1.0f : 0.0f);
            cvar_write(cvar_local, (index & 2u) != 0u ? 1.0f : 0.0f);
        }
        row_end();
    }

    // the one place that picks what cleans up ray tracing noise, it writes both denoiser variables
    void row_denoiser()
    {
        const char* cvar_filter         = "r.reflection_denoiser";
        const char* cvar_reconstruction = "r.ray_reconstruction";
        const uint32_t index_reconstruction = 3;

        vector<string> options = { "Off", "NVIDIA NRD", "AMD FidelityFX" };
        if (RHI_VendorTechnology::RayReconstruction_IsSupported())
        {
            options.emplace_back("NVIDIA Ray Reconstruction");
        }

        if (row_begin("Denoiser",
            "Removes the noise of ray-traced reflections and shadows. NRD and FidelityFX work with every upscaler. "
            "Ray Reconstruction is part of DLSS, so picking it also selects the DLSS upscaler, and it traces every pixel, so it costs more. "
            "Off and FidelityFX apply to reflections, shadows keep NRD.",
            nullptr, 0, "NVIDIA NRD AMD FidelityFX DLSS Ray Reconstruction r.reflection_denoiser r.ray_reconstruction"))
        {
            uint32_t index = RHI_VendorTechnology::RayReconstruction_IsActive() ? index_reconstruction : static_cast<uint32_t>(cvar_get(cvar_filter));
            if (ImGuiSp::combo_box("##combo", options, &index))
            {
                const bool reconstruction = index == index_reconstruction;
                if (reconstruction)
                {
                    cvar_write("r.antialiasing_upsampling", static_cast<float>(Renderer_AntiAliasing_Upsampling::AA_Dlss_Upscale_Dlss));
                }
                else
                {
                    cvar_write(cvar_filter, static_cast<float>(index));
                }
                cvar_write(cvar_reconstruction, reconstruction ? 1.0f : 0.0f);
            }
            row_end();
        }

        if (!RHI_VendorTechnology::RayReconstruction_IsActive() && cvar_get(cvar_filter) == static_cast<float>(RHI_VendorTechnology::ReflectionDenoiser::FidelityFx))
        {
            cvar_slider("Temporal stability", "r.fidelityfx_reflections_stability",
                "Higher values retain more reflection history to reduce flicker. Lower values respond faster to movement and lighting changes.",
                0.1f, 1.0f, "%.0f%%", 100.0f, 0.0f, 1);
        }
    }

    // reflections and shadows share one ray count here, the console can still set them apart
    void row_ray_count()
    {
        if (row_begin("Ray tracing resolution",
            "Share of the pixels that trace reflections and shadows. Lower is faster and softer. Auto traces every pixel up to 1440p and a quarter of them above it.",
            nullptr, 0, "Reflection quality Shadow quality Auto Quarter Half Full r.reflection_quality r.shadow_quality"))
        {
            uint32_t index = static_cast<uint32_t>(cvar_get(cvar_ray_traced_reflections.GetValue() == 1.0f ? "r.reflection_quality" : "r.shadow_quality"));
            if (ImGuiSp::combo_box("##combo", { "Auto", "Quarter", "Half", "Full" }, &index))
            {
                cvar_write("r.reflection_quality", static_cast<float>(index));
                cvar_write("r.shadow_quality",     static_cast<float>(index));
            }
            row_end();
        }

        if (row_begin("Checkerboard", "Traces only some of those pixels each frame and rebuilds the rest, about twice as fast. Switch off for the sharpest result.",
            nullptr, 1, "Reflection checkerboard Shadow checkerboard r.ray_traced_reflections_checkerboard r.ray_traced_shadows_checkerboard"))
        {
            bool value = cvar_get("r.ray_traced_reflections_checkerboard") != 0.0f || cvar_get("r.ray_traced_shadows_checkerboard") != 0.0f;
            if (ImGuiSp::toggle_switch("##toggle", &value))
            {
                cvar_write("r.ray_traced_reflections_checkerboard", value ? 1.0f : 0.0f);
                cvar_write("r.ray_traced_shadows_checkerboard",     value ? 1.0f : 0.0f);
            }
            row_end();
        }
    }

    void section_lighting()
    {
        const bool rt_supported = RHI_Device::Caps().ray_tracing;
        enum : uint32_t
        {
            gi_off       = 0,
            gi_aether    = 1,
            gi_split     = 2,
            gi_restir    = 3,
            gi_reference = 4
        };
        const bool split_supported = Renderer::SupportsSplitRc();
        const vector<string> modes = split_supported ? vector<string>{ "Off", "Aether", "Split RC", "ReSTIR PT", "Reference Path Tracing" } :
                                                       vector<string>{ "Off", "Aether", "ReSTIR PT", "Reference Path Tracing" };
        uint32_t mode = gi_off;
        if (rt_supported)
        {
            mode = cvar_restir_pt.GetValueAs<bool>()     ? gi_restir :
                   cvar_path_tracing.GetValueAs<bool>()  ? gi_reference :
                   cvar_ray_traced_gi.GetValueAs<uint32_t>();
        }

        uint32_t selection = !split_supported && mode > gi_split ? mode - 1 : mode;
        if (section_begin("Lighting", modes[selection]))
        {
            if (!rt_supported && section_unfiltered() && ensure_rows())
            {
                row_note("This GPU does not support ray tracing. Reflections use screen space, ray traced GI and shadows are unavailable.", style::color_warning);
            }

            ImGui::BeginDisabled(!rt_supported);
            if (row_begin("Global Illumination",
                "Aether uses screen probes and a world-space radiance cache for real-time bounced light. "
                "Split RC shares a world-space field with Split RC reflections. "
                "ReSTIR PT traces direct and indirect lighting, reflections and shadows. "
                "Reference Path Tracing accumulates independent samples while the camera is still.",
                "r.ray_traced_gi", 0, "Aether Split RC ReSTIR PT Reference Path Tracing RTGI r.ray_traced_gi r.restir_pt r.path_tracing"))
            {
                if (ImGuiSp::combo_box("##global_illumination", modes, &selection))
                {
                    mode = !split_supported && selection >= gi_split ? selection + 1 : selection;
                    // Both path tracers bypass the deferred GI setting. Preserve it for world overrides.
                    if (mode <= gi_split)
                    {
                        cvar_write("r.ray_traced_gi", static_cast<float>(mode));
                    }
                    cvar_write("r.restir_pt", mode == gi_restir ? 1.0f : 0.0f);
                    cvar_write("r.path_tracing", mode == gi_reference ? 1.0f : 0.0f);
                }
                row_end();
            }
            ImGui::EndDisabled();

            const bool deferred = mode <= gi_split;
            if (deferred)
            {
                cvar_combo("Reflections", "r.ray_traced_reflections",
                    split_supported ? vector<string>{ "Off", "Ray Traced", "Split RC" } : vector<string>{ "Off", rt_supported ? "Ray Traced" : "Screen Space" },
                    "Off keeps environment reflections. Ray Traced includes off-screen surfaces. Split RC reuses the shared probes without extra reflection rays. "
                    "GPUs without ray tracing use screen-space reflections.", "Specular GI Ray Traced Split RC Screen Space");
            }

            ImGui::BeginDisabled(!rt_supported);
            row_shadows(deferred);
            ImGui::EndDisabled();

            const bool traced_reflections = cvar_ray_traced_reflections.GetValue() == 1.0f;
            const bool traced_shadows     = cvar_ray_traced_shadows.GetValue() != 0.0f;
            if (deferred && rt_supported && (traced_reflections || traced_shadows))
            {
                row_denoiser();

                // Ray Reconstruction always traces every pixel, so there is no ray count to pick
                if (!RHI_VendorTechnology::RayReconstruction_IsActive())
                {
                    row_ray_count();
                }
            }

            if (deferred && !(mode == gi_split && Renderer::WantsSplitRc()))
            {
                cvar_toggle("Ambient occlusion", "r.ssao", "Darkens corners and contact points in screen space.");
            }
            if (mode == gi_restir)
            {
                cvar_slider("Resolution", "r.restir_pt_scale", "Share of the render resolution that is path traced. Lower is faster and noisier.", 0.1f, 1.0f, "%.0f%%", 100.0f, 0.0f, 1);
            }
            else if (mode == gi_reference)
            {
#ifdef _WIN32
                cvar_toggle("NRD denoised preview", "r.path_tracing_denoise", "Filter diffuse lighting after each completed sample and reduce fine grain on glossy surfaces. Switch off to inspect the raw image.");
#endif
                cvar_slider("Max bounces", "r.path_tracing_bounces", "Maximum scattering events per camera path. Changing this restarts accumulation.", 1.0f, 32.0f, "%.0f");
                if (section_unfiltered() && ensure_rows())
                {
                    char progress[80];
                    const char* preview = cvar_path_tracing_denoise.GetValueAs<bool>()
                        ? (Renderer::IsPathTracingDenoised() ? " | NRD active" : " | Waiting for NRD") : "";
                    snprintf(progress, sizeof(progress), "%u completed samples per pixel%s", Renderer::GetPathTracingSampleCount(), preview);
                    row_note(progress, style::color_text_faint);
                }
            }
        }
        section_end();

        const bool selected = mode <= gi_split && (cvar_ray_traced_gi.GetValue() == 2.0f || cvar_ray_traced_reflections.GetValue() == 2.0f);
        static bool was_selected = false;
        if (!selected || !split_supported)
        {
            was_selected = false;
            return;
        }
        if (!was_selected && !filter.IsActive())
        {
            ImGui::SetNextItemOpen(true);
        }
        was_selected = true;

        if (section_begin("Split Radiance Cascades"))
        {
            cvar_toggle("Enabled", "r.split_rc.enabled", "Pause the field and fall back to environment lighting while keeping both selections.");
            ImGui::BeginDisabled(!cvar_split_rc_enabled.GetValueAs<bool>());
            if (row_begin("GI ray rate", "Quarter rotates over 2×2 tiles. Half alternates checkerboard pixels. Full and 2× trace one or two rays per pixel per update. The gather shades every visible pixel at every rate.", "r.split_rc.ray_rate", 0, "Quarter Half Full 2x 2×"))
            {
                static const uint32_t rate_values[] = { 2u, 1u, 0u, 3u };
                uint32_t index = rate_values[cvar_split_rc_ray_rate.GetValueAs<uint32_t>()];
                if (ImGuiSp::combo_box("##rate", { "Quarter", "Half", "Full", "2×" }, &index))
                {
                    cvar_write("r.split_rc.ray_rate", static_cast<float>(rate_values[index]));
                }
                row_end();
            }
            cvar_toggle("GI texture mips", "r.split_rc.ray_mips", "Filter indirect hit materials by distance and angle to save bandwidth and soften small details.");
            cvar_combo("Multibounce", "r.split_rc.multibounce", { "Off", "1 in 16", "Full", "Fine" }, "Full refreshes every saved hit. Fine halves secondary probe spacing and runs 256 stationary updates instead of 128, at higher GPU cost.", "1 in 16 Full Fine");
            cvar_combo("C(−1) Contact Shadows", "r.split_rc.contact", { "Off", "Adaptive", "Full" }, "Adaptive shares samples across a 3×3 grid and repairs edges. Full tests every pixel. Both preserve near-field light. Split RC GI bypasses SSAO even with contact shadows off.", "Adaptive Full C(-1)");
            cvar_combo("Specular", "r.split_rc.specular", { "Off", "On", "Specular Only", "C3 Radiance" }, "On selects Split RC reflections. Off restores the previous backend. Specular Only includes receiver shading. C3 Radiance precedes GGX filtering and Fresnel.", "C3 Radiance Specular Only");
            if (row_begin("C0 Interval ×", "First distance cutoff, about 16 cm at 1.00 on the finest grid. Raising it sharpens shadow edges but may introduce aliasing.", "r.split_rc.interval"))
            {
                float value = cvar_split_rc_interval.GetValue();
                ImGui::SetNextItemWidth(-ui::scaled(76.0f));
                bool changed = ImGui::SliderFloat("##interval", &value, 0.65f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(-FLT_MIN);
                changed |= ImGui::InputFloat("##value", &value, 0.0f, 0.0f, "%.2f", ImGuiInputTextFlags_EnterReturnsTrue);
                if (changed)
                {
                    cvar_write("r.split_rc.interval", value);
                }
                row_end();
            }
            ImGui::EndDisabled();
        }
        section_end();
    }

    void section_post_processing()
    {
        static const vector<string> tonemappers = { "ACES", "AgX", "Reinhard", "ACES Nautilus", "Gran Turismo 7", "AgX Neutral", "Khronos PBR Neutral", "Off" };
        const uint32_t tonemapper = cvar_tonemapping.GetValueAs<uint32_t>();
        const string summary      = tonemapper < tonemappers.size() ? tonemappers[tonemapper] : "";

        if (section_begin("Post-processing", summary))
        {
            cvar_combo("Tone mapping", "r.tonemapping", tonemappers, "Maps scene brightness to the display range and sets the overall look.");
            cvar_slider("Bloom", "r.bloom", "Light scattered into a glow around bright areas. 1 is subtle, 0 disables bloom.", 0.0f, 4.0f, "%.2f", 1.0f, 10.0f);
            if (cvar_get("r.bloom") > 0.0f)
            {
                cvar_slider("Spread", "r.bloom_scatter", "Halo width, higher values reach further.", 0.05f, 0.95f, "%.2f", 1.0f, 0.0f, 1);
            }
            cvar_toggle("Motion blur", "r.motion_blur", "Strength follows the camera shutter speed.");
            cvar_toggle("Depth of field", "r.depth_of_field", "Cinematic auto focus, strength follows the camera aperture.");
            cvar_toggle("Chromatic aberration", "r.chromatic_aberration", "Lens colour fringing towards the edges of the frame.");
            cvar_toggle("Film grain", "r.film_grain", "Simulated film camera noise.");
            cvar_toggle("Dithering", "r.dithering", "Breaks up colour banding in smooth gradients.");
            cvar_toggle("VHS playback", "r.vhs", "NTSC tape look: colour bleed, line jitter, dropouts and head switching.");
        }
        section_end();
    }

    void section_grading()
    {
        if (section_begin("Colour grading", "World"))
        {
            cvar_slider("Exposure trim", "r.grade.exposure", "Brightness offset in stops after camera metering.", -4.0f, 4.0f, "%+.2f EV");
            cvar_slider("Local exposure", "r.grade.local_exposure", "Keep detail in bright and shaded areas with automatic exposure. Zero disables local adjustment.", 0.0f, 1.0f, "%.2f");
            cvar_slider("Warmth", "r.grade.warmth", "Balance whites from cool to warm.", -1.0f, 1.0f, "%+.2f");
            cvar_slider("Tint", "r.grade.tint", "Balance whites from green to magenta.", -1.0f, 1.0f, "%+.2f");
            cvar_slider("Contrast", "r.grade.contrast", "Separate shadows and highlights around middle grey.", -0.5f, 0.5f, "%+.2f");
            cvar_slider("Highlights", "r.grade.highlights", "Adjust bright surfaces before tone mapping.", -0.75f, 0.75f, "%+.2f");
            cvar_slider("Saturation", "r.grade.saturation", "Colour intensity. 1 keeps the original colours.", 0.0f, 2.0f, "%.2f");
        }
        section_end();
    }

    void section_display()
    {
        const bool vsync        = cvar_vsync.GetValueAs<bool>();
        const float monitor_hz  = Display::GetRefreshRate();
        const FpsLimitType type = Timer::GetFpsLimitType();

        string limit_text;
        char buffer[64];
        if (vsync)
        {
            snprintf(buffer, sizeof(buffer), "VSync (%.0f Hz)", monitor_hz);
            limit_text = buffer;
        }
        else if (type == FpsLimitType::FixedToMonitor)
        {
            snprintf(buffer, sizeof(buffer), "Match monitor (%.0f Hz)", monitor_hz);
            limit_text = buffer;
        }
        else if (type == FpsLimitType::Unlocked)
        {
            limit_text = "Unlocked";
        }
        else
        {
            snprintf(buffer, sizeof(buffer), "%.0f fps", Timer::GetFpsLimit());
            limit_text = buffer;
        }

        // the limit paces displayed frames, frame generation renders a fraction of them
        const uint32_t presents_per_frame = Timer::GetPresentsPerFrame();
        if (presents_per_frame > 1 && type != FpsLimitType::Unlocked)
        {
            const float rendered = (vsync || type == FpsLimitType::FixedToMonitor ? monitor_hz : Timer::GetFpsLimit()) / static_cast<float>(presents_per_frame);
            snprintf(buffer, sizeof(buffer), "%s%.0f rendered", separator, rendered);
            limit_text += buffer;
        }

        char rate[32];
        if (vsync || type == FpsLimitType::FixedToMonitor)
        {
            snprintf(rate, sizeof(rate), "%s%.0f Hz", vsync ? "VSync " : "", monitor_hz);
        }
        else
        {
            snprintf(rate, sizeof(rate), type == FpsLimitType::Unlocked ? "unlocked" : "%.0f fps", Timer::GetFpsLimit());
        }
        string summary = string(cvar_hdr.GetValueAs<bool>() ? "HDR" : "SDR") + separator + rate;
        if (RHI_FrameGeneration::IsActive())
        {
            summary += separator + string(RHI_FrameGeneration::GetVendorName(RHI_FrameGeneration::GetActiveVendor())) + " FG";
        }
        if (section_begin("Display", summary))
        {
            cvar_toggle("HDR", "r.hdr", "High dynamic range output on HDR displays. When off, output is SDR with the sRGB transfer.");
            cvar_toggle("VSync", "r.vsync", "Synchronise presentation with the monitor refresh, removes tearing and caps the frame rate to it.");
            cvar_toggle("Frame generation", "r.frame_generation", "Presents an interpolated frame between every two rendered ones, with the frame generation of the selected upscaler: DLSS, XeSS or FSR on D3D12, FSR on Vulkan. Stays off with any other upscaler. Works best from a base frame rate of 60+.");

            if (row_begin("Frame rate limit", "Caps how often frames are produced. Follows the monitor while VSync is on."))
            {
                ImGui::BeginDisabled(vsync);
                push_combo_style();
                const bool open = ImGui::BeginCombo("##fps_limit", limit_text.c_str());
                ImGui::PopStyleColor(3);
                if (open)
                {
                    snprintf(buffer, sizeof(buffer), "Match monitor (%.0f Hz)", monitor_hz);
                    if (ImGui::Selectable(buffer, type == FpsLimitType::FixedToMonitor))
                    {
                        Timer::SetFpsLimit(-1.0f);
                    }
                    for (const float fps : { 30.0f, 60.0f, 120.0f, 144.0f, 240.0f })
                    {
                        snprintf(buffer, sizeof(buffer), "%.0f fps", fps);
                        if (ImGui::Selectable(buffer, type == FpsLimitType::Fixed && Timer::GetFpsLimit() == fps))
                        {
                            Timer::SetFpsLimit(fps);
                        }
                    }
                    if (ImGui::Selectable("Unlocked", type == FpsLimitType::Unlocked))
                    {
                        Timer::SetFpsLimit(fps_unlocked);
                    }
                    ImGui::Separator();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted("Custom");
                    ImGui::SameLine();
                    float custom = Timer::GetFpsLimit();
                    ImGui::SetNextItemWidth(ui::scaled(90.0f));
                    if (ImGui::InputFloat("##custom_fps", &custom, 0.0f, 0.0f, "%.0f fps", ImGuiInputTextFlags_EnterReturnsTrue))
                    {
                        Timer::SetFpsLimit(custom);
                    }
                    ImGui::EndCombo();
                }
                else
                {
                    ui::decorate_field();
                }
                ImGui::EndDisabled();
                row_end();
            }

            cvar_combo("Performance overlay", "r.performance_metrics", { "Off", "Full", "Compact" }, "F7 toggles the overlay. Frame times and lows track rendered frames over the last 10 seconds. Late frames exceed the target by more than 5%.");
            if (cvar_performance_metrics.GetValue() == 1.0f)
            {
                cvar_toggle("CPU and GPU usage", "r.performance_usage", "Sample every half second for the overlay and profiler. Spartan and System share the same scale. GPU usage covers Spartan's busiest GPU engine.", 1);
                cvar_toggle("Top GPU passes", "r.performance_gpu_passes", "Show the three longest individual GPU passes in the latest timing sample. Concurrent passes can overlap.", 1);
            }
        }
        section_end();
    }

    void section_world()
    {
        Vector3 wind    = World::GetWind();
        float strength  = wind.Length();
        float direction = atan2f(wind.x, wind.z) * (180.0f / math::pi);
        if (direction < 0.0f)
        {
            direction += 360.0f;
        }

        char summary[64];
        snprintf(summary, sizeof(summary), "wind %.1f m/s", strength);
        if (section_begin("Atmosphere & Wind", summary))
        {
            cvar_slider("Mist", "r.atmosphere.mist_density", "Extra haze and mist. 0 is clear air, the baseline atmosphere and light scattering always remain.", 0.0f, 5.0f, "%.2f", 1.0f, 100.0f);
            cvar_slider("Height", "r.atmosphere.mist_height", "Altitude scale of the extra haze.", 1.0f, 5000.0f, "%.0f m", 1.0f, 0.0f, 1, ImGuiSliderFlags_Logarithmic);
            cvar_slider("Ground mist", "r.atmosphere.ground_mist", "Mist hugging the ground relative to the mist amount, strongest in sheltered valleys.", 0.0f, 3.0f, "%.2f", 1.0f, 10.0f, 1);
            cvar_slider("Variation", "r.atmosphere.mist_variation", "Wind driven patchiness of the mist.", 0.0f, 1.0f, "%.2f", 1.0f, 0.0f, 1);
            cvar_toggle("Cloud motion", "r.atmosphere.cloud_motion", "Let clouds drift and change shape. Ground wind and the day cycle are independent.");
            cvar_slider("Grass dryness", "r.grass_dryness", "Dry patches across grass blades and distant fields.", 0.0f, 1.0f, "%.0f%%", 100.0f);

            bool changed = false;
            if (row_begin("Wind strength", "Drives vegetation, cloth and mist movement."))
            {
                changed |= ImGui::SliderFloat("##wind_strength", &strength, 0.1f, 10.0f, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
                ui::decorate_field();
                row_end();
            }
            if (row_begin("Wind direction", "Compass heading the wind blows towards, 0 is +Z."))
            {
                changed |= ImGui::SliderFloat("##wind_direction", &direction, 0.0f, 360.0f, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
                ui::decorate_field();
                row_end();
            }
            if (changed)
            {
                const float radians = direction * (math::pi / 180.0f);
                wind.x = sinf(radians) * strength;
                wind.z = cosf(radians) * strength;
                World::SetWind(wind);
            }
        }
        section_end();
    }

    void section_editor()
    {
        if (section_begin("Editor", "", false))
        {
            cvar_toggle("Grid", "r.grid");
            cvar_toggle("Selection outline", "r.selection_outline");
            cvar_toggle("Entity icons", "r.entity_icons", "Icons for lights, cameras, audio sources and other entities without a mesh.");
            cvar_toggle("3D text", "r.text_3d", "World-space 3D text meshes (such as floating area labels and markers).");
            cvar_slider("Move snap", "r.transform_snap_translate", "Step of the move gizmo while snapping.", 0.001f, 10.0f, "%.3f m", 1.0f, 100.0f, 0, ImGuiSliderFlags_Logarithmic);
            cvar_slider("Rotate snap", "r.transform_snap_rotate", "Step of the rotate gizmo while snapping.", 0.1f, 90.0f, "%.1f deg", 1.0f, 180.0f);
            cvar_slider("Scale snap", "r.transform_snap_scale", "Step of the scale gizmo while snapping.", 0.001f, 1.0f, "%.3f", 1.0f, 10.0f, 0, ImGuiSliderFlags_Logarithmic);
        }
        section_end();
    }

    void section_debug()
    {
        uint32_t overlays = 0;
        for (const char* cvar : { "r.physics", "r.ragdoll", "r.aabb", "r.volumes", "r.picking_ray", "r.wireframe" })
        {
            overlays += cvar_get(cvar) != 0.0f ? 1 : 0;
        }
        const string summary = overlays ? to_string(overlays) + " on" : "";

        if (section_begin("Debug", summary, false))
        {
            cvar_toggle("Physics", "r.physics", "Collision shapes and contacts.");
            cvar_toggle("Ragdoll", "r.ragdoll", "Capsules and joints, works while playing.");
            cvar_toggle("Bounding boxes", "r.aabb", "Render and light bounding boxes.");
            cvar_toggle("Volumes", "r.volumes", "Volume component bounds and audio polygons (sound and reverb regions).");
            cvar_toggle("Picking ray", "r.picking_ray");
            cvar_toggle("Wireframe", "r.wireframe");
            cvar_toggle("Occlusion culling", "r.hiz_occlusion", "Hi-Z occlusion culling. Turn off only to debug missing geometry.");
            cvar_toggle("Mesh shaders", "r.mesh_shaders", "Primary opaque path when supported, otherwise vertex-shader pull.");
        }
        section_end();
    }
}

RenderOptions::RenderOptions(Editor* editor) : Widget(editor)
{
    m_title         = "Renderer Options";
    m_visible       = false;
    m_toolbar_order = 4;
    m_toolbar_icon  = static_cast<int>(spartan::IconType::Gear);
    m_alpha         = 1.0f;
    if (!Engine::IsStartupSmokeTest())
        m_size_initial = Vector2(Display::GetWidth() * 0.25f, Display::GetHeight() * 0.6f);
}

void RenderOptions::OnVisible()
{
    display_modes.clear();
    for (const DisplayMode& display_mode : Display::GetDisplayModes())
    {
        // these select texture dimensions, not monitor refresh modes, keep each size once
        // even when it is only advertised at another refresh rate
        const bool duplicate = any_of(display_modes.begin(), display_modes.end(), [&](const DisplayMode& mode)
        {
            return mode.width == display_mode.width && mode.height == display_mode.height;
        });
        if (!duplicate)
        {
            display_modes.emplace_back(display_mode);
        }
    }
}

void RenderOptions::OnTickVisible()
{
    // search stays pinned above the scrolling page and covers every section
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ui::scaled(5.0f));
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SetNextItemShortcut(ImGuiMod_Ctrl | ImGuiKey_F, ImGuiInputFlags_Tooltip);
    if (ImGui::InputTextWithHint("##render_options_search", "Search settings or console variables", filter.InputBuf, IM_ARRAYSIZE(filter.InputBuf), ImGuiInputTextFlags_EscapeClearsAll))
    {
        filter.Build();
    }
    ui::decorate_field();
    ImGui::PopStyleVar();
    ImGui::Dummy(ImVec2(0.0f, ui::scaled(4.0f)));

    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ui::scaled(ImVec2(6.0f, 4.0f)));
    if (ImGui::BeginChild("##render_options_page", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_None))
    {
        visible_row_count = 0;

        section_resolution();
        section_lighting();
        section_post_processing();
        section_grading();
        section_display();
        section_world();
        section_editor();
        section_debug();

        if (filter.IsActive() && visible_row_count == 0)
        {
            ImGui::Dummy(ImVec2(0.0f, ui::scaled(12.0f)));
            ImGui::PushStyleColor(ImGuiCol_Text, style::color_text_muted);
            ImGui::TextWrapped("No settings match \"%s\".", filter.InputBuf);
            ImGui::PopStyleColor();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}
