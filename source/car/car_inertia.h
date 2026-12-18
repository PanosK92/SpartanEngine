/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "car_state.h"
#include <physx/foundation/PxMathUtils.h>
namespace car
{
    // Whole combustion vehicle, kg m^2. doi:10.3390/wevj15060266,
    // equations 1-3 and table 8. SAE roll/pitch/yaw -> Spartan Z/X/Y.
    inline PxVec3 estimate_vehicle_inertia(float mass, float length, float width, float height)
    {
        const float l2 = length * length, w2 = width * width, h2 = height * height;
        return PxVec3(0.823f * (l2 + h2), 0.852f * (l2 + w2), 0.757f * (w2 + h2)) * (mass / 12.0f);
    }

    inline PxMat33 parallel_axis(float mass, const PxVec3& r)
    {
        return (PxMat33::createDiagonal(PxVec3(r.dot(r))) - PxMat33(r * r.x, r * r.y, r * r.z)) * mass;
    }
    inline PxMat33 actor_inertia_about(const PxRigidBody& actor, const PxTransform& frame, const PxVec3& origin)
    {
        PxTransform com = frame.getInverse() * actor.getGlobalPose() * actor.getCMassLocalPose();
        PxMat33 rotation(com.q);
        return rotation * PxMat33::createDiagonal(actor.getMassSpaceInertiaTensor()) * rotation.getTranspose() + parallel_axis(actor.getMass(), com.p - origin);
    }
    inline bool physical_inertia(const PxMat33& tensor, PxVec3& principal, PxQuat& axes)
    {
        principal = PxDiagonalize(tensor, axes);
        return principal.isFinite() && principal.minElement() > 0.01f
            && 2 * principal.maxElement() <= principal.x + principal.y + principal.z + 0.01f;
    }
}
