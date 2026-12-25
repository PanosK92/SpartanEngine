/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include <functional>
#include <string>

//= INCLUDES ===============
#include <vector>
#include <cstdint>
//==========================

namespace pugi { class xml_node; }

namespace spartan
{
    class Entity;

    // terrain prop scatter
    class WorldHelpers
    {
    public:
        // Include authored scatter models in the initial parallel resource load.
        static void CollectScatterImports(const pugi::xml_node& terrain,
            const std::function<void(const std::string&, uint32_t)>& enqueue);

        // spawn biome-masked grass, rocks and trees on an existing terrain
        static void PopulateTerrainBiomeProps(class Terrain* terrain);
        // Main-thread steps; returns true when all camera-first tile batches are published.
        static std::function<bool()> BeginTerrainBiomeProps(class Terrain* terrain);
        // stones and plants along the authored rivers of the terrain
        static void PopulateRivers(class Terrain* terrain);

        // place the mesh layers again on the given tiles only, the rest of the map keeps its props
        static void RepopulateTerrainProps(class Terrain* terrain, const std::vector<uint32_t>& tile_indices);

        // rebind grass and micro detail to the current height map and biome mask, leaves cpu props alone
        static void RefreshTerrainGpuScatter(class Terrain* terrain);

        // sweeps every terrain prop out of the world, wherever it currently sits in the hierarchy
        static void RemoveTerrainProps();

        // releases the long lived meshes and materials owned by the builders, called from world shutdown
        static void Clear();
    };
}
