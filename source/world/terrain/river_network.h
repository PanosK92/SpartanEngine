/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =================
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "../../math/vector2.h"
#include "../../math/vector3.h"
//============================

namespace spartan
{
    // Authored rivers in terrain space, read from terrain/rivers.xml. Immutable once loaded, so the
    // detail workers can share it. The ground is never edited: the fine pages ask for the shape of the
    // valley at every sample, which lets a bed be metres wide on a grid that is much coarser.
    class RiverNetwork
    {
    public:
        struct Point
        {
            math::Vector3 position; // y is the water level
            math::Vector2 tangent;  // downstream
            float radius   = 1.0f;
            float distance = 0.0f;  // metres from the spring
            float pool     = 0.0f;  // phase of the pools and riffles, one turn in about thirteen half widths
            float bend     = 0.0f;  // -1..1, positive when the outer bank lies on the side axis
            math::Vector2 Side() const { return { tangent.y, -tangent.x }; }
        };

        struct River
        {
            std::string name;
            std::string joins;
            std::vector<Point> points;
        };

        // small things that belong to the water, stones on the bars and plants on the banks
        struct Scatter
        {
            std::string name;
            std::string model;
            std::string zone;         // bed, bar or bank
            float density    = 10.0f; // per 100 m of river
            float scale_min  = 1.0f;
            float scale_max  = 1.0f;
            float cluster    = 0.0f;  // 0 even, 1 in patches
            float sink       = 0.2f;  // share of the height below the ground
            float tilt       = 0.0f;  // degrees
            math::Vector3 tint = math::Vector3::One; // over the colour of the model
            float distance   = 200.0f;
            bool shadows     = false;
            bool collision   = false;
            bool foliage     = false;
        };

        struct Shape
        {
            float height   = 0.0f;
            float edge     = 1.0e6f; // metres outside the water line, negative in the channel
            float level    = 0.0f;   // of the nearest water
            float opening  = 1.0e6f; // metres outside the straight sided gap a bridge leaves
            float sediment = 0.0f;   // share of loose sand and gravel
        };

        // where a road passes over the water
        struct Crossing
        {
            math::Vector2 center;
            math::Vector2 flow;
            float level  = 0.0f;
            float radius = 0.0f;
        };

        static std::shared_ptr<const RiverNetwork> Load(const std::string& path, float sea_level);

        // false for almost all of the ground, test it before the calls below
        bool Reaches(float x, float z) const { return !FindCell(x, z).empty(); }
        bool Reaches(float min_x, float min_z, float max_x, float max_z) const;
        bool GetBounds(float& min_x, float& min_z, float& max_x, float& max_z) const;
        Shape Evaluate(float x, float z, float ground) const;
        bool FindCrossing(const math::Vector3& a, const math::Vector3& b, Crossing& crossing) const;
        // the stretches of a road that a bridge and its wing walls carry, start and end in metres along it
        std::vector<math::Vector2> FindBridges(const std::vector<math::Vector3>& road) const;

        const std::vector<River>& GetRivers() const     { return m_rivers; }
        const std::vector<Scatter>& GetScatter() const  { return m_scatter; }
        const std::string& GetBridgeMaterial() const    { return m_bridge_material; }
        const std::string& GetFish() const              { return m_fish; }
        uint64_t GetHash() const                        { return m_hash; }

        // metres of loose gravel past the water line on one side of a point
        static float BarWidth(const Point& point, float side);
        // half the gap a bridge leaves, wide enough for the wandering water line
        static float OpeningRadius(float radius) { return radius * 1.2f + 0.2f; }
        // the walls that hold the road beside the opening, from the abutment to where a bank can take over
        static constexpr float abutment_clearance = 0.8f;
        static float WingLength(float height) { return std::clamp(height * 1.5f, 3.0f, 30.0f); }

    private:
        struct Reach { uint16_t river; uint16_t first; };

        void BuildIndex();
        const std::vector<Reach>& FindCell(float x, float z) const;

        std::vector<River> m_rivers;
        std::vector<Scatter> m_scatter;
        std::vector<std::vector<Reach>> m_cells;
        std::string m_bridge_material;
        std::string m_fish;
        float m_min_x     = 0.0f;
        float m_min_z     = 0.0f;
        uint32_t m_width  = 0;
        uint32_t m_height = 0;
        float m_sea_level = 0.0f;
        uint64_t m_hash   = 0;
    };
}
