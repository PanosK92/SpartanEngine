/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "hud.h"
#include "imgui.h"
#include "../core/engine.h"
#include "../core/thread_pool.h"
#include "../rhi/texture.h"
#include "imgui/source/imgui.h"
#include "imgui/source/imgui_internal.h"
#include "widgets/viewport.h"
using namespace std;
using namespace spartan::math;

namespace spartan::hud
{
    namespace
    {
        unordered_map<string, ImFont*> fonts;

        struct Picture
        {
            shared_ptr<RHI_Texture> texture = make_shared<RHI_Texture>();
            atomic<bool> loaded             = false;
            int last_frame                  = 0;
        };
        unordered_map<string, shared_ptr<Picture>> pictures;
        constexpr int picture_idle_frames = 600; // far longer than the render thread can still hold a draw of it

        // the editor viewport while the editor shows, the whole window otherwise
        bool region(ImVec2& position, ImVec2& size)
        {
            ImGuiContext* context = ImGui::GetCurrentContext();
            if (!context)
            {
                return false;
            }

            const ImGuiViewport* main_viewport = ImGui::GetMainViewport();
            position = main_viewport->Pos;
            size     = main_viewport->Size;
            const Vector2& viewport_position = Viewport::GetScreenPosition();
            const Vector2& viewport_size     = Viewport::GetScreenSize();
            if (Engine::IsFlagSet(EngineMode::EditorVisible) && viewport_size.x > 100.0f && viewport_size.y > 100.0f)
            {
                position = ImVec2(viewport_position.x, viewport_position.y);
                size     = ImVec2(viewport_size.x, viewport_size.y);
            }
            return size.x > 0.0f && size.y > 0.0f;
        }

