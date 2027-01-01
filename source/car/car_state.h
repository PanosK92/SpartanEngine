/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============================
#pragma once

#ifdef DEBUG
    #define _DEBUG 1
    #undef NDEBUG
#else
    #define NDEBUG 1
    #undef _DEBUG
#endif
#define PX_PHYSX_STATIC_LIB
#include <physx/foundation/PxTransform.h>
#include <physx/foundation/PxMat33.h>
#include <physx/foundation/PxMathUtils.h>
#include <physx/PxRigidDynamic.h>
#include <physx/PxQueryFiltering.h>

namespace physx
{
    class PxPhysics;
    class PxScene;
    class PxConvexMesh;
    class PxMaterial;
    class PxGeometry;
    class PxJoint;
    class PxD6Joint;
    class PxRevoluteJoint;
    class PxDistanceJoint;
    class PxSphericalJoint;
    class PxGearJoint;
}
#include <string>
#include <string_view>
#include <map>
#include <array>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include "../logging/log.h"
#include "../core/engine.h"
#include "car_presets.h"
#include "car_tire_patches.h"
//==========================================

// shared vehicle state telemetry and physx safety helpers

namespace car
{

    using namespace physx;

    namespace tuning
    {
// global environment and surface constants
        constexpr float air_density                  = 1.225f;
        // Symmetric contact loss. Directional camber thrust is resolved in the tire model.
        constexpr float camber_grip_loss             = 16.0f;
        constexpr float surface_friction_asphalt     = 1.0f;
        constexpr float surface_friction_concrete    = 0.95f;
        constexpr float surface_friction_wet_asphalt = 0.7f;
        constexpr float surface_friction_gravel      = 0.6f;
        constexpr float surface_friction_grass       = 0.4f;
        constexpr float surface_friction_ice         = 0.1f;
        constexpr float surface_friction_dirt        = 0.65f; // compacted dry dirt, road tires
// file telemetry opens lazily in the working directory
}

    struct aero_debug_data
    {
        PxVec3 position         = PxVec3(0);
        PxVec3 velocity         = PxVec3(0);
        PxVec3 drag_force       = PxVec3(0);
        PxVec3 front_downforce  = PxVec3(0);
        PxVec3 rear_downforce   = PxVec3(0);
        PxVec3 side_force       = PxVec3(0);
        PxVec3 front_aero_pos   = PxVec3(0);
        PxVec3 rear_aero_pos    = PxVec3(0);
        PxVec3 side_pos[2]      = {PxVec3(0), PxVec3(0)};
        PxVec3 side_load[2]     = {PxVec3(0), PxVec3(0)};
        float  side_yaw_nm      = 0.0f; // moment about the side area midpoint
        float  ride_height      = 0.0f;
        float  yaw_angle        = 0.0f;
        float  ground_effect_factor = 1.0f;
        float  front_downforce_n = 0.0f; // signed, positive pushes down
        float  rear_downforce_n = 0.0f;
        bool   valid            = false;
    };

    enum wheel_id { front_left = 0, front_right = 1, rear_left = 2, rear_right = 3, wheel_count = 4 };
    inline constexpr const char* wheel_names[] = { "FL", "FR", "RL", "RR" };
    enum surface_type { surface_asphalt = 0, surface_concrete, surface_wet_asphalt, surface_gravel, surface_grass, surface_ice, surface_dirt, surface_count };

    struct config
    {
        float length              = 4.5f;
        float width               = 2.0f;
        float height              = 0.5f;
        float mass                = 1500.0f;
        float front_wheel_radius  = 0.34f;
        float rear_wheel_radius   = 0.35f;
        float front_wheel_width   = 0.245f;
        float rear_wheel_width    = 0.305f;
        float wheel_mass          = 20.0f;
        float suspension_travel   = 0.20f;
        float suspension_height   = 0.35f;

        // safe defaults remain authoritative until preset geometry is applied
        float wheelbase           = 2.6f;
        float track_front         = 1.6f;
        float track_rear          = 1.6f;

        float wheel_radius_for(int i) const { return (i == front_left || i == front_right) ? front_wheel_radius : rear_wheel_radius; }
        float wheel_width_for(int i) const  { return (i == front_left || i == front_right) ? front_wheel_width  : rear_wheel_width;  }
    };

