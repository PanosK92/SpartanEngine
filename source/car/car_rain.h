/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "../rendering/materials/surface_water.h"
#include "water_drops.h"

namespace spartan
{
    class Car;
    class Entity;

    // Bake six orthographic height maps of the occupied car once per body.
    // Rain, transported sediment and paint wear share the same maps on the GPU.
    class CarRain
    {
    public:
        using Conditions = water_drops::Conditions;

        static void PrepareAtlas(const Car* car);
        static void Tick(const Car* car, const Conditions& conditions, float delta_time);
        static void FillSurfaceWater(SurfaceWater& water);
        static void Dry(); // evaporate the water without replacing the atlas shared with the paint
        static void Clear();
        static bool IsActive();

        static uint32_t GetVersion(); // changes only when the geometry is rebaked
        static Entity* GetBakedRoot();
        static uint64_t GetBakedBodyId();
    };
}
