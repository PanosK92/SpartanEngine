/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <physx/PxPhysicsAPI.h>

namespace car
{
    // The hulls and rim guards are rigid, so a bumper that touches a kerb used to stop the car dead.
    // Real bumpers flex and ride over. Obstacles the wheels could climb push the car up at a limited
    // force instead of back, anything taller stays solid. The simulation refreshes this every step and
    // the shapes point at it through userData.
    struct contact_give
    {
        // normal.dot(point) - offset is the height above the plane
        struct ground_plane
        {
            physx::PxVec3 normal = physx::PxVec3(0.0f, 1.0f, 0.0f);
            float offset         = 0.0f;
        };
        ground_plane body;      // through the bottom of the tires, the car carries it along
        ground_plane axle[2];   // the ground under the front and the rear tires, a hill starts there first
        physx::PxVec3 forward   = physx::PxVec3(0.0f, 0.0f, 1.0f);
        float step_height       = 0.0f; // tallest obstacle that is ridden over, metres
        float dt                = 0.0f;
        float lift_force        = 0.0f; // N, shared by the contacts of a pair
        float soil_depth        = 0.0f; // metres the ground gave way, its collision surface stays where it was
        bool active             = false;
    };

    namespace contact_give_tuning
    {
        constexpr float step_radius_ratio = 0.85f; // of the wheel radius
        constexpr float step_height_min   = 0.20f;
        constexpr float step_height_max   = 0.38f;
        constexpr float nose_rise         = 0.18f; // metres the underside may rise to clear an edge
        constexpr float look_back         = 0.30f; // metres, the height probe starts inside the car
        constexpr float look_ahead        = 0.25f; // metres past the contact
        constexpr float top_offset        = 0.03f; // metres past the contact where the top surface is read
        constexpr float climbable         = 0.5f;  // a face up to 60 degrees is a slope, not a wall
        constexpr float level             = 0.97f; // contacts that push straight up need no test
        constexpr float supporting        = 0.7f;  // a slope this flat still carries the car
        constexpr float lift_speed        = 1.5f;  // m/s, how fast the nose rises over an obstacle
        constexpr float lift_g            = 4.0f;  // lift force limit in car weights
        constexpr float recovery_speed    = 2.0f;  // m/s, stops a deep overlap from launching the car
        constexpr float scrape_friction   = 0.2f;  // bumper and floor sliding over an edge
    }

    // true when nothing of the obstacle stands at step height above the plane, just behind the touched edge
    // top is then the normal of the surface the car has to end up on
    inline bool can_ride_over(const contact_give::ground_plane& plane, float step_height, const physx::PxVec3& point, const physx::PxVec3& push, const physx::PxGeometry& obstacle, const physx::PxTransform& obstacle_pose, physx::PxVec3& top)
    {
        using namespace physx;
        namespace tuning = contact_give_tuning;

        const float height = plane.normal.dot(point) - plane.offset;
        PxVec3 ahead       = plane.normal * push.dot(plane.normal) - push;
        if (height >= step_height || ahead.normalize() < 1e-3f)
        {
            return false;
        }
        const PxVec3 origin = point + plane.normal * (step_height - height) - ahead * tuning::look_back;
        PxGeomRaycastHit hit;
        const PxU32 hits = PxGeometryQuery::raycast(origin, ahead, obstacle, obstacle_pose, tuning::look_back + tuning::look_ahead, PxHitFlag::eNORMAL, 1, &hit);
        if (hits != 0 && hit.normal.dot(plane.normal) <= tuning::climbable)
        {
            return false;
        }

        top = plane.normal;
        const PxVec3 above = point + plane.normal * (step_height - height) + ahead * tuning::top_offset;
        if (PxGeometryQuery::raycast(above, -plane.normal, obstacle, obstacle_pose, step_height + tuning::look_back, PxHitFlag::eNORMAL, 1, &hit) != 0 && hit.normal.dot(plane.normal) > tuning::climbable)
        {
            top = hit.normal;
        }
        return true;
    }

