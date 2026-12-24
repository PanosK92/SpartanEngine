/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ========================================
#include "pch.h"
#include "scripting.h"
#include "scripting_internal.h"
#include "visual/visual_api_reflection.h"
#include "../world/entity.h"
#include "../world/components/animator.h"
#include "../world/components/physics.h"
#include "../world/components/ragdoll.h"
//===================================================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan::scripting
{
    namespace
    {
        void register_physics(lua_State* State)
        {
            visual::enumeration<BodyType>(State, "BodyType", {
                {"Box",          BodyType::Box},
                {"Sphere",       BodyType::Sphere},
                {"Plane",        BodyType::Plane},
                {"Capsule",      BodyType::Capsule},
                {"Mesh",         BodyType::Mesh},
                {"MeshConvex",   BodyType::MeshConvex},
                {"Controller",   BodyType::Controller},
                {"Custom",       BodyType::Custom},
                {"Vehicle",      BodyType::Custom},
                {"Cloth",        BodyType::Cloth},
                {"Heightfield",  BodyType::Heightfield},
                {"Max",          BodyType::Max}
            });

            visual::enumeration<ClothPinMode>(State, "ClothPinMode", {
                {"Edge",          ClothPinMode::Edge},
                {"OppositeEdges", ClothPinMode::OppositeEdges},
                {"Border",        ClothPinMode::Border},
                {"None",          ClothPinMode::None}
            });

            visual::usertype<Physics, Component>(State, "Physics",
                "GetMass",                      &Physics::GetMass,
                "SetMass",                      &Physics::SetMass,
                "GetFriction",                  &Physics::GetFriction,
                "SetFriction",                  &Physics::SetFriction,
                "GetFrictionRolling",           &Physics::GetFrictionRolling,
                "SetFrictionRolling",           &Physics::SetFrictionRolling,
                "GetRestitution",               &Physics::GetRestitution,
                "SetRestitution",               &Physics::SetRestitution,
                "SetLinearVelocity",            &Physics::SetLinearVelocity,
                "GetLinearVelocity",            &Physics::GetLinearVelocity,
                "SetAngularVelocity",           &Physics::SetAngularVelocity,
                "SetCenterOfMass",              &Physics::SetCenterOfMass,
                "GetCenterOfMass",              &Physics::GetCenterOfMass,
                "GetCapsuleVolume",             &Physics::GetCapsuleVolume,
                "GetCapsuleRadius",             &Physics::GetCapsuleRadius,
                "GetClothStiffness",            &Physics::GetClothStiffness,
                "SetClothStiffness",            &Physics::SetClothStiffness,
                "GetClothDamping",              &Physics::GetClothDamping,
                "SetClothDamping",              &Physics::SetClothDamping,
                "GetClothIterations",           &Physics::GetClothIterations,
                "SetClothIterations",           &Physics::SetClothIterations,
                "GetClothWindEnabled",          &Physics::GetClothWindEnabled,
                "SetClothWindEnabled",          &Physics::SetClothWindEnabled,
                "SetClothWindVelocity",         &Physics::SetClothWindVelocity,
                "ClearClothWindVelocity",       &Physics::ClearClothWindVelocity,
                "GetClothBending",              &Physics::GetClothBending,
                "SetClothBending",              &Physics::SetClothBending,
                "GetClothPinDirection",         &Physics::GetClothPinDirection,
                "SetClothPinDirection",         &Physics::SetClothPinDirection,
                "GetClothPinMode",              &Physics::GetClothPinMode,
                "SetClothPinMode",              &Physics::SetClothPinMode,
                "SetClothPinBand",              &Physics::SetClothPinBand,
                "ClearClothPinBand",            &Physics::ClearClothPinBand,
                "SetClothPinScale",             &Physics::SetClothPinScale,
                "ReleaseCloth",                 &Physics::ReleaseCloth,
                "ResetCloth",                   &Physics::ResetCloth,
                "IsClothReleased",              &Physics::IsClothReleased,
                "SetClothSleeping",             &Physics::SetClothSleeping,
                "IsClothSleeping",              &Physics::IsClothSleeping,
                "SettleCloth",                  &Physics::SettleCloth,
                "IsGrounded",                   &Physics::IsGrounded,
                "GetGroundEntity",              &Physics::GetGroundEntity,
                "Move",                         &Physics::Move,
                "GetControllerTopLocal",        &Physics::GetControllerTopLocal,
                "GetBodyType",                  &Physics::GetBodyType,
                "SetBodyType",                  &Physics::SetBodyType,
                "IsStatic",                     &Physics::IsStatic,
                "SetStatic",                    &Physics::SetStatic,
                "GetDistanceStreaming",         &Physics::GetDistanceStreaming,
                "SetDistanceStreaming",         &Physics::SetDistanceStreaming,
                "SetBodyTransform",             [](Physics& physics, const Vector3& position, const Quaternion& rotation) { physics.SetBodyTransform(position, rotation, false); }
            );
        }

        void register_animator(lua_State* state)
        {
            visual::enumeration<IkLimb>(state, "IkLimb", {
                {"HandLeft",  IkLimb::HandLeft},
                {"HandRight", IkLimb::HandRight},
                {"FootLeft",  IkLimb::FootLeft},
                {"FootRight", IkLimb::FootRight}
            });

            visual::usertype<Animator, Component>(state, "Animator",
                "SetLimbIk",              &Animator::SetLimbIk,
                "SetLimbIkPole",          &Animator::SetLimbIkPole,
                "SetHandGrip",            [](Animator& self, IkLimb limb, float tube, float closure, float weight, std::optional<float> rim)
                {
                    if (rim) self.SetHandGrip(limb, tube, closure, weight, *rim);
                    else self.SetHandGrip(limb, tube, closure, weight);
                },
                "ClearLimbIk",            &Animator::ClearLimbIk,
                "GetLimbIkWeight",        &Animator::GetLimbIkWeight,
                "GetJointPosition",       &Animator::GetJointPosition,
                "GetJointRotation",       &Animator::GetJointRotation,
                "Play",                   &Animator::Play,
                "PlayAtPhase",            &Animator::PlayAtPhase,
                "Stop",                   &Animator::Stop,
                "Pause",                  &Animator::Pause,
                "Resume",                 &Animator::Resume,
                "IsPlaying",              &Animator::IsPlaying,
                "GetSpeed",               &Animator::GetSpeed,
                "SetSpeed",               &Animator::SetSpeed,
                "GetTime",                &Animator::GetTime,
                "SetTime",                &Animator::SetTime,
                "GetClipDuration",        &Animator::GetClipDuration,
                "GetLoop",                &Animator::GetLoop,
                "SetLoop",                &Animator::SetLoop,
                "GetBlendDuration",       &Animator::GetBlendDuration,
                "SetBlendDuration",       &Animator::SetBlendDuration,
                "GetCurrentClip",         &Animator::GetCurrentClip,
                "GetFootIkEnabled",       &Animator::GetFootIkEnabled,
                "SetFootIkEnabled",       &Animator::SetFootIkEnabled,
                "GetFootIkWeight",        &Animator::GetFootIkWeight,
                "SetFootIkWeight",        &Animator::SetFootIkWeight,
                "SetBoneEntitiesEnabled", &Animator::SetBoneEntitiesEnabled,
                "GetFootIkGroundOffset",  &Animator::GetFootIkGroundOffset,
                "HasFootIkSupportGround", &Animator::HasFootIkSupportGround,
                "GetFootIkSupportGroundY", &Animator::GetFootIkSupportGroundY,
                "SetLookAtTarget", visual::overload(
                    [](Animator& self, const Vector3& target) { self.SetLookAtTarget(target, 1.0f); },
                    [](Animator& self, const Vector3& target, float weight) { self.SetLookAtTarget(target, weight); }
                ),
                "ClearLookAtTarget",      &Animator::ClearLookAtTarget,
                "GetLookAtWeight",        &Animator::GetLookAtWeight,
                "SetEmotion", visual::overload(
                    [](Animator& self, const std::string& name) { self.SetEmotion(name, 1.0f); },
                    [](Animator& self, const std::string& name, float intensity) { self.SetEmotion(name, intensity); }
                ),
                "GetEmotion",             &Animator::GetEmotion,
                "SetEmotionWeight",       &Animator::SetEmotionWeight,
                "GetEmotionWeight",       &Animator::GetEmotionWeight,
                "SetTalking",             &Animator::SetTalking,
                "IsTalking",              &Animator::IsTalking,
                "SetStrandHairEnabled",   &Animator::SetStrandHairEnabled,
                "GetStrandHairEnabled",   &Animator::GetStrandHairEnabled,
                "SetHairGravity",         &Animator::SetHairGravity,
                "GetHairGravity",         &Animator::GetHairGravity,
                "SetHairWindResponse",    &Animator::SetHairWindResponse,
                "GetHairWindResponse",    &Animator::GetHairWindResponse,
                "SetHairStiffness",       &Animator::SetHairStiffness,
                "GetHairStiffness",       &Animator::GetHairStiffness,
                "SetHairWetness",         &Animator::SetHairWetness,
                "GetHairWetness",         &Animator::GetHairWetness,
                "SetHairColor", visual::overload(
                    [](Animator& self, const Vector3& c) { self.SetHairColor(c); },
                    [](Animator& self, float r, float g, float b) { self.SetHairColor(Vector3(r, g, b)); }
                ),
                "GetHairColor",           &Animator::GetHairColor,
                "GetHairStrandCount",     &Animator::GetHairStrandCount,
                "GetHairGuideCount",      &Animator::GetHairGuideCount
            );
        }

        void register_ragdoll(lua_State* state)
        {
            visual::usertype<Ragdoll, Component>(state, "Ragdoll",
                "IsDead",            &Ragdoll::IsDead,
                "IsFrozen",          &Ragdoll::IsFrozen,
                "Activate",          &Ragdoll::Activate,
                "Wake",              &Ragdoll::Wake,
                "SetHitBodyEnabled", &Ragdoll::SetHitBodyEnabled,
                "IsHitBodyEnabled",  &Ragdoll::IsHitBodyEnabled
            );
        }
    }

    void register_components_physics(lua_State* state)
    {
        register_physics(state);
        register_animator(state);
        register_ragdoll(state);
    }
}
