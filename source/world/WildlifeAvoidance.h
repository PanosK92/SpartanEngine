// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once

namespace spartan::ambient_wildlife
{
    inline bool EvadeCars(Animal& animal, Terrain* terrain, float dt, float& out_speed)
    {
        if (dt <= 0 || cars.empty()) return false;

        // Allow time to clear the lane even for slow species. At higher road
        // speeds the same reaction time starts the escape farther up the road.
        float arrival = animal.Small() ? 2.4f : 1.3f;
        const Vector3 motion = animal.heading * GroundPace(animal);
        const float reach = animal.species == Snake ? .95f : animal.species == Marten ? .75f :
            animal.species == Dog ? .55f : animal.Small() ? .2f : .4f;
        Vector3 escape;
        float clearance = 0, opposite = 0, car_speed = 0;
        for (const auto& car : cars)
        {
            const Vector3 velocity(car.velocity.x, 0, car.velocity.z);
            const float speed = velocity.Length();
            if (speed < .05f) continue;

            // Project the rounded chassis onto its direction of travel. The
            // bumper that arrives first may be the rear or even a sliding side.
            const Vector3 travel = velocity / speed;
            const Vector3 side(travel.z, 0, -travel.x);
            const auto extent = [&](const Vector3& axis)
            {
                return car.radius + fabsf(axis.Dot(car.right))*car.extents.x +
                    fabsf(axis.Dot(car.forward))*car.extents.z + fabsf(axis.Dot(car.up))*car.extents.y;
            };
            const Vector3 offset = animal.position - car.center;
            const float ahead = offset.Dot(travel);
            const float length = extent(travel) + reach;
            // Even an animal already running ahead should leave the lane.
            const float closing = speed - std::min(0.0f, motion.Dot(travel));
            if (ahead < -length || ahead > length + closing*arrival) continue;
            const float time = std::max(0.0f, ahead - length) / closing;
            if (fabsf(offset.y - car.velocity.y*time) > car.extents.y + 1.0f) continue;

            const float width = extent(side) + reach + .25f;
            const float lateral = offset.Dot(side);
            const float crossing = lateral + motion.Dot(side)*time;
            if ((lateral >= width && crossing >= width) || (lateral <= -width && crossing <= -width)) continue;

            // Prefer the nearer edge. At the centre line keep the side we
            // already chose, even if steering moves the path slightly.
            const bool committed = animal.activity == Activity::Flee && fabsf(lateral) < .15f;
            const float sign = (committed ? animal.heading.Dot(side) : lateral) < 0 ? -1.0f : 1.0f;
            escape = side * sign;
            clearance = std::max(.2f, width - lateral*sign);
            opposite = width + lateral*sign;
            arrival = time;
            car_speed = speed;
        }
        if (clearance <= 0) return false;

        const bool continuing = animal.activity == Activity::Flee && animal.heading.Dot(escape) > .98f;
        BeginActivity(animal, Activity::Flee, 1.2f);
        animal.decision = .4f; // keep running sideways briefly once clear
        const float sprint = GroundPace(animal) * (1 + std::min(.6f, car_speed / 80));
        Vector3 next;
        // Probe once on a new heading. If a wall blocks the nearer verge,
        // use the opposite side while the car is still approaching.
        if (!continuing && !GroundPath(animal, terrain, escape, clearance, next) &&
            arrival > 0 && GroundPath(animal, terrain, -escape, opposite, next))
        {
            escape = -escape;
            clearance = opposite;
        }

        // A tight turn or a newly visible animal can leave less than a
        // normal stride before contact. Spend that burst only on the
        // remaining sideways distance, allowing for the last frame's pose.
        const float remaining = std::max(dt, arrival - 2*dt - .04f);
        const float step = std::min(clearance, std::max(sprint, clearance/remaining)*dt);
        if (!GroundPath(animal, terrain, escape, step, next))
        {
            // A trapped animal has nowhere to step. Reuse the normal habitat
            // respawn if contact is imminent rather than pass through a wall.
            if (arrival <= 2*dt + .04f)
            {
                animal.placed = false;
                animal.retry = 1;
            }
            out_speed = 0;
            return true;
        }
        const float yaw = atan2f(escape.z, escape.x);
        animal.steering = {yaw, yaw, 0, false};
        animal.heading = escape;
        animal.position = next;
        out_speed = step/dt;
        if (animal.species == Frog || animal.species == Hare)
        {
            const float period = animal.species == Frog ? .28f : .24f;
            const float phase = fmodf(animal.clock, period) / period;
            animal.hop = 4*phase*(1-phase);
        }
        return true;
    }
}
