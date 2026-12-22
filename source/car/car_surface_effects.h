/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "../math/vector3.h"
#include <cstdint>
#include <memory>
namespace car { struct wheel; }
namespace spartan
{
    class Entity;
    class ParticleSystem;
    // The GPU plume and the dirt tracers share each wheel's launch conditions.
    class CarSurfaceEffects
    {
    public:
        struct Plume
        {
            math::Vector3 tint;
            float loose = 0.0f;
            float moisture = 0.0f;
        };
        Plume GetWheelPlume(uint32_t index) const;
        CarSurfaceEffects();
        ~CarSurfaceEffects();
        void Tick(Entity* vehicle, float delta_time, bool playing);
        static float SprayDepth(const car::wheel& wheel);
        static ParticleSystem* CreateMist(Entity* vehicle, uint64_t& id);
    private:
        friend struct CarReplayState;
        struct State;
        std::unique_ptr<State> m_state;
    };
}
