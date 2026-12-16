/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "../rendering/SurfaceWater.h"

namespace spartan
{
    class Entity;

    // Gameplay submits contacts and material samples. The GPU owns the dirt, wear
    // and sediment carried by drops on the same six faces as the car's rain.
    class CarDirt
    {
    public:
        struct Deposit
        {
            math::Vector3 color = math::Vector3(0.2f, 0.14f, 0.085f);
            float moisture      = 0.0f;
            float coarseness    = 0.0f;
        };

        // World-space inputs. Spray velocity is relative to the vehicle.
        static void Spray(Entity* root, const math::Vector3& origin, const math::Vector3& normal, float width, const math::Vector3& velocity, const Deposit& deposit, float count);
        static void Dust(Entity* root, const math::Vector3& contact, const math::Vector3& velocity, const Deposit& deposit, float grains);
        static void Scrape(Entity* root, const math::Vector3& position, const math::Vector3& normal, const math::Vector3& slide, float severity, float length);

        static void FillSurfaceWater(SurfaceWater& water);
        static void Clear();   // clean and repair
        static void Wash();    // preserve scratches
        static void Release();
        static bool IsActive();

        // HUD, scripting and diagnostics use area estimates from the same events.
        // The actual coverage and cut depth stay on the GPU.
        static float GetCoverage();
        static float GetDamage(float depth);
    };
}