    // tire surface zones and core thermal state
    struct tire_thermal
    {
        float surface[3] = { 50.0f, 50.0f, 50.0f }; // inside, middle, outside
        float core        = 50.0f;
        float belt[3] = { 50.0f, 50.0f, 50.0f }; // tread below the sliding surface

        void reset_temperature(float celsius)
        {
            core = celsius;
            for (int z = 0; z < 3; ++z) surface[z] = belt[z] = celsius;
            for (auto& sector : offset) for (float& zone : sector) zone = 0;
        }

        // Circumferential deviations from each zone mean, in degrees C.
        // A locked wheel keeps heating the same tread instead of the whole belt.
        static constexpr int sectors = 16;
        float offset[sectors][3] = {};

        struct footprint
        {
            int first, second;
            float fraction;

            explicit footprint(float rotation)
            {
                const float turns = rotation / PxTwoPi;
                const float index = (turns - floorf(turns)) * sectors;
                first = static_cast<int>(index) % sectors;
                second = (first + 1) % sectors;
                fraction = index - floorf(index);
            }

            float weight(int i) const { return i == first ? 1.0f - fraction : i == second ? fraction : 0.0f; }
        };

        float contact(float rotation, int zone) const
        {
            const footprint f(rotation);
            return surface[zone] + offset[f.first][zone] * (1.0f - f.fraction) + offset[f.second][zone] * f.fraction;
        }

        float contact_average(float rotation) const
        {
            return (contact(rotation, 0) + contact(rotation, 1) + contact(rotation, 2)) / 3.0f;
        }

        float avg_surface() const { return (surface[0] + surface[1] + surface[2]) / 3.0f; }
    };

    // A tread row is a circle perpendicular to the axle. On a plane its
    // support direction is the road normal projected into that circle.
    inline float planar_tread_contact(const PxVec3& center, const PxVec3& axis, const PxVec3& normal,
        float radius, float height, PxVec3& point)
    {
        PxVec3 radial = normal - axis * axis.dot(normal);
        const float projection = radial.normalize();
        if (projection < 1e-4f) return 0.0f;
        point = center - radial * (height / projection);
        return radius * projection - height;
    }

    // Remove only wheel spin. Its rolling speed is integrated separately with
    // the loaded rolling radius. Steering and camber rates still move the tread.
    inline PxVec3 tire_carrier_velocity(const PxVec3& linear, const PxVec3& angular, const PxVec3& axis, const PxVec3& arm)
    {
        return linear + (angular - axis * angular.dot(axis)).cross(arm);
    }

    struct tire_probe_row
    {
        PxVec3        point       = PxVec3(0.0f);
        PxVec3        normal      = PxVec3(0.0f, 1.0f, 0.0f);
        PxRigidActor* actor       = nullptr;
        float         penetration = 0.0f; // squash of the tire
        float         overlap     = 0.0f; // round tire below the untouched ground, negative while still above it
        float         sink        = 0.0f; // soil pressed down under this row
        float         load        = 0.0f;
        bool          hit         = false;
        bool          soft        = false;
        float         friction_scale = 1.0f;
        surface_type  surface = surface_asphalt;
        float         rolling_scale = 1.0f;
    };

    // The flat static ground a tread row last swept. Static collision only changes between physics batches, so
    // within one the same plane answers a wheel that has barely moved, a standing car would sweep it every step.
    struct tire_probe_cache
    {
        PxVec3              center          = PxVec3(0.0f);
        PxVec3              direction       = PxVec3(0.0f);
        float               height          = 0.0f;
        tire_probe_row      row;
        uint64_t            revision        = 0; // batch of the plane, 0 holds none
        const PxRigidActor* surface_actor   = nullptr;
        surface_type        surface         = surface_asphalt;
        uint64_t            surface_revision = 0;
    };

    struct wheel_force_debug
    {
        PxVec3 tire_point = PxVec3(0);
        PxVec3 longitudinal = PxVec3(0);
        PxVec3 lateral = PxVec3(0);
        PxVec3 rolling_point = PxVec3(0);
        PxVec3 rolling = PxVec3(0);
        PxVec3 rolling_torque = PxVec3(0); // actual world-space resistance moment, Nm
        float brake_torque = 0; // signed torque actually applied, after the stopping clamp
    };

