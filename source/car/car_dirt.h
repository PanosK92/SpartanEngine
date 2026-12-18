/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "../rendering/materials/surface_water.h"
#include <functional>

namespace spartan
{
    class Entity;

    // Wheel impacts follow individual mesh instances. The exterior rain atlas
    // handles runoff, the sediment it carries and paint damage.
    class CarDirt
    {
    public:
        struct Deposit
        {
            math::Vector3 color = math::Vector3(0.2f, 0.14f, 0.085f);
            float moisture      = 0.0f;
            float coarseness    = 0.0f;
            bool grass          = false;
            bool rinse          = false;
        };

        // First intersection in world space. Velocity is relative to the vehicle.
        static void Impact(uint64_t entity_id, const math::Vector3& position, const math::Vector3& normal, float radius, float amount,
            const Deposit& deposit, const math::Vector3& velocity = math::Vector3::Zero);
        static void Rain(float dt, const std::function<bool(const math::Vector3&, const math::Vector3&)>& blocked);
        static void Scrape(Entity* root, const math::Vector3& position, const math::Vector3& normal, const math::Vector3& slide, float severity, float length);

        static void FillSurfaceWater(SurfaceWater& water);
        static void Clear();   // clean and repair
        static void Wash();    // preserve scratches
        static void Release();
        static bool IsActive();

        // HUD, scripting and diagnostics use area estimates from the same events.
        static float GetCoverage();
        static float GetDamage(float depth);
    };
}