        ImDrawList* begin_draw(ImVec2& origin)
        {
            ImGuiContext* context = ImGui::GetCurrentContext();
            if (!context || !context->WithinFrameScope)
            {
                return nullptr;
            }

            ImVec2 size;
            if (!region(origin, size))
            {
                return nullptr;
            }

            ImDrawList* draw_list = gui::game_draw_list();
            draw_list->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), false);
            return draw_list;
        }

        void end_draw(ImDrawList* draw_list)
        {
            draw_list->PopClipRect();
        }

        ImU32 to_color(const Vector4& color)
        {
            return ImGui::ColorConvertFloat4ToU32(ImVec4(color.x, color.y, color.z, color.w));
        }

        // recolours white vertices added since first by position, anti-aliased fringes keep their fade
        template<typename F>
        void paint(ImDrawList* draw_list, int first, F&& color_at)
        {
            for (int i = first; i < draw_list->VtxBuffer.Size; i++)
            {
                ImDrawVert& vertex = draw_list->VtxBuffer[i];
                Vector4 color      = color_at(vertex.pos);
                color.w           *= static_cast<float>((vertex.col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
                vertex.col         = to_color(color);
            }
        }

        ImFont* get_font(const string& key)
        {
            auto it = fonts.find(key);
            if (it != fonts.end() && it->second)
            {
                return it->second;
            }
            if (key == "bold" && gui::font_bold)
            {
                return gui::font_bold;
            }
            if (key == "mono" && gui::font_mono)
            {
                return gui::font_mono;
            }
            return gui::font_normal ? gui::font_normal : ImGui::GetFont();
        }

        // letter spacing walks the glyphs one by one, tracked capitals are what titles and menus are made of
        float measure_text(ImFont* font, float size, const string& content, float spacing)
        {
            if (spacing == 0.0f)
            {
                return font->CalcTextSizeA(size, FLT_MAX, 0.0f, content.c_str()).x;
            }

            ImFontBaked* baked = font->GetFontBaked(size);
            float width        = 0.0f;
            uint32_t count     = 0;
            const char* cursor = content.c_str();
            const char* end    = cursor + content.size();
            while (cursor < end)
            {
                unsigned int c = 0;
                cursor += ImTextCharFromUtf8(&c, cursor, end);
                width  += baked->GetCharAdvance(static_cast<ImWchar>(c));
                count++;
            }
            return width + spacing * static_cast<float>(count > 0 ? count - 1 : 0);
        }
    }

    Vector2 get_origin()
    {
        ImVec2 position, size;
        return region(position, size) ? Vector2(position.x, position.y) : Vector2::Zero;
    }

    Vector2 get_size()
    {
        ImVec2 position, size;
        if (!region(position, size))
        {
            return Vector2(0.0f, 0.0f);
        }
        return Vector2(size.x, size.y);
    }

    Vector2 get_mouse_position()
    {
        ImVec2 position, size;
        if (!region(position, size))
        {
            return Vector2(-1.0f, -1.0f);
        }
        const ImVec2 mouse = ImGui::GetMousePos();
        return Vector2(mouse.x - position.x, mouse.y - position.y);
    }

    bool load_font(const string& name, const string& path)
    {
        if (fonts.count(name))
        {
            return fonts[name] != nullptr;
        }
        if (!ImGui::GetCurrentContext() || !FileSystem::Exists(path))
        {
            SP_LOG_WARNING("hud font %s not found at %s", name.c_str(), path.c_str());
            return false;
        }
        fonts[name] = ImGui::GetIO().Fonts->AddFontFromFileTTF(path.c_str(), 32.0f);
        return fonts[name] != nullptr;
    }

    void rect(float x, float y, float w, float h, const Vector4& color, float rounding)
    {
        ImVec2 origin;
        if (ImDrawList* draw_list = begin_draw(origin))
        {
            draw_list->AddRectFilled(ImVec2(origin.x + x, origin.y + y), ImVec2(origin.x + x + w, origin.y + y + h), to_color(color), rounding);
            end_draw(draw_list);
        }
    }

    void rect_outline(float x, float y, float w, float h, const Vector4& color, float thickness, float rounding)
    {
        ImVec2 origin;
        if (ImDrawList* draw_list = begin_draw(origin))
        {
            draw_list->AddRect(ImVec2(origin.x + x, origin.y + y), ImVec2(origin.x + x + w, origin.y + y + h), to_color(color), rounding, thickness);
            end_draw(draw_list);
        }
    }

    void rect_gradient(float x, float y, float w, float h, const Vector4& top_left, const Vector4& top_right, const Vector4& bottom_right, const Vector4& bottom_left, float rounding)
    {
        ImVec2 origin;
        if (w <= 0.0f || h <= 0.0f)
        {
            return;
        }
        if (ImDrawList* draw_list = begin_draw(origin))
        {
            const ImVec2 corner(origin.x + x, origin.y + y);
            const ImVec2 opposite(corner.x + w, corner.y + h);
            if (rounding > 0.0f)
            {
                const int first = draw_list->VtxBuffer.Size;
                draw_list->AddRectFilled(corner, opposite, IM_COL32_WHITE, rounding);
                paint(draw_list, first, [&](const ImVec2& position)
                {
                    const float u        = clamp((position.x - corner.x) / w, 0.0f, 1.0f);
                    const float v        = clamp((position.y - corner.y) / h, 0.0f, 1.0f);
                    const Vector4 top    = top_left + (top_right - top_left) * u;
                    const Vector4 bottom = bottom_left + (bottom_right - bottom_left) * u;
                    return top + (bottom - top) * v;
                });
            }
            else
            {
                draw_list->AddRectFilledMultiColor(corner, opposite, to_color(top_left), to_color(top_right), to_color(bottom_right), to_color(bottom_left));
            }
            end_draw(draw_list);
        }
    }

    void glass(float x, float y, float w, float h, float rounding, float alpha)
    {
        ImGuiContext* context = ImGui::GetCurrentContext();
        ImVec2 origin, size;
        if (alpha <= 0.0f || w <= 0.0f || h <= 0.0f || !context || !context->WithinFrameScope || !region(origin, size))
        {
            return;
        }

        // panes belong to a window, this one only exists to lie between the world and the hud's own list
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoDocking;
        ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
        ImGui::SetNextWindowPos(origin, ImGuiCond_Always);
        ImGui::SetNextWindowSize(size, ImGuiCond_Always);
        if (gui::begin_game_window("##hud_glass", nullptr, flags))
        {
            const ImVec2 corner(max(origin.x + x, origin.x), max(origin.y + y, origin.y));
            const ImVec2 opposite(min(origin.x + x + w, origin.x + size.x), min(origin.y + y + h, origin.y + size.y));
            if (opposite.x > corner.x && opposite.y > corner.y)
            {
                gui::glass_pane(corner, opposite, rounding, alpha);
                // imgui drops the list of a window that draws nothing, and its panes with it
                ImGui::GetWindowDrawList()->AddRectFilled(corner, ImVec2(corner.x + 1.0f, corner.y + 1.0f), IM_COL32(0, 0, 0, 1));
            }
        }
        ImGui::End();
    }

    void shadow(float x, float y, float w, float h, const Vector4& color, float spread, float rounding)
    {
        ImVec2 origin;
        if (spread <= 0.0f || w <= 0.0f || h <= 0.0f)
        {
            return;
        }
        if (ImDrawList* draw_list = begin_draw(origin))
        {
            const int rings  = clamp(static_cast<int>(spread / 2.0f), 6, 24);
            const float step = spread / static_cast<float>(rings);
            for (int i = 0; i < rings; i++)
            {
                const float fade   = 1.0f - (static_cast<float>(i) + 0.5f) / static_cast<float>(rings);
                const float expand = step * (static_cast<float>(i) + 0.5f);
                draw_list->AddRect(ImVec2(origin.x + x - expand, origin.y + y - expand), ImVec2(origin.x + x + w + expand, origin.y + y + h + expand),
                    to_color(Vector4(color.x, color.y, color.z, color.w * fade * fade)), rounding + expand, step + 0.5f);
            }
            end_draw(draw_list);
        }
    }

    void line(float x1, float y1, float x2, float y2, const Vector4& color, float thickness)
    {
        ImVec2 origin;
        if (ImDrawList* draw_list = begin_draw(origin))
        {
            draw_list->AddLine(ImVec2(origin.x + x1, origin.y + y1), ImVec2(origin.x + x2, origin.y + y2), to_color(color), thickness);
            end_draw(draw_list);
        }
    }

    void circle(float x, float y, float radius, const Vector4& color, float thickness)
    {
        ImVec2 origin;
        if (ImDrawList* draw_list = begin_draw(origin))
        {
            if (thickness > 0.0f)
            {
                draw_list->AddCircle(ImVec2(origin.x + x, origin.y + y), radius, to_color(color), 0, thickness);
            }
            else
            {
                draw_list->AddCircleFilled(ImVec2(origin.x + x, origin.y + y), radius, to_color(color));
            }
            end_draw(draw_list);
        }
    }

    void arc(float x, float y, float radius, float start, float end, const Vector4& color, float thickness, const Vector4& end_color)
    {
        const float sweep = end - start;
        ImVec2 origin;
        if (radius <= 0.0f || thickness <= 0.0f || sweep <= 0.0f)
        {
            return;
        }
        if (ImDrawList* draw_list = begin_draw(origin))
        {
            const float to_radians = 3.14159265f / 180.0f;
            const ImVec2 center(origin.x + x, origin.y + y);
            const int first = draw_list->VtxBuffer.Size;
            draw_list->PathArcTo(center, radius, start * to_radians, end * to_radians, max(4, static_cast<int>(ceilf(sweep / 2.0f))));
            draw_list->PathStroke(IM_COL32_WHITE, thickness);

            // one stroke has no seams, so a translucent blend is painted onto its vertices instead of being cut into pieces
            paint(draw_list, first, [&](const ImVec2& position)
            {
                float along = fmodf(atan2f(position.y - center.y, position.x - center.x) / to_radians - start, 360.0f);
                along       = along < 0.0f ? along + 360.0f : along;
                along       = along > (sweep + 360.0f) * 0.5f ? 0.0f : min(along / sweep, 1.0f);
                return color + (end_color - color) * along;
            });
            end_draw(draw_list);
        }
    }

    void triangle(float x1, float y1, float x2, float y2, float x3, float y3, const Vector4& color)
    {
        ImVec2 origin;
        if (ImDrawList* draw_list = begin_draw(origin))
        {
            draw_list->AddTriangleFilled(ImVec2(origin.x + x1, origin.y + y1), ImVec2(origin.x + x2, origin.y + y2), ImVec2(origin.x + x3, origin.y + y3), to_color(color));
            end_draw(draw_list);
        }
    }

    bool image(const string& path, float x, float y, float w, float h, const Vector4& color, float rounding, float zoom)
    {
        if (w <= 0.0f || h <= 0.0f || !ImGui::GetCurrentContext())
        {
            return false;
        }

        const int frame = ImGui::GetFrameCount();
        shared_ptr<Picture>& picture = pictures[path];
        if (!picture)
        {
            picture = make_shared<Picture>();
            if (FileSystem::Exists(path))
            {
                ThreadPool::AddTask([picture = picture, path]()
                {
                    picture->loaded = picture->texture->LoadFromFile(path);
                });
            }
            else
            {
                SP_LOG_WARNING("hud picture not found at %s", path.c_str());
            }
        }
        picture->last_frame = frame;
        const shared_ptr<Picture> current = picture;
        erase_if(pictures, [frame](const auto& entry)
        {
            // a use count over one is a load that still runs
            return entry.second.use_count() == 1 && frame - entry.second->last_frame > picture_idle_frames;
        });

        RHI_Texture* texture = current->texture.get();
        if (!current->loaded || texture->GetResourceState() != ResourceState::PreparedForGpu || !texture->GetRhiResource())
        {
            return false;
        }

        ImVec2 origin;
        ImDrawList* draw_list = begin_draw(origin);
        if (!draw_list)
        {
            return false;
        }

        const float picture_aspect = static_cast<float>(texture->GetWidth()) / static_cast<float>(texture->GetHeight());
        const float frame_aspect   = w / h;
        const float half           = 0.5f / max(zoom, 1.0f);
        const ImVec2 reach(half * min(frame_aspect / picture_aspect, 1.0f), half * min(picture_aspect / frame_aspect, 1.0f));
        draw_list->AddImageRounded(reinterpret_cast<ImTextureID>(texture), ImVec2(origin.x + x, origin.y + y), ImVec2(origin.x + x + w, origin.y + y + h),
            ImVec2(0.5f - reach.x, 0.5f - reach.y), ImVec2(0.5f + reach.x, 0.5f + reach.y), to_color(color), rounding);
        end_draw(draw_list);
        return true;
    }

    void release_images()
    {
        pictures.clear();
    }

    float text_width(const string& content, float size, const string& font, float spacing)
    {
        if (!ImGui::GetCurrentContext())
        {
            return 0.0f;
        }
        return measure_text(get_font(font), size, content, spacing);
    }

    float text(const string& content, float x, float y, float size, const Vector4& color, const string& font_name, float align, float spacing)
    {
        ImVec2 origin;
        ImDrawList* draw_list = begin_draw(origin);
        if (!draw_list)
        {
            return 0.0f;
        }

        ImFont* font            = get_font(font_name);
        const float width       = measure_text(font, size, content, spacing);
        const ImU32 color_u32   = to_color(color);
        ImVec2 position(origin.x + x - width * align, origin.y + y);

        if (spacing == 0.0f)
        {
            draw_list->AddText(font, size, position, color_u32, content.c_str());
        }
        else
        {
            ImFontBaked* baked = font->GetFontBaked(size);
            const char* cursor = content.c_str();
            const char* end    = cursor + content.size();
            while (cursor < end)
            {
                unsigned int c         = 0;
                const char* glyph_end  = cursor + ImTextCharFromUtf8(&c, cursor, end);
                draw_list->AddText(font, size, position, color_u32, cursor, glyph_end);
                position.x            += baked->GetCharAdvance(static_cast<ImWchar>(c)) + spacing;
                cursor                 = glyph_end;
            }
        }

        end_draw(draw_list);
        return width;
    }
}
