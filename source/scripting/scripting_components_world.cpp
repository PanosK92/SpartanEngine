/*
Copyright(c) 2015-2027 Panos Karabelas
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
#include "../world/components/camera.h"
#include "../world/components/network_sync.h"
#include "../world/components/destructible.h"
#include "../world/components/water.h"
//===================================================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan::scripting
{
    namespace
    {
        void register_network_sync(lua_State* state)
        {
            visual::usertype<NetworkSync, Component>(state, "NetworkSync",
                "GetNetworkId",   &NetworkSync::GetNetworkId,
                "SetNetworkId",   &NetworkSync::SetNetworkId,
                "GetOwner",       &NetworkSync::GetOwner,
                "SetOwner",       &NetworkSync::SetOwner,
                "GetInterpolate", &NetworkSync::GetInterpolate,
                "SetInterpolate", &NetworkSync::SetInterpolate,
                "IsLocallyOwned", &NetworkSync::IsLocallyOwned
            );
        }

        void register_destructible(lua_State* state)
        {
            visual::enumeration<FracturePattern>(state, "FracturePattern", {
                {"Uniform",      FracturePattern::Uniform},
                {"RadialGlass",  FracturePattern::RadialGlass},
                {"SplinterWood", FracturePattern::SplinterWood},
                {"LayeredStone", FracturePattern::LayeredStone}
            });

            visual::usertype<Destructible, Component>(state, "Destructible",
                "GetPattern",            &Destructible::GetPattern,
                "SetPattern",            &Destructible::SetPattern,
                "GetPatternIndex",       &Destructible::GetPatternIndex,
                "SetPatternIndex",       &Destructible::SetPatternIndex,
                "GetChunkCount",         &Destructible::GetChunkCount,
                "SetChunkCount",         &Destructible::SetChunkCount,
                "GetImpactThreshold",    &Destructible::GetImpactThreshold,
                "SetImpactThreshold",    &Destructible::SetImpactThreshold,
                "GetHealth",             &Destructible::GetHealth,
                "SetHealth",             &Destructible::SetHealth,
                "GetCurrentHealth",      &Destructible::GetCurrentHealth,
                "GetDebrisMass",         &Destructible::GetDebrisMass,
                "SetDebrisMass",         &Destructible::SetDebrisMass,
                "GetExplosionImpulse",   &Destructible::GetExplosionImpulse,
                "SetExplosionImpulse",   &Destructible::SetExplosionImpulse,
                "GetInheritVelocity",    &Destructible::GetInheritVelocity,
                "SetInheritVelocity",    &Destructible::SetInheritVelocity,
                "GetSupportAnchored",    &Destructible::GetSupportAnchored,
                "SetSupportAnchored",    &Destructible::SetSupportAnchored,
                "GetDamageRadius",       &Destructible::GetDamageRadius,
                "SetDamageRadius",       &Destructible::SetDamageRadius,
                "GetMaxDepth",           &Destructible::GetMaxDepth,
                "SetMaxDepth",           &Destructible::SetMaxDepth,
                "GetDebrisLifetime",     &Destructible::GetDebrisLifetime,
                "SetDebrisLifetime",     &Destructible::SetDebrisLifetime,
                "GetInteriorUvScale",    &Destructible::GetInteriorUvScale,
                "SetInteriorUvScale",    &Destructible::SetInteriorUvScale,
                "GetSeed",               &Destructible::GetSeed,
                "SetSeed",               &Destructible::SetSeed,
                "IsFractured",            &Destructible::IsFractured,
                "GetActiveShardCount",    &Destructible::GetActiveShardCount,
                "GetStructuralIntegrity", &Destructible::GetStructuralIntegrity,
                "HasTopSupport",          &Destructible::HasTopSupport,
                "Reset",                  &Destructible::Reset,
                "Fracture", visual::overload(
                    [](Destructible& self, const Vector3& impact_pos) { return self.Fracture(impact_pos); },
                    [](Destructible& self, const Vector3& impact_pos, const Vector3& impact_vel) { return self.Fracture(impact_pos, impact_vel); },
                    [](Destructible& self, const Vector3& impact_pos, const Vector3& impact_vel, float radius) { return self.Fracture(impact_pos, impact_vel, radius); },
                    [](Destructible& self, const Vector3& impact_pos, const Vector3& impact_vel, float radius, bool is_explosion) { return self.Fracture(impact_pos, impact_vel, radius, is_explosion); }
                ),
                "ApplyExplosion",        &Destructible::ApplyExplosion,
                "ResetAll",              &Destructible::ResetAll,
                "GetTotalActiveShards",  &Destructible::GetTotalActiveShards
            );
        }

        void register_camera(lua_State* state)
        {
            visual::enumeration<CameraExposureMode>(state, "CameraExposureMode", {
                {"manual",    CameraExposureMode::manual},
                {"automatic", CameraExposureMode::automatic}
            });

            visual::enumeration<CameraFlags>(state, "CameraFlags", {
                {"CanBeControlled",       CameraFlags::CanBeControlled},
                {"IsControlled",          CameraFlags::IsControlled},
                {"WantsCursorHidden",     CameraFlags::WantsCursorHidden},
                {"IsDirty",               CameraFlags::IsDirty},
                {"PhysicalBodyAnimation", CameraFlags::PhysicalBodyAnimation},
                {"Flashlight",            CameraFlags::Flashlight}
            });

            visual::usertype<Camera>(state, "Camera",
                "GetFovHorizontalDeg",             &Camera::GetFovHorizontalDeg,
                "SetFovHorizontalDeg",             &Camera::SetFovHorizontalDeg,
                "GetNearPlane",                    &Camera::GetNearPlane,
                "GetFarPlane",                     &Camera::GetFarPlane,
                "GetExposureMode",                 &Camera::GetExposureMode,
                "SetExposureMode",                 &Camera::SetExposureMode,
                "GetAutoExposureAdaptationSpeed",  &Camera::GetAutoExposureAdaptationSpeed,
                "SetAutoExposureAdaptationSpeed",  &Camera::SetAutoExposureAdaptationSpeed,
                "GetAutoExposureCompensation",     &Camera::GetAutoExposureCompensation,
                "SetAutoExposureCompensation",     &Camera::SetAutoExposureCompensation,
                "GetAperture",                     &Camera::GetAperture,
                "SetAperture",                     &Camera::SetAperture,
                "GetShutterSpeed",                 &Camera::GetShutterSpeed,
                "SetShutterSpeed",                 &Camera::SetShutterSpeed,
                "GetFlag",                         &Camera::GetFlag,
                "SetFlag",                         [](Camera& self, CameraFlags flag, std::optional<bool> enabled) { self.SetFlag(flag, enabled.value_or(true)); }
            );
        }

        void register_water(lua_State* state)
        {
            visual::usertype<Water, Component>(state, "Water",
                // a pool, a tank or a fountain, without a size the water is the open sea
                "SetSize",              &Water::SetSize,
                "GetSizeX",             &Water::GetSizeX,
                "GetSizeZ",             &Water::GetSizeZ,
                "GetDepth",             &Water::GetDepth,
                "SetDepth",             &Water::SetDepth,
                "GetRound",             &Water::GetRound,
                "SetRound",             &Water::SetRound,
                "GetTint",              [](Water& self) { return self.GetTint(); },
                "SetTint",              &Water::SetTint,
                "GetWaveSize",          &Water::GetWaveSize,
                "SetWaveSize",          &Water::SetWaveSize,
                "GetSurfSize",          &Water::GetSurfSize,
                "SetSurfSize",          &Water::SetSurfSize,
                "GetClarity",           &Water::GetClarity,
                "SetClarity",           &Water::SetClarity,
                "GetBiome",             &Water::GetBiome,
                "SetBiome",             &Water::SetBiome,
                "GetSpeciesMask",       &Water::GetSpeciesMask,
                "SetSpeciesMask",       &Water::SetSpeciesMask,
                "GetPopulation",        &Water::GetPopulation,
                "SetPopulation",        &Water::SetPopulation,
                "GetChoppiness",        &Water::GetChoppiness,
                "SetChoppiness",        &Water::SetChoppiness,
                "GetSeaLevel",          &Water::GetSeaLevel,
                "SetSeaLevel",          &Water::SetSeaLevel,
                "GetTurbidity",         &Water::GetTurbidity,
                "SetTurbidity",         &Water::SetTurbidity,
                "GetCausticsIntensity", &Water::GetCausticsIntensity,
                "SetCausticsIntensity", &Water::SetCausticsIntensity
            );
        }
    }

    void register_components_world(lua_State* state)
    {
        register_network_sync(state);
        register_destructible(state);
        register_camera(state);
        register_water(state);
    }
}
