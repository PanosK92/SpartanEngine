// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once

namespace spartan::ambient_wildlife
{
    struct Impact
    {
        enum class Phase { Stumble, Tumble, Rise };
        Phase phase = Phase::Stumble;
        float time = 0;
        wildlife::RagdollRig rig;
        Vector3 start_center, feet;
        Quaternion start_rotation, upright;
        Vector3 away;
        struct Limb { std::string name; Quaternion rotation; Vector3 scale; };
        std::vector<Limb> limbs;
    };

    // Test the last frame's swept chassis against a standing animal. The box
    // extends from the shoulders down to the hooves, including low bumpers.
    struct CarContact
    {
        bool occupied = false;
        float speed = 0;
        Vector3 direction = Vector3::Zero;
        Vector3 point = Vector3::Zero;
    };

    inline CarContact CheckCars(const BoundingBox& torso, const Vector3& feet, const Quaternion& facing, float dt)
    {
        using namespace physx;
        CarContact result;
        Vector3 half = torso.GetExtents();
        half.y = torso.GetMax().y * .5f;
        const Vector3 center = feet + facing*Vector3(0, half.y, torso.GetCenter().z);
        const PxBoxGeometry animal(half.x, half.y, half.z);
        const PxTransform pose(PxVec3(0), PxQuat(facing.x, facing.y, facing.z, facing.w));
        for (const auto& car : cars)
        {
            const Vector3 delta = car.center - center;
            const Vector3 travel = car.velocity * std::min(dt, .1f);
            const float reach = half.z + car.extents.z + car.extents.x + 2.0f + travel.Length();
            if (delta.LengthSquared() > reach*reach) continue;

            const auto q = Quaternion::FromLookRotation(car.forward, car.up);
            const PxBoxGeometry chassis(car.extents.x + car.radius, car.extents.y, car.extents.z + car.radius);
            PxTransform car_pose(PxVec3(delta.x,delta.y,delta.z), PxQuat(q.x,q.y,q.z,q.w));
            if (PxGeometryQuery::overlap(chassis, car_pose, animal, pose)) result.occupied = true;
            const float speed = car.velocity.Length();
            if (dt <= 0 || speed <= std::max(.55f,result.speed) || (delta-travel).Dot(car.velocity) >= 0) continue;

            const Vector3 direction = car.velocity / speed;
            car_pose.p -= PxVec3(travel.x, travel.y, travel.z);
            PxGeomSweepHit hit;
            if (!PxGeometryQuery::sweep(PxVec3(direction.x,direction.y,direction.z), travel.Length(),
                                        chassis, car_pose, animal, pose, hit)) continue;
            result.speed = speed;
            result.direction = direction;
            result.point = hit.distance > 0 ? center + Vector3(hit.position.x,hit.position.y,hit.position.z)
                                            : center - direction*half.x;
        }
        return result;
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
        if (!animal.impact)
        {
            if (animal.age < 1 || body->GetScaleLocal().x < .99f) return false;
            const auto hit = CheckCars(torso, animal.position, body->GetRotation(), dt);
            const bool new_hit = !animal.touching_car && hit.speed > 0;
            animal.touching_car = hit.occupied;
            if (!new_hit) return false;

            animal.impact = std::make_unique<Impact>();
            Impact& reaction = *animal.impact;
            reaction.feet = animal.position;
            reaction.upright = body->GetRotation();
            reaction.away = hit.direction;
            // A slow nudge only unbalances the animal. Cap the transfer at
            // road speeds so it stays near the ground and can get back up.
            if (hit.speed >= 4.0f)
            {
                Vector3 velocity = hit.direction * std::min(hit.speed*.46f, 8.0f);
                velocity.y = std::clamp(hit.speed*.15f, 1.2f, 3.2f);
                if (reaction.rig.Start(body, velocity, hit.point)) reaction.phase = Impact::Phase::Tumble;
            }
            body->AddTag("wildlife_hit");
        }

        Impact& reaction = *animal.impact;
        reaction.time += dt;
        if (reaction.phase == Impact::Phase::Tumble)
        {
            reaction.rig.Sync(body);
            if (reaction.time < 2.5f || (reaction.time < 4 && !reaction.rig.Settled())) return true;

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
                if (CheckCars(torso, landing, rotation, 0).occupied) return false;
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
            reaction.phase = Impact::Phase::Rise;
            for (Entity* part : body->GetChildren())
                reaction.limbs.push_back({part->GetObjectName(), part->GetRotationLocal(), part->GetScaleLocal()});
        }

        if (reaction.phase == Impact::Phase::Stumble)
        {
            const float t = std::min(reaction.time/.45f, 1.0f);
            const float dip = sinf(t*pi);
            const Vector3 lean = reaction.upright.Inverse()*reaction.away;
            body->SetPositionAndRotation(reaction.feet - Vector3::Up*(dip*torso.GetExtents().y*.15f),
                reaction.upright * Quaternion::FromEulerAngles(lean.z*12*dip,0,-lean.x*12*dip));
            if (t < 1) return true;
        }
        else
        {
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
        }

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
