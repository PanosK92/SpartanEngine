/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
// physx suspension assembly and spring damper force coupling
#include "car_state.h"
#include <physx/extensions/PxJointLimit.h>
namespace car
{

    static constexpr int max_suspension_members = 8;
    static constexpr int max_suspension_joints  = 128;
    static constexpr int max_multibody_actors   = wheel_count * (max_suspension_members + 2) + 32;
    static constexpr float wheel_inertia_shape_radius_scale = 0.75f;
    // TGS advances the assembly on every position pass. At 1 ms, 16 passes
    // give 62.5 us per pass, finer than the previous 5 ms / 64.
    static constexpr PxU32 suspension_position_iterations = 16;
    static constexpr PxU32 suspension_velocity_iterations = 2;

    // Pivots of a half shaft. The inner joint sits at the side of the differential casing,
    // the outer one on the wheel axis behind the bearing.
    static constexpr float halfshaft_inner_pivot = 0.118f;
    static constexpr float halfshaft_outer_pivot = 0.120f;
    // Share of the damper length covered by each of its two sliding halves.
    static constexpr float damper_overlap = 0.55f;
    static constexpr float damper_tube_radius = 0.028f;
    static constexpr float damper_rod_radius = 0.014f;
    // The coil reaches from under the top mount to the seat on the tube. The seat lies this far below the top,
    // plus a share of the height of the damper. Struts are longer and carry it higher.
    static constexpr float spring_top_gap = 0.0185f;
    static constexpr float spring_seat_gap = 0.0526f;
    static constexpr float spring_seat_share = 0.58f;
    static constexpr float spring_seat_share_strut = 0.43f;
    static constexpr float spring_radius = 0.055f;
    // Pinion flange from the middle of a differential, and the gearbox output of a transaxle behind it.
    static constexpr float pinion_flange_offset = 0.160f;
    static constexpr float transaxle_output_offset = 0.200f;
    // Disc plane, inboard of the wheel centre, and disc thickness where the car gives none.
    static constexpr float brake_disc_offset = 0.012f;
    static constexpr float brake_disc_thickness = 0.0276f;

    struct anti_roll_bar
    {
        PxRigidDynamic* left_half  = nullptr;
        PxRigidDynamic* right_half = nullptr;
        PxRigidDynamic* left_drop  = nullptr;
        PxRigidDynamic* right_drop = nullptr;
        PxD6Joint* torsion_joint   = nullptr;
        PxSphericalJoint* left_lower  = nullptr;
        PxSphericalJoint* right_lower = nullptr;
        float arm_length = 0.0f;
        float pickup_ratio = 1.0f;
        static constexpr float bearing_offset = 0.04f;
        static constexpr float drop_length = 0.085f; // from the lower arm up to the lever

        float twist() const;
        float torque() const;
        static PxVec3 reaction(PxSphericalJoint* lower);
    };

    // Column torque is continuous at the bar stop. The two angular
    // springs initially act in series. Beyond the stop only shaft twist
    // can increase. Reflect the slopes to the rack by virtual work.
    struct steering_column
    {
        float pinion_radius = 0, stiffness = 0, extra_stiffness = 0, clearance = 0;

        void configure(const car_preset& spec, float travel_per_radian)
        {
            pinion_radius = travel_per_radian;
            const float shaft = spec.steering_shaft_stiffness;
            const float bar = spec.steering_bar_stiffness;
            stiffness = (shaft * bar / (shaft + bar)) / PxSqr(pinion_radius);
            extra_stiffness = shaft / PxSqr(pinion_radius) - stiffness;
            clearance = spec.steering_bar_stop * (1.0f + bar / shaft) * pinion_radius;
        }

        PxJointLinearLimitPair limits(float target) const
        {
            return PxJointLinearLimitPair(target - clearance, target + clearance, PxSpring(extra_stiffness, 0));
        }
    };

    struct driveline_assembly
    {
        PxRigidDynamic* gearbox_output = nullptr;
        PxRigidDynamic* axle_input     = nullptr;
        int axle_input_wheel           = 0; // left wheel of the axle it drives
        PxRigidDynamic* propshaft[2]   = {};
        int propshaft_wheel[2]         = {}; // left wheel of the axle it drives
        PxRigidDynamic* differential[2] = {};
        PxRigidDynamic* inner_halfshaft[wheel_count] = {}; // differential side of the plunging pair
        PxRigidDynamic* halfshaft[wheel_count] = {};
        PxD6Joint* torsion_joint       = nullptr;
        int propshaft_count            = 0;
        int differential_count         = 0;
        bool initialized               = false;
    };

