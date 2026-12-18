/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ============
#include <cstdint>
#include <string>
#include <vector>
#include "tree_species.h"
//=======================

// Bakes matched bark and foliage maps. Summer shoots use the species' leaf or
// needle atlas. The fallback painter builds four whole sprays in a 2x2 sheet.
namespace spartan::trees
{
    struct texture_set
    {
        uint32_t bark_size = 1024;
        uint32_t leaf_size = 2048;
        std::vector<uint8_t> bark_albedo;    // srgb rgba8
        std::vector<uint8_t> bark_normal;    // tangent space rgba8
        std::vector<uint8_t> bark_roughness; // linear rgba8
        std::vector<uint8_t> bark_occlusion; // linear rgba8
        std::vector<uint8_t> leaf_albedo;    // srgb rgba8, alpha is the cutout
        std::vector<uint8_t> leaf_normal;    // tangent space rgba8
        std::vector<uint8_t> leaf_roughness; // linear rgba8
        std::vector<uint8_t> leaf_occlusion; // linear rgba8
    };

    struct texture_paths
    {
        std::string bark_albedo;
        std::string bark_normal;
        std::string bark_roughness;
        std::string bark_occlusion;
        std::string bark_height;
        std::string leaf_albedo;
        std::string leaf_normal;
        std::string leaf_roughness;
        std::string leaf_occlusion;
        std::string leaf_height;
    };

    bool generate_textures(const species& s, season time, texture_set& output);

    // Reuse all eight maps. Only the editor's preview cache may discard superseded sets.
    bool ensure_textures(const species& s, season time, const std::string& directory, texture_paths& paths, bool replace_preview = false);
}
