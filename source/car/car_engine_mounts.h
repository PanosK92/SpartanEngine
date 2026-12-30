/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "car_simulation.h"
#include <physx/PxPhysicsAPI.h>

namespace car
{
    inline bool Simulation::create_engine_mounts()
    {
        constexpr int mounts = 4;
        if (multibody.actor_count >= max_multibody_actors || multibody.joint_count + mounts > max_suspension_joints)
            return false;

        // The assembled engine, including the reciprocating and rotating parts, is
        // part of curb mass. The gearbox remains on the chassis side of the clutch.
        // Reserve the same bare chassis minimum as update_assembled_center_of_mass().
        float available = cfg.mass - 100.0f;
        for (int i = 0; i < multibody.actor_count; ++i)
            available -= multibody.actors[i]->getMass();

        // Estimate the dressed engine from a common accessory mass, cylinder count
        // and displacement. A measured preset takes precedence over the estimate.
        const float estimate = 32.0f + 12.0f * engine.count + 19.0f * spec.engine_displacement_l + (spec.turbo_enabled ? 12.0f : 0.0f);
        const float mass = spec.engine_block_mass > 0.0f ? spec.engine_block_mass : PxMin(estimate, PxMin(available, 0.22f * cfg.mass));
        if (!(mass >= 1.0f && mass <= available))
            return false;

        // Keep the actor origin on the crank and its axes parallel to the car at
        // rest. Only the inertia box rotates into the crank, up and cross-bank axes.
        const auto& mount = spec.packaging.engine.position;
        const PxVec3 origin(mount[0], mount[1], mount[2]);
        const float angle = engine.banks > 1 ? 0.5f * engine.bank_angle : 0.0f;
        // Approximate the dense casting up to the deck. The space above the
        // pistons under the cam covers is mostly empty.
        const float head = engine.rod_length + 0.5f * engine.stroke;
        const float top = PxMax(engine.bore, head * cosf(angle) + 0.5f * engine.bore);
        const float sump = 0.65f * engine.bore + 0.85f * engine.stroke;
        const float half_width = PxMax(1.6f * engine.bore, head * sinf(angle) + 0.9f * engine.bore);
        float end = 0.0f;
        for (int i = 0; i < engine.count; ++i)
            end = PxMax(end, fabsf(engine.axis.dot(engine.cylinders[i].offset)));
        const float half_length = end + engine.bore;
        const PxVec3 half(half_length, 0.5f * (top + sump), half_width);
        const PxVec3 center = engine.up * (0.5f * (top - sump));
        const PxQuat axes = PxQuat(PxMat33(engine.axis, engine.up, engine.across)).getNormalized();
        const PxTransform pose = body->getGlobalPose() * PxTransform(origin);
        auto* block = create_mechanism_actor(pose, PxBoxGeometry(half), mass);
        if (!block) return false;
        multibody.engine_block = block;

        // The mechanism shape is excluded from collision and queries. Include it
        // explicitly in the inertia calculation so its offset and orientation count.
        PxShape* shape = nullptr;
        if (!block->getShapes(&shape, 1)) return false;
        shape->setLocalPose(PxTransform(center, axes));
        if (!PxRigidBodyExt::setMassAndUpdateInertia(*block, mass, &center, true)) return false;
        block->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_GYROSCOPIC_FORCES, true);
        block->setLinearVelocity(actor_point_velocity(body, pose.transform(center)));
        block->setAngularVelocity(body->getAngularVelocity());

        // Four equal supports in parallel. The target frequency is vertical bounce
        // against a fixed chassis. Rubber is softer in shear. Beyond the normal
        // travel each mount picks up a second, stiffer spring and damper.
        const float omega = PxTwoPi * (spec.engine_mount_frequency > 0.0f ? spec.engine_mount_frequency : 10.5f);
        const float damping_ratio = spec.engine_mount_damping_ratio > 0.0f ? spec.engine_mount_damping_ratio : 0.22f;
        const float preload = multibody.scene->getGravity().magnitude() / (omega * omega);
        auto support = [&](PxD6Joint& joint, PxD6Axis::Enum axis, PxD6Drive::Enum drive, float frequency, float travel)
        {
            const float stiffness = (mass / mounts) * frequency * frequency;
            const float damping = 2.0f * damping_ratio * (mass / mounts) * frequency;
            PxD6JointDrive spring(stiffness, damping, PX_MAX_F32, false);
            spring.flags |= PxD6JointDriveFlag::eOUTPUT_FORCE;
            joint.setMotion(axis, PxD6Motion::eLIMITED);
            joint.setLinearLimit(axis, PxJointLinearLimitPair(-travel, travel, PxSpring(8.0f * stiffness, 3.0f * damping)));
            joint.setDrive(drive, spring);
        };

        // All three angular axes are free. Mount separation supplies the resisting
        // moments. The two local anchors coincide at the loaded design position.
        const PxVec3 along = engine.axis * (0.8f * half_length);
        const PxVec3 across = engine.across * (half_width + 0.045f);
        for (int i = 0; i < mounts; ++i)
        {
            const PxVec3 anchor = center * 0.5f + (i & 1 ? along : -along) + (i & 2 ? across : -across);
            auto* joint = PxD6JointCreate(*multibody.physics, body, PxTransform(origin + anchor), block, PxTransform(anchor));
            if (!joint) return false;
            register_multibody_joint(joint);
            multibody.engine_mounts[i] = joint;
            joint->setMotion(PxD6Axis::eTWIST, PxD6Motion::eFREE);
            joint->setMotion(PxD6Axis::eSWING1, PxD6Motion::eFREE);
            joint->setMotion(PxD6Axis::eSWING2, PxD6Motion::eFREE);
            support(*joint, PxD6Axis::eX, PxD6Drive::eX, 0.8f * omega, 0.015f);
            support(*joint, PxD6Axis::eY, PxD6Drive::eY, omega, 0.012f);
            support(*joint, PxD6Axis::eZ, PxD6Drive::eZ, 0.8f * omega, 0.015f);
            // At rest each spring carries one quarter of the engine weight.
            // This is a fixed rest offset in the car frame, even on hills or jumps.
            joint->setDrivePosition(PxTransform(PxVec3(0, preload, 0)));
        }
        return true;
    }
}