    struct wheel
    {
        float        compression          = 0.0f;
        float        compression_velocity = 0.0f;
        bool         grounded             = false;
        PxVec3       contact_point        = PxVec3(0);
        PxVec3       contact_normal       = PxVec3(0, 1, 0);
        // engine layer maps the ground actor to a surface type
        const PxRigidActor* contact_actor = nullptr;
        float        angular_velocity     = 0.0f;
        float        rotation             = 0.0f;
        float        tread_phase          = 0.0f;

        // Material angle at the contact, with zero at the local -Y tread.
        float contact_phase(const PxQuat& pose, const PxVec3& down) const
        {
            const PxVec3 normal = pose.rotateInv(grounded ? contact_normal : -down);
            return atan2f(-normal.z, normal.y);
        }
        float        tire_load            = 0.0f;
        float        slip_angle           = 0.0f;
        float        slip_ratio           = 0.0f;
        float        wheel_speed_slip     = 0.0f; // slip ratio straight from wheel and hub speed, what a wheel speed sensor reads before the tread relaxes
        float        stiction_long        = 0.0f; // m, low speed tread deflection against the road
        float        stiction_lat         = 0.0f; // m
        float        lateral_force        = 0.0f;
        float        camber_force         = 0.0f; // camber thrust share of lateral_force
        float        longitudinal_force   = 0.0f;
        float        net_torque           = 0.0f;
        float        drive_torque         = 0.0f;
        float        brake_torque         = 0.0f;
        wheel_force_debug force_debug;
        tire_thermal thermal;
        float        brake_temp           = 30.0f;
        float        wear                 = 0.0f; // mean over the circumference
        float        sector_wear[tire_thermal::sectors] = {};

        float wear_at(float phase) const
        {
            const tire_thermal::footprint patch(phase);
            return sector_wear[patch.first] * (1.0f - patch.fraction) + sector_wear[patch.second] * patch.fraction;
        }

        float peak_wear() const
        {
            float peak = 0;
            for (float value : sector_wear) peak = PxMax(peak, value);
            return peak;
        }

        void clear_wear() { set_wear(0.0f); }

        void set_wear(float value)
        {
            for (float& sector : sector_wear) sector = value;
            wear = value;
        }

        surface_type road_surface         = surface_asphalt; // underlying material for tire forces and water queries
        surface_type contact_surface      = surface_asphalt; // includes the visible water film for effects and telemetry
        float        surface_grip         = 0.0f; // load-weighted multiplier relative to dry asphalt
        float        surface_rolling      = 0.0f; // load-weighted rolling resistance multiplier
        bool         mixed_surface        = false;
        float        effective_radius     = 0.0f;
        float        dynamic_camber       = 0.0f;
        float        dynamic_toe          = 0.0f;
        float        bump_steer           = 0.0f;
        float        motion_ratio         = 1.0f;
        float        condition_grip       = 1.0f;
        float        condition_stiffness  = 1.0f;
        float        condition_relaxation = 1.0f;
        float        lateral_response_m   = 0.0f; // lateral diagonal of current slip response matrix
        float        temperature_grip     = 1.0f;
        float        wear_grip            = 1.0f;
        float        brake_efficiency     = 1.0f;
        float        shock_length         = 0.0f;
        float        shock_rest_length    = 0.0f;
        float        shock_velocity       = 0.0f;
        PxVec3       hub_position         = PxVec3(0.0f);
        PxVec3       hub_linear_velocity  = PxVec3(0.0f);
        PxVec3       hub_angular_velocity = PxVec3(0.0f);
        // measured load per tread row, this is what decides where the tire cooks rather than a
        // guess made from camber alone
        float        row_load[max_tire_probe_rows] = {};
        int          row_count            = 0;
        float        contact_patch_length = 0.0f;
        float        contact_patch_width  = 0.0f;
        // fraction of the available friction the patch is using, one means fully sliding
        float        tire_saturation      = 0.0f;
        float        turn_moment          = 0.0f; // stored footprint twist torque, Nm about road normal
        float        brush_moment         = 0.0f; // mean forward rolling moment, Nm, before gain
        float        trail_direction      = 0.0f; // continuous sign of road-relative speed
        float        longitudinal_fraction = 0.0f; // direction of the previous brush slip
        // force over available grip for either tire model, and the friction work rate at the patch
        float        friction_use         = 0.0f;
        float        slip_power           = 0.0f; // W
        // the most force the patch could make right now, load, surface, heat, wear and water included
        float        peak_force_lat       = 0.0f; // N
        float        peak_force_long      = 0.0f; // N
        tire_probe_row contacts[max_tire_probe_rows];
        float        pressure_bar         = 2.2f;
        float        damage               = 0.0f;
        float        water_depth          = 0.0f; // metres; environment/bench can author standing water
        float        soil_resistance      = 0.0f; // N, soil pushed ahead of the tread
        float        soil_sink            = 0.0f; // m, deepest rut under the tire right now
        tire_patch_row patches[max_tire_probe_rows];
        // the 1000 Hz contact continues the hub motion of the previous step
        float        contact_speed        = 0.0f; // m/s, hub away from the ground
        float        contact_force        = 0.0f; // N, mean over the previous step
        bool         contact_history      = false;
        float        dissipated_energy_j  = 0.0f;

