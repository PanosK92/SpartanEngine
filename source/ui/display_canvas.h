/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ================
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "../math/vector4.h"
//===========================

namespace spartan
{
    class Material;
    class RHI_Texture;

    // A small picture a script paints and a material shows, for the screens that exist inside the world:
    // a car radio, a clock, a sign. Colors are 0 to 1, positions are pixels from the top left.
    class DisplayCanvas
    {
    public:
        DisplayCanvas(uint32_t width, uint32_t height);

        uint32_t GetWidth() const  { return m_width; }
        uint32_t GetHeight() const { return m_height; }

        void Clear(const math::Vector4& color);
        void Rect(float x, float y, float width, float height, const math::Vector4& color);
        // align 0 starts at x, 0.5 centers on it, 1 ends there. returns the width
        float Text(const std::string& text, float x, float y, float size, const math::Vector4& color, const std::string& font, float align);
        float TextWidth(const std::string& text, float size, const std::string& font) const;
        // a five by seven dot matrix, every dot a square of the given size. letters it has no dots for are skipped.
        // off is the color of an unlit dot, and only drawn when it has any alpha
        float Dots(const std::string& text, float x, float y, float dot, const math::Vector4& color, const math::Vector4& off, float align);
        static float DotsWidth(const std::string& text, float dot);
        static bool HasDots(const std::string& text);

        // hands the picture to the gpu, nothing happens while it has not changed
        void Upload();
        void Apply(Material& material);

    private:
        void Blend(int x, int y, const math::Vector4& color, float coverage);

        uint32_t m_width  = 0;
        uint32_t m_height = 0;
        bool m_dirty      = true;
        std::vector<uint8_t> m_pixels;
        std::vector<uint8_t> m_uploaded;
        std::shared_ptr<RHI_Texture> m_texture;
    };
}
