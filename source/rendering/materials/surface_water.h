/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "../../math/vector3.h"
#include "../../math/vector4.h"
#include <array>
#include <span>
namespace spartan
{
    // Matches DirtCommand in car_dirt.hlsl. Each command is in vehicle space.
    struct SurfaceDirtCommand
    {
        math::Vector4 position; // xyz origin, w command kind
        math::Vector4 normal;   // xyz unit normal at the impact, w amount
        math::Vector4 velocity; // xyz tangential travel, w removed sediment for a rinse or scrape length
        math::Vector4 color;    // rgb dry albedo, w coarseness or scrape width
    };
    static_assert(sizeof(SurfaceDirtCommand) == 64);

    // Inner and outer ends of the moving rubber edge in chassis metres.
    struct SurfaceWiper
    {
        math::Vector3 start, end;
        bool active = false;
    };

    // Borrowed CPU payloads remain alive and immutable until rendering finishes this frame.
    struct SurfaceWater
    {
        static constexpr uint32_t drops_max = 131000;
        static constexpr uint32_t dirt_commands_max = 256;
        static constexpr uint32_t dirt_entries_max = 262144;
        static constexpr uint32_t dirt_receivers_max = (1u << 14) - 1u;
        static constexpr uint32_t wipers_max = 2;
        uint64_t entity_id = 0; // physics root, supplies the atlas coordinate frame
        uint64_t body_id = 0;   // only this model's subtree is in the atlas
        bool active = false;
        float wetness = 0.0f;
        std::array<math::Vector3, 3> axes{};
        uint32_t version = 0, width = 0, height = 0;
        float texel_size = 0, clock = 0, micro_life = 0, residue_mass = 0;
        math::Vector3 origin, box_min;
        std::array<math::Vector4, 6> faces{};
        // Immutable for the lifetime of an atlas version. The shader samples the
        // owning face for shading and uses all six projections for motion across seams.
        std::span<const float> surface;
        std::span<const uint32_t> geometry; // pairs of float height bits and snorm8 xyz | kind:2 | shelter:3 | convexity:3
        std::span<const uint32_t> paint;    // face << 24 | texel
        uint32_t windshield_count = 0;      // leading entries in paint
        std::array<SurfaceWiper, wipers_max> wipers{};

        // Per-frame input to the GPU simulation in the car's coordinate frame.
        math::Vector3 specific, air, gravity;
        float rain = 0, exposure = 0, dryness = 0, delta_time = 0;
        uint32_t reset = 0; // separate from version so drying the car preserves its dirt
        bool prewarm = false;

        // the dirt and the paint damage on the same car, in the same atlas
        bool dirt_active = false;
        bool dirt_dirty = false;
        bool wheel_water = false; // wheel impacts can start runoff even after rain stops
        bool soil_body = false; // a whole-body authoring command needs more than one group
        uint32_t dirt_version = 0; // wash clears deposits and sediment carried by drops
        uint32_t wear_version = 0; // only repair or changing bodies clears scratches
        float dirt_clock = 0;
        std::span<const SurfaceDirtCommand> dirt_commands;
        // The first entries index marks by receiver. IDs identify individual render entities
        // even when wheels share a mesh or moving parts share a material with the chassis.
        std::span<const uint64_t> dirt_receivers;
        std::span<const math::Vector4> dirt_entries;
        math::Vector4 wash_film; // this frame only, foam, water, car-local Z of the gantry, wash stage
    };

    // what the glass of the camera lens feels this step (car_lens.h), the drops on it live on the gpu (lens_drops.hlsl)
    // the layout of FrameBufferData::lens_rain, lens_air, lens_force and lens_spawn
    struct LensWater
    {
        math::Vector4 rain  = math::Vector4::Zero; // x = 0 off, 1 running, 2 wipe first, y = circle of confusion, z = half height in metres, w = aspect
        math::Vector4 air   = math::Vector4::Zero; // xyz = air over the glass, w = seconds this step
        math::Vector4 force = math::Vector4::Zero; // xyz = gravity minus acceleration, w = evaporation clock
        math::Vector4 spawn = math::Vector4::Zero; // x = rain impacts, y = mist impacts, z = rain mean diameter, w = dryness
    };
}
