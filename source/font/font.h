/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =====================
#include <memory>
#include <unordered_map>
#include "glyph.h"
#include "../rendering/materials/color.h"
#include "../resource/i_resource.h"
#include "../rhi/vertex.h"
#include "../math/rectangle.h"
//================================

namespace spartan
{
    class RHI_Buffer;
    class RHI_CommandList;
    class RHI_Texture;

    namespace math
    {
        class Vector2;
    }

    enum Font_Hinting_Type
    {
        Font_Hinting_None,
        Font_Hinting_Light,
        Font_Hinting_Normal
    };

    enum Font_Outline_Type
    {
        Font_Outline_None,
        Font_Outline_Edge,
        Font_Outline_Positive,
        Font_Outline_Negative
    };

    class Font : public IResource
    {
    public:
        Font(const std::string& file_path, const uint32_t font_size, const Color& color, const Font_Outline_Type outline = Font_Outline_Positive);
        ~Font() = default;

        // iresource
        void SaveToFile(const std::string& file_path) override;
        bool LoadFromFile(const std::string& file_path) override;

        // text, the screen percentage variant places the first baseline at the position and uses the font color
        void AddText(const char* text, const math::Vector2& position_screen_percentage);

        // pixel space with a top left origin, the position is the top of the line box
        // tabular digits share one advance so changing numbers do not shift the layout
        // tracking is extra screen pixels after every glyph, wide tracked capitals are the trailer title look
        // scale resizes the glyphs from their atlas size, so one atlas serves every output resolution
        void AddText(const char* text, const math::Vector2& position_pixels, const Color& color, const bool tabular_digits = true, const float tracking = 0.0f, const float scale = 1.0f);
        float GetTextWidth(const char* text, const bool tabular_digits = true, const float tracking = 0.0f, const float scale = 1.0f);
        // the em size in pixels the atlas was rasterized at, sizes are points at 96 dpi
        float GetPixelSize() const  { return static_cast<float>(m_font_size) * 96.0f / 72.0f; }
        float GetAscent() const     { return static_cast<float>(m_ascent); }
        float GetLineHeight() const { return static_cast<float>(m_ascent + m_descent); }

        // solid quad in pixel space, drawn in submission order with the text of this font
        void AddRect(const math::Vector2& min_pixels, const math::Vector2& max_pixels, const Color& color);

        // frosted glass, the frame under this pixel rectangle is blurred before any text of this frame is drawn
        void AddBackdropBlur(const math::Vector2& min_pixels, const math::Vector2& max_pixels);
        const std::vector<math::Rectangle>& GetBackdropBlurs() const;

        bool HasText() const;
        bool HasUploadedText() const;

        // color
        const Color& GetColor() const     { return m_color; }
        void SetColor(const Color& color) { m_color = color; }

        // color outline
        const Color& GetColorOutline() const     { return m_color_outline; }
        void SetColorOutline(const Color& color) { m_color_outline = color; }

        // outline
        void SetOutline(const Font_Outline_Type outline) { m_outline = outline; }
        const Font_Outline_Type GetOutline() const       { return m_outline; }

        // outline size
        void SetOutlineSize(const uint32_t outline_size) { m_outline_size = outline_size; }
        const uint32_t GetOutlineSize() const            { return m_outline_size; }

        // atlas
        const auto& GetAtlas() const                                    { return m_atlas; }
        void SetAtlas(const std::shared_ptr<RHI_Texture>& atlas)        { m_atlas = atlas; }
        const auto& GetAtlasOutline() const                             { return m_atlas_outline; }
        void SetAtlasOutline(const std::shared_ptr<RHI_Texture>& atlas) { m_atlas_outline = atlas; }

        // misc
        void UpdateVertexAndIndexBuffers();
        uint32_t GetIndexCount();

        // properties
        void SetSize(uint32_t size);
        RHI_Buffer* GetIndexBuffer() const                          { return m_buffers_index[m_buffer_index].get(); }
        RHI_Buffer* GetVertexBuffer() const                         { return m_buffers_vertex[m_buffer_index].get(); }
        uint32_t GetSize() const                                    { return m_font_size; }
        Font_Hinting_Type GetHinting() const                        { return m_hinting; }
        auto GetForceAutohint() const                               { return m_force_autohint; }
        void SetGlyph(const uint32_t char_code, const Glyph& glyph) { m_glyphs[char_code] = glyph; }

    private:
        void add_text_baseline(const char* text, float x, float y, const uint32_t color, const bool tabular_digits, const float tracking = 0.0f, const float scale = 1.0f);
        void add_quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, const uint32_t color);

        uint32_t m_font_size        = 14;
        uint32_t m_outline_size     = 2;
        bool m_force_autohint       = false;
        Font_Hinting_Type m_hinting = Font_Hinting_Normal;
        Font_Outline_Type m_outline = Font_Outline_Positive;
        Color m_color               = Color(1.0f, 1.0f, 1.0f, 1.0f);
        Color m_color_outline       = Color(0.0f, 0.0f, 0.0f, 1.0f);
        uint32_t m_char_max_width   = 0;
        uint32_t m_char_max_height  = 0;
        uint32_t m_digit_advance    = 0;
        int32_t m_ascent            = 0;
        int32_t m_descent           = 0;
        std::unordered_map<uint32_t, Glyph> m_glyphs;
        std::shared_ptr<RHI_Texture> m_atlas;
        std::shared_ptr<RHI_Texture> m_atlas_outline;
        std::vector<RHI_Vertex_Pos2dTexCol8> m_vertices;
        std::vector<uint32_t> m_indices;
        std::vector<math::Rectangle> m_backdrop_blurs;
        std::vector<math::Rectangle> m_backdrop_blurs_uploaded;

        static const uint32_t buffer_count               = 8;
        uint32_t m_buffer_index                          = 0;
        uint64_t m_upload_frame                          = UINT64_MAX;
        std::array<uint32_t, buffer_count> m_index_count = { 0 };
        std::array<std::shared_ptr<RHI_Buffer>, buffer_count> m_buffers_index;
        std::array<std::shared_ptr<RHI_Buffer>, buffer_count> m_buffers_vertex;
    };
}