    struct suspension_member
    {
        PxRigidDynamic* actor = nullptr;
        PxVec3 local_start    = PxVec3(0.0f);
        PxVec3 local_end      = PxVec3(0.0f);
        // the joint at local_start, kept so the debug view can show a rubber bush deflecting rather
        // than drawing every pivot as the same rigid ball joint
        PxJoint* pivot_joint  = nullptr;
        bool pivot_is_bushing = false;
    };

    struct coilover
    {
        PxRigidDynamic* rod = nullptr;  // upper half, hangs from the chassis
        PxRigidDynamic* tube = nullptr; // lower half, stands on the upright
        PxD6Joint* spring_joint = nullptr;
        float rest_length = 0.0f;
    };

    struct suspension_corner
    {
        // Captured at force application, never reconstructed from a later pose.
        struct force_sample
        {
            bool applied = false;
            float elastic = 0, damper = 0, bump_stop = 0, packer = 0, unclamped = 0;
            PxVec3 shock_on_chassis = PxVec3(0);
        } forces;
        PxRigidDynamic* upright = nullptr;
        PxRigidDynamic* wheel_body = nullptr;
        PxRevoluteJoint* wheel_joint = nullptr;
        PxDistanceJoint* travel_joint = nullptr;
        coilover coilover_unit;
        // The coil spring: a shape on the upper damper half whose length follows the damper.
        PxShape* spring_shape = nullptr;
        PxVec3 spring_start = PxVec3(0.0f);
        float spring_design_length = 0.0f;
        // Chassis-relative upright stops. The links control alignment inside these limits.
        PxD6Joint* steering_stop = nullptr;
        float steering_limit = 0.0f;
        suspension_member members[max_suspension_members];
        int member_count = 0;
        PxVec3 chassis_shock_anchor = PxVec3(0.0f);
        PxVec3 upright_shock_anchor = PxVec3(0.0f);
        float shock_rest_length = 0.0f;   // spring free length, preload lives only in the spring force
        float shock_design_length = 0.0f; // length at ride height, travel, stops and packers are measured from here
        float shock_length = 0.0f;
        float shock_velocity = 0.0f;
        float design_motion_ratio = 1.0f;
        float stop_scale = 1.0f; // bump stop and packer rate for the leverage of this damper
        float shock_stiffness = 0.0f;
        float shock_damping = 0.0f;
    };

    struct multibody_state
    {
        PxPhysics* physics = nullptr;
        PxScene* scene = nullptr;
        suspension_corner corners[wheel_count];
        anti_roll_bar front_arb;
        anti_roll_bar rear_arb;
        driveline_assembly driveline;
        PxRigidDynamic* engine_block = nullptr;
        PxD6Joint* engine_mounts[4] = {};
        PxRigidDynamic* rack = nullptr;
        PxD6Joint* rack_joint = nullptr;
        steering_column column;
        PxJoint* joints[max_suspension_joints] = {};
        PxRigidDynamic* actors[max_multibody_actors] = {};
        int joint_count = 0;
        int actor_count = 0;
        float rack_travel = 0.14f;
        float rack_direction = -1.0f; // chassis X motion for positive steer
        static constexpr int rack_intervals = 16;
        float rack_angles[rack_intervals + 1] = {}; // mean front steer at design ride, radians
        bool initialized = false;
    };

    struct actor_motion_state
    {
        PxVec3 linear_velocity = PxVec3(0.0f);
        PxVec3 angular_velocity = PxVec3(0.0f);
        bool valid = false;
    };

    struct corner_motion_state
    {
        actor_motion_state upright;
        actor_motion_state wheel;
        actor_motion_state members[max_suspension_members];
        int member_count = 0;
    };

    struct multibody_motion_state
    {
        corner_motion_state corners[wheel_count];
        actor_motion_state rack;
        actor_motion_state engine_block;
        bool valid = false;
    };

}