        void set_contact_surface(surface_type road, float depth)
        {
            road_surface = road;
            water_depth = PxMax(depth, 0.0f);
            const bool sealed = road == surface_asphalt || road == surface_concrete;
            contact_surface = sealed && water_depth > 0.0002f ? surface_wet_asphalt : road;
        }
    };

    // one row is a slice of tread across the width, its columns straddle the contact arc so the
    // row rides an averaged ground plane instead of a single sample
    struct input_state
    {
        float throttle  = 0.0f;
        float brake     = 0.0f;
        float steering  = 0.0f;
        float handbrake = 0.0f;
        bool direct_rack = false;
    };

    struct assist_command
    {
        float engine_torque_scale = 1.0f;
        float traction_force[wheel_count] = {}; // N at the permitted drive slip
        float brake_torque_scale[wheel_count] = { 1.0f, 1.0f, 1.0f, 1.0f };
        float stability_brake_torque[wheel_count] = {};
        float target_yaw_rate = 0.0f;
        bool stability_active = false;
    };

    struct active_upgrades
    {
        std::map<std::string, int, std::less<>> stages;
        std::map<std::string, float, std::less<>> settings;

        int stage(std::string_view name) const
        {
            auto it = stages.find(name);
            return it == stages.end() ? 0 : it->second;
        }
    };

    // Derived alongside the effective preset. Physics reads plain values, never Lua.
    struct tuning_effects
    {
        std::array<float, surface_count> surface_grip;
        float nitrous_flow = 0.0f;
        bool replaces_differential = false;

        tuning_effects() { surface_grip.fill(1.0f); }
    };

    struct vehicle_condition
    {
        float oil_quality = 1.0f;
        float oil_temperature = 20.0f;
        float chassis_quality = 1.0f;
        float engine_quality = 1.0f; // rings, valves and bearings, only a rebuild brings it back
        double distance_km = 0.0;
        double oil_distance_km = 0.0;
        float nitrous_kg = 0.0f;
    };

    // cooldown prevents automatic shift hunting
    inline constexpr float shift_cooldown_time     = 0.5f;

    // what the contact model found this step, kept purely so the debug skeleton can draw it
    struct debug_sweep_data
    {
        PxVec3 origin = PxVec3(0);
        PxVec3 hit_point = PxVec3(0);
        bool   hit = false;
        // every tread row that found ground, so the drawn patch is the one the solver was given
        PxVec3 row_point[max_tire_probe_rows];
        PxVec3 row_normal[max_tire_probe_rows];
        float  row_load[max_tire_probe_rows];
        int    row_count = 0;
    };

    // suspension queries skip the chassis while mechanism shapes remain query disabled
    class SelfFilterCallback : public PxQueryFilterCallback
    {
    public:
        PxRigidActor* ignore = nullptr;

        PxQueryHitType::Enum preFilter(const PxFilterData&, const PxShape*, const PxRigidActor* actor, PxHitFlags&) override
        {
            return (actor == ignore) ? PxQueryHitType::eNONE : PxQueryHitType::eBLOCK;
        }

        PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit&, const PxShape*, const PxRigidActor*) override
        {
            return PxQueryHitType::eBLOCK;
        }
    };

}
