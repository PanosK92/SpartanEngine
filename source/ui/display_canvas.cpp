/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============================
#include "pch.h"
#include "display_canvas.h"
#include "../file_system/file_system.h"
#include "../rendering/materials/material.h"
#include "../rendering/renderer.h"
#include "../rhi/texture.h"
#include <fstream>
#include <unordered_map>
SP_WARNINGS_OFF
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../editor/imgui/source/imstb_truetype.h"
SP_WARNINGS_ON
//==========================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace
    {
        // columns from the left, the lowest bit is the top dot, from space to underscore
        constexpr uint8_t dot_font[64][5] =
        {
            {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, {0x14,0x7F,0x14,0x7F,0x14},
            {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62}, {0x36,0x49,0x56,0x20,0x50}, {0x00,0x05,0x03,0x00,0x00},
            {0x00,0x1C,0x22,0x41,0x00}, {0x00,0x41,0x22,0x1C,0x00}, {0x2A,0x1C,0x7F,0x1C,0x2A}, {0x08,0x08,0x3E,0x08,0x08},
            {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00}, {0x20,0x10,0x08,0x04,0x02},
            {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00}, {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31},
            {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
            {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00}, {0x00,0x56,0x36,0x00,0x00},
            {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14}, {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x51,0x09,0x06},
            {0x32,0x49,0x79,0x41,0x3E}, {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
            {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01}, {0x3E,0x41,0x49,0x49,0x7A},
            {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00}, {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41},
            {0x7F,0x40,0x40,0x40,0x40}, {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
            {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46}, {0x46,0x49,0x49,0x49,0x31},
            {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F}, {0x1F,0x20,0x40,0x20,0x1F}, {0x3F,0x40,0x38,0x40,0x3F},
            {0x63,0x14,0x08,0x14,0x63}, {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7F,0x41,0x41,0x00},
            {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7F,0x00}, {0x04,0x02,0x01,0x02,0x04}, {0x40,0x40,0x40,0x40,0x40}
        };

        int dot_glyph(char c)
        {
            if (c >= 'a' && c <= 'z')
            {
                c = static_cast<char>(c - 'a' + 'A');
            }
            return c >= ' ' && c <= '_' ? c - ' ' : -1;
        }

        struct Typeface
        {
            vector<unsigned char> data;
            stbtt_fontinfo info = {};
            bool valid          = false;
        };

        // main thread only, like the scripts that draw
        const Typeface& get_font(const string& path)
        {
            static unordered_map<string, unique_ptr<Typeface>> fonts;
            unique_ptr<Typeface>& font = fonts[path];
            if (!font)
            {
                font = make_unique<Typeface>();
                ifstream file(path, ios::binary);
                font->data.assign(istreambuf_iterator<char>(file), istreambuf_iterator<char>());
                const int offset = font->data.empty() ? -1 : stbtt_GetFontOffsetForIndex(font->data.data(), 0);
                font->valid = offset >= 0 && stbtt_InitFont(&font->info, font->data.data(), offset) != 0;
                if (!font->valid)
                {
                    SP_LOG_WARNING("Display font '%s' could not be read", path.c_str());
                }
            }
            return *font;
        }

        int next_codepoint(const string& text, size_t& i)
        {
            const uint8_t c  = static_cast<uint8_t>(text[i++]);
            const int extra  = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : 0;
            int code         = extra == 0 ? c : c & (0x3F >> extra);
            for (int k = 0; k < extra && i < text.size() && (static_cast<uint8_t>(text[i]) & 0xC0) == 0x80; ++k)
            {
                code = (code << 6) | (static_cast<uint8_t>(text[i++]) & 0x3F);
            }
            return code;
        }
    }

    DisplayCanvas::DisplayCanvas(uint32_t width, uint32_t height)
    {
        m_width  = clamp(width, 4u, 1024u);
        m_height = clamp(height, 4u, 1024u);
        m_pixels.assign(static_cast<size_t>(m_width) * m_height * 4, 0);
        for (size_t i = 3; i < m_pixels.size(); i += 4)
        {
            m_pixels[i] = 255;
        }
    }

    void DisplayCanvas::Blend(int x, int y, const Vector4& color, float coverage)
    {
        if (x < 0 || y < 0 || x >= static_cast<int>(m_width) || y >= static_cast<int>(m_height))
        {
            return;
        }
        const float a  = clamp(color.w * coverage, 0.0f, 1.0f);
        uint8_t* pixel = m_pixels.data() + (static_cast<size_t>(y) * m_width + x) * 4;
        const float rgb[] = { color.x, color.y, color.z };
        for (int c = 0; c < 3; ++c)
        {
            pixel[c] = static_cast<uint8_t>(clamp(pixel[c] + (clamp(rgb[c], 0.0f, 1.0f) * 255.0f - pixel[c]) * a, 0.0f, 255.0f) + 0.5f);
        }
    }

    void DisplayCanvas::Clear(const Vector4& color)
    {
        for (int y = 0; y < static_cast<int>(m_height); ++y)
        {
            for (int x = 0; x < static_cast<int>(m_width); ++x)
            {
                Blend(x, y, Vector4(color.x, color.y, color.z, 1.0f), 1.0f);
            }
        }
        m_dirty = true;
    }

    void DisplayCanvas::Rect(float x, float y, float width, float height, const Vector4& color)
    {
        if (!isfinite(x + y + width + height) || width <= 0.0f || height <= 0.0f)
        {
            return;
        }
        const float right  = min(x + width, static_cast<float>(m_width));
        const float bottom = min(y + height, static_cast<float>(m_height));
        for (int py = max(0, static_cast<int>(floorf(y))); static_cast<float>(py) < bottom; ++py)
        {
            const float cover_y = min(bottom, py + 1.0f) - max(y, static_cast<float>(py));
            for (int px = max(0, static_cast<int>(floorf(x))); static_cast<float>(px) < right; ++px)
            {
                const float cover_x = min(right, px + 1.0f) - max(x, static_cast<float>(px));
                Blend(px, py, color, clamp(cover_x, 0.0f, 1.0f) * clamp(cover_y, 0.0f, 1.0f));
            }
        }
        m_dirty = true;
    }

    float DisplayCanvas::TextWidth(const string& text, float size, const string& font_path) const
    {
        const Typeface& font = get_font(font_path);
        if (!font.valid || !(size > 1.0f))
        {
            return 0.0f;
        }
        const float scale = stbtt_ScaleForPixelHeight(&font.info, size);
        float width  = 0.0f;
        int previous = 0;
        for (size_t i = 0; i < text.size();)
        {
            const int code = next_codepoint(text, i);
            int advance = 0, bearing = 0;
            stbtt_GetCodepointHMetrics(&font.info, code, &advance, &bearing);
            width   += (advance + (previous ? stbtt_GetCodepointKernAdvance(&font.info, previous, code) : 0)) * scale;
            previous = code;
        }
        return width;
    }

    float DisplayCanvas::Text(const string& text, float x, float y, float size, const Vector4& color, const string& font_path, float align)
    {
        const float width = TextWidth(text, size, font_path);
        const Typeface& font  = get_font(font_path);
        if (!font.valid || width <= 0.0f || !isfinite(x + y))
        {
            return 0.0f;
        }
        const float scale = stbtt_ScaleForPixelHeight(&font.info, min(size, 256.0f));
        int ascent = 0, descent = 0, gap = 0;
        stbtt_GetFontVMetrics(&font.info, &ascent, &descent, &gap);
        const float baseline = y + ascent * scale;
        float pen    = x - width * align;
        int previous = 0;
        vector<unsigned char> glyph;
        for (size_t i = 0; i < text.size();)
        {
            const int code = next_codepoint(text, i);
            if (previous)
            {
                pen += stbtt_GetCodepointKernAdvance(&font.info, previous, code) * scale;
            }
            previous = code;
            const float whole   = floorf(pen);
            const float base    = floorf(baseline);
            const float shift_x = pen - whole;
            const float shift_y = baseline - base;
            int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            stbtt_GetCodepointBitmapBoxSubpixel(&font.info, code, scale, scale, shift_x, shift_y, &x0, &y0, &x1, &y1);
            const int w = x1 - x0, h = y1 - y0;
            if (w > 0 && h > 0 && whole + x1 > 0.0f && whole + x0 < static_cast<float>(m_width))
            {
                glyph.assign(static_cast<size_t>(w) * h, 0);
                stbtt_MakeCodepointBitmapSubpixel(&font.info, glyph.data(), w, h, w, scale, scale, shift_x, shift_y, code);
                for (int gy = 0; gy < h; ++gy)
                {
                    for (int gx = 0; gx < w; ++gx)
                    {
                        if (const unsigned char coverage = glyph[static_cast<size_t>(gy) * w + gx])
                        {
                            Blend(static_cast<int>(whole) + x0 + gx, static_cast<int>(base) + y0 + gy, color, coverage / 255.0f);
                        }
                    }
                }
            }
            int advance = 0, bearing = 0;
            stbtt_GetCodepointHMetrics(&font.info, code, &advance, &bearing);
            pen += advance * scale;
        }
        m_dirty = true;
        return width;
    }

    bool DisplayCanvas::HasDots(const string& text)
    {
        return all_of(text.begin(), text.end(), [](char c) { return dot_glyph(c) >= 0; });
    }

    float DisplayCanvas::DotsWidth(const string& text, float dot)
    {
        const size_t count = static_cast<size_t>(count_if(text.begin(), text.end(), [](char c) { return dot_glyph(c) >= 0; }));
        return count ? (count * 6.0f - 1.0f) * dot : 0.0f;
    }

    float DisplayCanvas::Dots(const string& text, float x, float y, float dot, const Vector4& color, const Vector4& off, float align)
    {
        const float width = DotsWidth(text, dot);
        if (width <= 0.0f || !(dot > 0.2f))
        {
            return 0.0f;
        }
        float pen        = x - width * align;
        const float body = dot * 0.86f; // a hair of dark between neighbours
        for (const char c : text)
        {
            const int glyph = dot_glyph(c);
            if (glyph < 0)
            {
                continue;
            }
            for (int column = 0; column < 5; ++column)
            {
                for (int row = 0; row < 7; ++row)
                {
                    const bool lit = (dot_font[glyph][column] >> row) & 1;
                    if (lit || off.w > 0.0f)
                    {
                        Rect(pen + column * dot, y + row * dot, body, body, lit ? color : off);
                    }
                }
            }
            pen += dot * 6.0f;
        }
        return width;
    }

    void DisplayCanvas::Upload()
    {
        if (!m_dirty)
        {
            return;
        }
        m_dirty = false;
        if (!m_texture)
        {
            vector<RHI_Texture_Slice> slices(1);
            slices[0].mips.resize(1);
            slices[0].mips[0].bytes.resize(m_pixels.size());
            memcpy(slices[0].mips[0].bytes.data(), m_pixels.data(), m_pixels.size());
            m_texture  = make_shared<RHI_Texture>(RHI_Texture_Type::Type2D, m_width, m_height, 1, 1, RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Srv | RHI_Texture_Srgb, "display_canvas", move(slices));
            m_uploaded = m_pixels;
            return;
        }
        if (m_uploaded != m_pixels)
        {
            Renderer::QueueTextureRegionUpload(m_texture, 0, 0, m_width, m_height, m_pixels.data());
            m_uploaded = m_pixels;
        }
    }

    void DisplayCanvas::Apply(Material& material)
    {
        m_dirty = m_dirty || !m_texture;
        Upload();
        material.SetTexture(MaterialTextureType::Color, m_texture);
    }
}
