// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once

namespace spartan::ambient_wildlife
{
    struct Impact
    {
        bool rising = false;
        float time = 0;
        wildlife::RagdollRig rig;
        Vector3 start_center, feet;
        Quaternion start_rotation, upright;
        Vector3 away;
        struct Limb { std::string name; Quaternion rotation; Vector3 scale; };
        std::vector<Limb> limbs;
    };

    // A standing grazer occupies the space from just above the hooves to
    // the back, so even a low bumper reaches the dynamic hit body.
    struct StandingBox
    {
        Vector3 center, half;

        explicit StandingBox(const BoundingBox& torso)
        {
            half = torso.GetExtents();
            half.y = (torso.GetMax().y - .08f) * .5f;
            center = Vector3(0, half.y + .08f, torso.GetCenter().z);
        }
    };

    inline void SyncHitBody(Animal& animal, Entity* body)
    {
        using namespace physx;
        auto* render = body->GetComponent<Render>();
        if (!render || body->GetScaleLocal().x < .99f)
        {
            animal.hit_body.reset();
            return;
        }

        const auto& torso = render->GetBoundingBoxMesh();
        const StandingBox box(torso);
        const Quaternion rotation = body->GetRotation();
        const Vector3 center = body->GetPosition() + rotation * box.center;
        std::lock_guard lock(PhysicsWorld::GetMutex());
        if (animal.hit_body)
        {
            ragdoll::PoseHitBody(*animal.hit_body, center, rotation);
            return;
        }

        auto* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
        if (!physics) return;
        auto* material = physics->createMaterial(.55f, .45f, .05f);
        if (!material) return;
        const PxBoxGeometry shape(box.half.x, box.half.y, box.half.z);
        animal.hit_body = ragdoll::CreateHitBody(body, center, rotation, shape, *material, wildlife::GrazerMass(torso.GetExtents()));
        material->release();
    }

    // Only use the chassis bounds to find space to get up. Hits come from
    // actual solver contacts with the chassis or the wheels.
    inline bool Occupied(const BoundingBox& torso, const Vector3& feet, const Quaternion& facing)
    {
        using namespace physx;
        const StandingBox box(torso);
        const Vector3 center = feet + facing * box.center;
        const PxBoxGeometry animal(box.half.x, box.half.y, box.half.z);
        const PxTransform pose(PxVec3(0), PxQuat(facing.x, facing.y, facing.z, facing.w));
        for (const auto& car : cars)
        {
            const Vector3 delta = car.center - center;
            const auto q = Quaternion::FromLookRotation(car.forward, car.up);
            const PxBoxGeometry chassis(car.extents.x + car.radius, car.extents.y, car.extents.z + car.radius);
            const PxTransform car_pose(PxVec3(delta.x,delta.y,delta.z), PxQuat(q.x,q.y,q.z,q.w));
            if (PxGeometryQuery::overlap(chassis, car_pose, animal, pose)) return true;
        }
        return false;
    }

    inline bool ProcessHits(Animal& animal, Entity* body)
    {
        if (!animal.hit_body) return false;
        for (const auto& contact : PhysicsWorld::GetFrameContacts())
        {
            Entity* other = contact.entity_a == body ? contact.entity_b : contact.entity_b == body ? contact.entity_a : nullptr;
            if (!other) continue;
            // Wheel bodies carry the same entity as their chassis.
            const auto vehicles = Car::GetAll();
            if (std::none_of(vehicles.begin(), vehicles.end(), [other](Car* car) { return car && car->GetRootEntity() == other; }))
                continue;

            Vector3 launch;
            if (!ragdoll::ResolveHit(contact, body, other, animal.hit_body, launch)) continue;
            auto reaction = std::make_unique<Impact>();
            if (!reaction->rig.Start(body, launch, contact.position)) return false;
            animal.hit_body.reset();
            reaction->away = launch.Normalized();
            animal.impact = std::move(reaction);
            body->AddTag("wildlife_hit");
            return true;
        }
        return false;
    }

    inline void EndImpact(Animal& animal, Entity* body)
    {
        animal.impact.reset();
        body->RemoveTag("wildlife_hit");
        for (Entity* part : body->GetChildren())
        {
            part->SetScaleLocal(Vector3::One);
            part->SetRotationLocal(Quaternion::Identity);
        }
        animal.grazing = animal.gait = 0;
    }