    inline void soften_vehicle_contacts(physx::PxContactModifyPair& pair, bool ccd)
    {
        using namespace physx;
        namespace tuning = contact_give_tuning;

        int car_index = -1;
        for (int i = 0; i < 2; i++)
        {
            if (pair.shape[i]->userData && pair.shape[i]->getSimulationFilterData().word2 == 2 && pair.actor[1 - i]->is<PxRigidStatic>())
            {
                car_index = i;
            }
        }
        if (car_index < 0)
        {
            return;
        }

        const contact_give& give = *static_cast<const contact_give*>(pair.shape[car_index]->userData);
        if (!give.active || give.dt <= 0.0f)
        {
            return;
        }

        const PxGeometry& obstacle       = pair.shape[1 - car_index]->getGeometry();
        const PxTransform& obstacle_pose = pair.transform[1 - car_index];
        const float side                 = car_index == 0 ? 1.0f : -1.0f; // contact normals push actor 0
        const PxU32 count                = pair.contacts.size();
        const bool soil                  = give.soil_depth > 0.0f && obstacle.getType() == PxGeometryType::eHEIGHTFIELD;
        for (PxU32 i = 0; i < count; i++)
        {
            // a rim follows its tire down into the rut
            if (soil)
            {
                const float above = pair.contacts.getSeparation(i) + give.soil_depth;
                if (above > 0.0f)
                {
                    pair.contacts.ignore(i);
                    continue;
                }
                pair.contacts.setSeparation(i, above);
            }

            const PxVec3 push   = pair.contacts.getNormal(i) * side;
            const float push_up = push.dot(give.body.normal);
            if (push_up < -tuning::supporting) // the car is on its roof or under something
            {
                continue;
            }

            // the edge of a kerb pushes back like a steep ramp, the surface on top of it tells the two apart
            const float separation = pair.contacts.getSeparation(i);
            PxVec3 top             = push;
            bool low               = false;
            if (push_up <= tuning::level)
            {
                const PxVec3 point                     = pair.contacts.getPoint(i);
                const contact_give::ground_plane& axle = give.axle[push.dot(give.forward) < 0.0f ? 0 : 1];
                low = can_ride_over(give.body, give.step_height, point, push, obstacle, obstacle_pose, top) ||
                      can_ride_over(axle, give.step_height, point, push, obstacle, obstacle_pose, top);
            }

            // a floor, a slope or a crest, only take the bite and the kick out of it
            if (low ? top.dot(push) > tuning::level : push_up > tuning::supporting)
            {
                pair.contacts.setSeparation(i, PxMax(separation, -tuning::recovery_speed * give.dt));
                pair.contacts.setStaticFriction(i, PxMin(pair.contacts.getStaticFriction(i), tuning::scrape_friction));
                pair.contacts.setDynamicFriction(i, PxMin(pair.contacts.getDynamicFriction(i), tuning::scrape_friction));
                continue;
            }

            if (!low)
            {
                pair.contacts.setSeparation(i, PxMax(separation, -tuning::recovery_speed * give.dt));
                continue;
            }

            // the swept pass would stop the car at first touch, the next regular step lifts it instead
            if (ccd)
            {
                pair.contacts.ignore(i);
                continue;
            }
            if (separation > 0.0f)
            {
                pair.contacts.ignore(i);
                continue;
            }

            pair.contacts.setNormal(i, top * side);
            pair.contacts.setSeparation(i, -tuning::lift_speed * give.dt);
            pair.contacts.setStaticFriction(i, tuning::scrape_friction);
            pair.contacts.setDynamicFriction(i, tuning::scrape_friction);
            pair.contacts.setMaxImpulse(i, give.lift_force * give.dt / static_cast<float>(count));
        }
    }

    // stateless, physx calls it from several workers at once
    class contact_give_callback final : public physx::PxContactModifyCallback, public physx::PxCCDContactModifyCallback
    {
    public:
        void onContactModify(physx::PxContactModifyPair* const pairs, physx::PxU32 count) override
        {
            for (physx::PxU32 i = 0; i < count; i++)
            {
                soften_vehicle_contacts(pairs[i], false);
            }
        }

        void onCCDContactModify(physx::PxContactModifyPair* const pairs, physx::PxU32 count) override
        {
            for (physx::PxU32 i = 0; i < count; i++)
            {
                soften_vehicle_contacts(pairs[i], true);
            }
        }
    };
}
