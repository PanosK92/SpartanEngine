// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "../entity.h"
#include "../components/render.h"
#include "../components/ragdoll.h"
#include "../../physics/physics_world.h"
#include <array>
#include <mutex>

#ifndef PX_PHYSX_STATIC_LIB
#define PX_PHYSX_STATIC_LIB
#endif
#include <physx/PxPhysicsAPI.h>

namespace spartan::wildlife
{
    // Use the same total mass before and after the change to the jointed rig.
    inline float GrazerMass(const math::Vector3& half)
    {
        return 3200.0f * half.x * half.y * half.z;
    }

    // The grazers share a rigid torso and five articulated meshes. The tail
    // stays attached to the torso.
    class RagdollRig
    {
    public:
        RagdollRig() = default;
        RagdollRig(const RagdollRig&) = delete;
        RagdollRig& operator=(const RagdollRig&) = delete;
        ~RagdollRig() { Clear(); }

        bool Start(Entity* body, const math::Vector3& velocity, const math::Vector3& hit_point)
        {
            using namespace physx;
            Clear();
            if (!body || !velocity.IsFinite() || !hit_point.IsFinite()) return false;

            std::lock_guard lock(PhysicsWorld::GetMutex());
            auto* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
            auto* scene = static_cast<PxScene*>(PhysicsWorld::GetScene());
            if (!physics || !scene) return false;

            // Suppress collisions within this animal. The simple, overlapping
            // shapes can then follow the authored shoulder and hip pivots.
            m_aggregate = physics->createAggregate(part_count, part_count, PxGetAggregateFilterHint(PxAggregateType::eGENERIC, false));
            if (!m_aggregate) return false;
            PxMaterial* material = physics->createMaterial(0.55f, 0.45f, 0.05f);
            const bool built = material && Build(*physics, *material, body);
            if (material) material->release();
            if (!built || !scene->addAggregate(*m_aggregate))
            {
                Clear();
                return false;
            }
            for (auto* actor : m_actors)
                ragdoll::LaunchBone(*actor, velocity, hit_point, false);
            m_body_id = body->GetObjectId();
            PhysicsWorld::SetCollisionInterest(this, body->GetPosition(), 4.0f);
            return true;
        }

        void Sync(Entity* body)
        {
            if (!body || body->GetObjectId() != m_body_id) return;
            std::lock_guard lock(PhysicsWorld::GetMutex());
            if (!m_aggregate || !PhysicsWorld::GetPhysics()) return;

            const auto root = m_actors[0]->getGlobalPose();
            if (!root.isValid()) return;
            const auto position = PhysicsWorld::ToWorldPosition({root.p.x, root.p.y, root.p.z});
            PhysicsWorld::SetCollisionInterest(this, position, 4.0f);
            body->SetPositionAndRotation(position, {root.q.x, root.q.y, root.q.z, root.q.w});
            // Keep each pivot exactly on the body, even if the constraint
            // solver left a small positional error during a bounce.
            for (uint32_t i = 1; i < part_count; ++i)
            {
                if (Entity* part = body->GetChildByName(part_names[i]))
                {
                    const auto rotation = root.q.getConjugate() * m_actors[i]->getGlobalPose().q;
                    part->SetRotationLocal({rotation.x, rotation.y, rotation.z, rotation.w});
                }
            }
        }

        bool Settled(bool allow_drift) const
        {
            std::lock_guard lock(PhysicsWorld::GetMutex());
            if (!m_aggregate || !PhysicsWorld::GetPhysics()) return true;
            // Allow residual limb motion after a few seconds, but keep
            // simulating a body still being carried or rolling at speed.
            if (allow_drift)
                return m_actors[0]->getLinearVelocity().magnitudeSquared() < 1.0f &&
                       m_actors[0]->getAngularVelocity().magnitudeSquared() < 2.0f;
            for (auto* actor : m_actors)
            {
                if (actor->getLinearVelocity().magnitudeSquared() > 0.2f * 0.2f ||
                    actor->getAngularVelocity().magnitudeSquared() > 0.8f * 0.8f)
                    return false;
            }
            return true;
        }

        void Clear()
        {
            if (!m_aggregate) return;
            std::lock_guard lock(PhysicsWorld::GetMutex());
            if (PhysicsWorld::GetPhysics())
            {
                PhysicsWorld::RemoveCollisionInterest(this);
                for (auto* joint : m_joints) if (joint) joint->release();
                for (auto* actor : m_actors) if (actor) actor->release();
                m_aggregate->release();
            }
            m_joints = {};
            m_actors = {};
            m_aggregate = nullptr;
            m_body_id = 0;
        }