    inline float Ease(float t)
    {
        t = std::clamp(t, 0.0f, 1.0f);
        return t*t*(3-2*t);
    }

    inline bool TickImpact(Animal& animal, Entity* body, Terrain* terrain, float dt)
    {
        Render* render = body->GetComponent<Render>();
        if (!render)
        {
            if (animal.impact) EndImpact(animal, body);
            return false;
        }
        const auto& torso = render->GetBoundingBoxMesh();
        if (!animal.impact && !ProcessHits(animal, body)) return false;

        Impact& reaction = *animal.impact;
        reaction.time += dt;
        if (!reaction.rising)
        {
            reaction.rig.Sync(body);
            if (reaction.time < 2.5f || !reaction.rig.Settled(reaction.time >= 4)) return true;

            // The root is at hoof height when standing. Recover around the
            // chest instead, since the root can be above or beside it now.
            reaction.start_center = body->GetMatrix() * torso.GetCenter();
            reaction.start_rotation = body->GetRotation();
            Vector3 heading = body->GetForward();
            heading.y = 0;
            heading = heading.LengthSquared() > .1f ? heading.Normalized() : animal.heading;
            // Find room to stand beside a stopped car. Only move back towards
            // the original position if the fall ended off walkable ground.
            auto can_stand = [&](Vector3 landing)
            {
                if (!Ground(terrain, landing, animal.NeedsFlatGround())) return false;
                Vector3 up = Vector3::Up;
                terrain->SampleNormal(landing.x, landing.z, up);
                const auto rotation = Quaternion::FromLookRotation(heading - up*up.Dot(heading), up);
                if (Occupied(torso, landing, rotation)) return false;
                reaction.feet = landing;
                reaction.upright = rotation;
                return true;
            };
            if (!can_stand(reaction.start_center))
            {
                const Vector3 side(reaction.away.z, 0, -reaction.away.x);
                bool clear = false;
                for (float distance : {1.0f, 2.0f, 3.0f})
                {
                    clear = can_stand(reaction.start_center + side*distance) || can_stand(reaction.start_center - side*distance);
                    if (clear) break;
                }
                for (int i = 1; !clear && i <= 12; ++i)
                    clear = can_stand(Vector3::Lerp(reaction.start_center, animal.position, i/12.0f));
                if (!clear) return true;
            }

            reaction.rig.Clear();
            reaction.time = 0;
            reaction.rising = true;
            for (Entity* part : body->GetChildren())
                reaction.limbs.push_back({part->GetObjectName(), part->GetRotationLocal(), part->GetScaleLocal()});
        }

        // Roll upright with the legs tucked, then plant the forelegs and
        // push up. Each leg in a fauna mesh is a single rigid piece.
        const float t = std::min(reaction.time/1.15f, 1.0f);
        const float roll = Ease(t/.65f);
        const float rise = Ease((t-.32f)/.68f);
        const Quaternion rotation = Quaternion::Lerp(reaction.start_rotation, reaction.upright, roll);
        const Vector3 center = Vector3::Lerp(reaction.start_center, reaction.feet + reaction.upright*torso.GetCenter(), rise);
        body->SetPositionAndRotation(center - rotation*torso.GetCenter(), rotation);
        for (const auto& limb : reaction.limbs)
        {
            Entity* part = body->GetChildByName(limb.name);
            if (!part) continue;
            const bool front = limb.name.starts_with("front_");
            const bool hind = limb.name.starts_with("hind_");
            const float extend = Ease((t - (front ? .34f : .48f)) / (front ? .54f : .52f));
            const float fold = (front ? -57.0f : hind ? 57.0f : 0) * (1-extend);
            part->SetRotationLocal(Quaternion::Lerp(limb.rotation, Quaternion::FromEulerAngles(fold,0,0), roll));
            part->SetScaleLocal(Vector3::Lerp(limb.scale, Vector3::One, roll));
        }
        if (t < 1) return true;

        animal.position = reaction.feet;
        animal.heading = reaction.upright * Vector3::Forward;
        animal.heading.y = 0;
        animal.heading.Normalize();
        animal.steering = {atan2f(animal.heading.z,animal.heading.x), atan2f(reaction.away.z,reaction.away.x), 0, false};
        BeginActivity(animal, Activity::Flee, 3);
        animal.decision = .8f;
        EndImpact(animal, body);
        return true;
    }
}
