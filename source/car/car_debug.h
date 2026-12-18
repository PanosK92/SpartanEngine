/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "car_multibody.h"
#include <physx/extensions/PxJoint.h>

namespace car
{
    // Keep the two anchors separate: substituting a link endpoint for both
    // sides conceals constraint error in the skeleton view.
    inline bool joint_world_frames(const PxJoint* joint, PxTransform& a, PxTransform& b)
    {
        if (!joint) return false;
        PxRigidActor* actor_a = nullptr;
        PxRigidActor* actor_b = nullptr;
        joint->getActors(actor_a, actor_b);
        a = (actor_a ? actor_a->getGlobalPose() : PxTransform(PxIdentity)) * joint->getLocalPose(PxJointActorIndex::eACTOR0);
        b = (actor_b ? actor_b->getGlobalPose() : PxTransform(PxIdentity)) * joint->getLocalPose(PxJointActorIndex::eACTOR1);
        return a.isValid() && b.isValid();
    }
}