    private:
        static constexpr const char* part_names[] = {"body", "head", "front_l", "front_r", "hind_l", "hind_r"};
        static constexpr uint32_t part_count = std::size(part_names);
        std::array<physx::PxRigidDynamic*, part_count> m_actors = {};
        std::array<physx::PxD6Joint*, part_count - 1> m_joints = {};
        physx::PxAggregate* m_aggregate = nullptr;
        uint64_t m_body_id = 0;

        static physx::PxVec3 ToPx(const math::Vector3& v) { return {v.x, v.y, v.z}; }

        bool Build(physx::PxPhysics& physics, physx::PxMaterial& material, Entity* body)
        {
            using namespace physx;
            Render* torso = body->GetComponent<Render>();
            if (!torso) return false;
            const auto& box = torso->GetBoundingBoxMesh();
            const auto scale = body->GetScale();
            const auto half = box.GetExtents() * scale;
            if (!half.IsFinite() || half.x < 0.05f || half.y < 0.05f || half.z < 0.1f) return false;

            const auto q = body->GetRotation();
            const PxTransform root(ToPx(PhysicsWorld::ToPhysicsPosition(body->GetPosition())), PxQuat(q.x, q.y, q.z, q.w));
            if (!root.isValid()) return false;
            const PxVec3 center = ToPx(box.GetCenter() * scale);
            const float mass = GrazerMass(half);

            for (uint32_t i = 0; i < part_count; ++i)
            {
                const bool head = i == 1;
                PxTransform pose = root;
                PxVec3 pivot(0.0f);
                PxVec3 offset = center;
                PxVec3 axis(0, 0, 1);
                float radius = (half.x + half.y) * 0.5f;
                float length = 2.0f * half.z;
                if (i != 0)
                {
                    Entity* part = body->GetChildByName(part_names[i]);
                    Render* render = part ? part->GetComponent<Render>() : nullptr;
                    if (!render) return false;
                    const auto& bounds = render->GetBoundingBoxMesh();
                    const auto part_scale = part->GetScale();
                    const auto rotation = part->GetRotationLocal();
                    pivot = ToPx(part->GetPositionLocal() * scale);
                    pose = root * PxTransform(pivot, PxQuat(rotation.x, rotation.y, rotation.z, rotation.w));
                    // Neck to muzzle, or shoulder to hoof. The negative Y
                    // extent excludes the upper leg's overlap with the belly.
                    const PxVec3 end = head
                        ? PxVec3(0, bounds.GetCenter().y * part_scale.y, bounds.GetMax().z * part_scale.z)
                        : PxVec3(0, bounds.GetMin().y * part_scale.y, 0);
                    length = end.magnitude();
                    if (!pose.isValid() || !end.isFinite() || length < 0.1f) return false;
                    axis = end / length;
                    offset = end * 0.5f;
                    radius = head ? half.x * 0.65f : length * 0.09f;
                }

                auto* actor = m_actors[i] = physics.createRigidDynamic(pose);
                if (!actor) return false;
                const PxCapsuleGeometry capsule(radius, PxMax(0.01f, length * 0.5f - radius));
                PxShape* shape = physics.createShape(capsule, material, true, PxShapeFlag::eSIMULATION_SHAPE);
                if (!shape) return false;
                shape->setLocalPose(PxTransform(offset, PxShortestRotation(PxVec3(1, 0, 0), axis)));
                const bool attached = actor->attachShape(*shape);
                shape->release();
                const float fraction = i == 0 ? 0.70f : head ? 0.10f : 0.05f;
                if (!attached || !PxRigidBodyExt::setMassAndUpdateInertia(*actor, mass * fraction)) return false;
                ragdoll::ConfigureBone(*actor, body, 0.35f, 25.0f);
                if (!m_aggregate->addActor(*actor)) return false;

                if (i == 0) continue;
                auto* joint = m_joints[i - 1] = PxD6JointCreate(physics, m_actors[0], PxTransform(pivot), actor, PxTransform(PxIdentity));
                if (!joint) return false;
                // The model's X axis runs across the animal. Allow a broad
                // fore/aft swing, including the head's grazing pose, but
                // restrict twisting and splaying sideways.
                joint->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLIMITED);
                joint->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLIMITED);
                joint->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLIMITED);
                joint->setTwistLimit(head ? PxJointAngularLimitPair(-0.65f, 1.7f) : PxJointAngularLimitPair(-1.35f, 1.35f));
                joint->setSwingLimit(head ? PxJointLimitCone(0.8f, 0.4f) : PxJointLimitCone(0.22f, 0.65f));
            }
            return true;
        }
    };
}
